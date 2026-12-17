#define _POSIX_C_SOURCE 200809L
#include "host_input.h"
#include "wipe/demo.h"
#include "wipe/pad.h"
#include "wipe/platform.h"

#include <SDL3/SDL_init.h>
#include <SDL3/SDL_version.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool SDLCALL virtual_lightbar(void *data, Uint8 red, Uint8 green, Uint8 blue)
{
    (void)data; (void)red; (void)green; (void)blue;
    return true;
}

static HostGamepad attach_pad(const char *name, unsigned vendor, unsigned product, bool lightbar)
{
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.vendor_id = vendor;
    desc.product_id = product;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1;
    desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1;
    desc.name = name;
    if (lightbar) desc.SetLED = virtual_lightbar;
    const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
    assert(id);
    SDL_Gamepad *handle = SDL_OpenGamepad(id);
    assert(handle);
    HostGamepad pad;
    host_gamepad_opened(&pad, handle, id);
    SDL_Joystick *joystick = SDL_GetGamepadJoystick(handle);
    assert(SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MIN));
    assert(SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MIN));
    SDL_UpdateJoysticks();
    return pad;
}

#define BUTTON_CODE(b) ((uint16_t)(SDL_GAMEPAD_BUTTON_##b + 1))
#define AXIS_CODE(a) ((uint16_t)(PAD_BIND_AXIS | (SDL_GAMEPAD_AXIS_##a + 1)))

static bool row_has(const Config *cfg, unsigned page, unsigned row, InputMapping m)
{
    for (unsigned s = 0; s < LINK_MAP_SLOTS; s++)
        if (cfg->map[page][row][s].device == m.device && cfg->map[page][row][s].code == m.code) return true;
    return false;
}

static void test_gamepads(void)
{
    HostGamepad pads[3] = {attach_pad("Pad \xc3\xa9", 0x2345, 1, false), attach_pad("Pad two", 0x2345, 2, false)};
    Config cfg;
    config_defaults(&cfg);
    cfg.pads = 2;
    HostRoute route = {0};
    host_route(&route, &cfg, pads, 3);
    assert(route.auto_pad[0] == pads[0].id && route.auto_pad[1] == pads[1].id);
    assert(route.pads[0] == 1 && route.pads[1] == 2 && route.primary[0] == 0 && route.primary[1] == 1);
    const HostInputs in = {.cfg = &cfg, .pads = pads, .count = 3, .route = &route};
    bool keyboard_last[2] = {false, false};
    const HostKeyboards keyboards = {0};
    SDL_Event event = {.key = {.type = SDL_EVENT_KEY_DOWN, .scancode = SDL_SCANCODE_Z}};
    host_rumble_source(keyboard_last, &cfg, &route, pads, 3, &keyboards, &event);
    assert(keyboard_last[0] && !keyboard_last[1]);
    event.key.scancode = SDL_SCANCODE_KP_0;
    host_rumble_source(keyboard_last, &cfg, &route, pads, 3, &keyboards, &event);
    assert(keyboard_last[0] && keyboard_last[1]);
    event = (SDL_Event){.gbutton = {.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN, .which = pads[0].id,
                                    .button = SDL_GAMEPAD_BUTTON_SOUTH}};
    host_rumble_source(keyboard_last, &cfg, &route, pads, 3, &keyboards, &event);
    assert(!keyboard_last[0] && keyboard_last[1]);
    event = (SDL_Event){.gaxis = {.type = SDL_EVENT_GAMEPAD_AXIS_MOTION, .which = pads[1].id,
                                  .axis = SDL_GAMEPAD_AXIS_LEFTX, .value = -500}};
    host_rumble_source(keyboard_last, &cfg, &route, pads, 3, &keyboards, &event);
    assert(!keyboard_last[0] && keyboard_last[1]);
    event.gaxis.value = -24000;
    host_rumble_source(keyboard_last, &cfg, &route, pads, 3, &keyboards, &event);
    assert(!keyboard_last[0] && !keyboard_last[1]);

    SDL_Joystick *one = SDL_GetGamepadJoystick(pads[0].handle), *two = SDL_GetGamepadJoystick(pads[1].handle);
    assert(SDL_SetJoystickVirtualButton(one, SDL_GAMEPAD_BUTTON_SOUTH, true));
    assert(SDL_SetJoystickVirtualButton(two, SDL_GAMEPAD_BUTTON_SOUTH, true));
    SDL_UpdateJoysticks();
    uint32_t axes;
    uint16_t brakes;
    assert(host_player_buttons(&in, 0, false, false, &axes, &brakes) == PAD_CROSS);
    assert(host_player_buttons(&in, 1, false, false, &axes, &brakes) == PAD_CROSS);
    /* Menus take every pad through "any controller". */
    assert(host_menu_buttons(&in, false, true) == PAD_CROSS && !host_menu_buttons(&in, true, false));

    assert(config_set(&cfg, "port-1-analog-airbrakes", "on"));
    assert(SDL_SetJoystickVirtualAxis(one, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 8192));
    assert(SDL_SetJoystickVirtualAxis(two, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 8192));
    SDL_UpdateJoysticks();
    assert(host_player_buttons(&in, 0, false, cfg.analog_airbrakes[0], &axes, &brakes) == PAD_CROSS);
    assert(brakes > 127 && brakes < 255);
    assert(host_player_buttons(&in, 1, false, cfg.analog_airbrakes[1], &axes, &brakes) == (PAD_CROSS | PAD_L2));
    assert(!brakes);
    assert(SDL_SetJoystickVirtualAxis(one, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, -32768));
    assert(SDL_SetJoystickVirtualAxis(two, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, -32768));
    assert(SDL_SetJoystickVirtualButton(one, SDL_GAMEPAD_BUTTON_SOUTH, false));
    assert(SDL_SetJoystickVirtualButton(two, SDL_GAMEPAD_BUTTON_SOUTH, false));
    assert(SDL_SetJoystickVirtualAxis(one, SDL_GAMEPAD_AXIS_LEFTX, -16384));
    SDL_UpdateJoysticks();
    /* Digital pads see the stick row as directions; analog ones as the steering byte. */
    assert(host_player_buttons(&in, 0, false, false, &axes, &brakes) == PAD_LEFT && !axes);
    assert(host_player_buttons(&in, 0, true, false, &axes, &brakes) == 0);
    assert(((axes >> 16) & 255) < 128 && (axes >> 24) == 128);
    assert(host_player_buttons(&in, 1, true, false, &axes, &brakes) == 0 && ((axes >> 16) & 255) == 128);

    /* A stick row owns both halves of its axis, against either player's mappings. */
    const InputMapping steer_half = {MAP_PAD_1, AXIS_CODE(LEFTX) | PAD_BIND_NEGATIVE};
    assert(host_map_conflicts(&in, LINK_MAP_PLAYER_1, RACE_FIRE, steer_half));
    assert(host_map_conflicts(&in, LINK_MAP_PLAYER_2, RACE_FIRE, steer_half));
    assert(!host_map_conflicts(&in, LINK_MAP_PLAYER_2, RACE_FIRE, (InputMapping){MAP_PAD_1, AXIS_CODE(RIGHTX)}));
    assert(host_map_conflicts(&in, LINK_MAP_PLAYER_1, LINK_MAP_PITCH, (InputMapping){MAP_PAD_1, AXIS_CODE(LEFTX)}));
    const InputMapping click_1 = {MAP_PAD_1, BUTTON_CODE(RIGHT_STICK)};
    host_map_add(&cfg, &in, LINK_MAP_PLAYER_1, RACE_HYPERTHRUST, click_1);
    /* Race and menu mappings never meet; menu mappings meet each other. */
    assert(!host_map_conflicts(&in, LINK_MAP_MENU, LINK_MENU_NEXT, click_1));
    assert(host_map_conflicts(&in, LINK_MAP_MENU, LINK_MENU_NEXT, steer_half));
    assert(!host_map_conflicts(&in, LINK_MAP_HOTKEYS, LINK_HOTKEY_SCREENSHOT,
                               (InputMapping){MAP_PAD_2, BUTTON_CODE(RIGHT_STICK)}));
    assert(host_map_conflicts(&in, LINK_MAP_HOTKEYS, LINK_HOTKEY_SCREENSHOT,
                              (InputMapping){MAP_PAD_ANY, BUTTON_CODE(RIGHT_STICK)}));
    /* A named pad meets an automatic one only while that slot holds it. An
     * unreferenced name is reused by the next, so look each up when needed. */
    unsigned named = config_map_device(&cfg, false, pads[0].identity, pads[0].label);
    assert(named >= MAP_DEVICE_FIRST);
    assert(host_map_conflicts(&in, LINK_MAP_HOTKEYS, LINK_HOTKEY_SCREENSHOT,
                              (InputMapping){(uint8_t)named, BUTTON_CODE(RIGHT_STICK)}));
    named = config_map_device(&cfg, false, pads[1].identity, pads[1].label);
    assert(!host_map_conflicts(&in, LINK_MAP_HOTKEYS, LINK_HOTKEY_SCREENSHOT,
                               (InputMapping){(uint8_t)named, BUTTON_CODE(RIGHT_STICK)}));
    /* Moving it to a hotkey unassigns the race mapping. */
    host_map_add(&cfg, &in, LINK_MAP_HOTKEYS, LINK_HOTKEY_SCREENSHOT, (InputMapping){MAP_PAD_ANY, BUTTON_CODE(RIGHT_STICK)});
    assert(!row_has(&cfg, LINK_MAP_PLAYER_1, RACE_HYPERTHRUST, click_1));
    assert(row_has(&cfg, LINK_MAP_PLAYER_1, RACE_HYPERTHRUST, (InputMapping){MAP_KEYBOARD, SDL_SCANCODE_W}));
    assert(SDL_SetJoystickVirtualButton(two, SDL_GAMEPAD_BUTTON_RIGHT_STICK, true));
    SDL_UpdateJoysticks();
    assert(host_map_held(&in, LINK_MAP_HOTKEYS, LINK_HOTKEY_SCREENSHOT));
    HostInputs watching = in;
    watching.watching_recording = true;
    assert(host_map_held(&watching, LINK_MAP_HOTKEYS, LINK_HOTKEY_SCREENSHOT));
    const SDL_GamepadButton reserved[] = {SDL_GAMEPAD_BUTTON_NORTH, SDL_GAMEPAD_BUTTON_WEST};
    for (unsigned i = 0; i < 2; ++i) {
        InputMapping *slot = &cfg.map[LINK_MAP_HOTKEYS][LINK_HOTKEY_PAUSE][1];
        *slot = (InputMapping){MAP_PAD_ANY, reserved[i] + 1};
        assert(SDL_SetJoystickVirtualButton(two, reserved[i], true));
        SDL_UpdateJoysticks();
        assert(host_map_held(&in, LINK_MAP_HOTKEYS, LINK_HOTKEY_PAUSE));
        assert(!host_map_held(&watching, LINK_MAP_HOTKEYS, LINK_HOTKEY_PAUSE));
        assert(SDL_SetJoystickVirtualButton(two, reserved[i], false));
        *slot = (InputMapping){0};
    }
    assert(SDL_SetJoystickVirtualButton(two, SDL_GAMEPAD_BUTTON_RIGHT_STICK, false));
    SDL_UpdateJoysticks();

    /* Three mappings per action: a fourth drops the oldest; delete takes the newest. */
    InputMapping *fire = cfg.map[0][RACE_FIRE];
    config_map_add(fire, (InputMapping){MAP_PAD_1, BUTTON_CODE(LEFT_STICK)});
    assert(fire[0].code == SDL_SCANCODE_X && fire[2].code == BUTTON_CODE(LEFT_STICK));
    config_map_add(fire, (InputMapping){MAP_PAD_1, BUTTON_CODE(GUIDE)});
    assert(fire[0].device == MAP_PAD_1 && fire[0].code == BUTTON_CODE(EAST) && fire[2].code == BUTTON_CODE(GUIDE));
    config_map_delete_newest(fire);
    assert(fire[1].code == BUTTON_CODE(LEFT_STICK) && !fire[2].device);
    config_map_delete_newest(fire);
    config_map_delete_newest(fire);
    config_map_delete_newest(fire);
    assert(!fire[0].device);

    /* A pad the other player names is left out of automatic assignment. */
    named = config_map_device(&cfg, false, pads[0].identity, pads[0].label);
    host_map_add(&cfg, &in, LINK_MAP_PLAYER_2, RACE_FIRE, (InputMapping){(uint8_t)named, BUTTON_CODE(EAST)});
    host_route(&route, &cfg, pads, 3);
    assert(!route.auto_pad[0] && route.auto_pad[1] == pads[1].id);
    assert(!route.pads[0] && route.primary[0] == HOST_NO_PAD);
    assert(route.pads[1] == 3 && route.primary[1] == 1);
    assert(SDL_SetJoystickVirtualButton(one, SDL_GAMEPAD_BUTTON_EAST, true));
    SDL_UpdateJoysticks();
    assert(host_player_buttons(&in, 1, false, false, &axes, &brakes) == PAD_CIRCLE);
    assert(host_player_buttons(&in, 0, false, false, &axes, &brakes) == 0);

    /* A reconnect with a new instance keeps its named mappings. */
    HostGamepad removed = pads[0];
    SDL_CloseGamepad(removed.handle);
    assert(SDL_DetachVirtualJoystick(removed.id));
    pads[0] = (HostGamepad){0};
    host_route(&route, &cfg, pads, 3);
    assert(route.pads[1] == 2);
    pads[2] = attach_pad("Pad \xc3\xa9", 0x2345, 1, false);
    /* Linux/SDL with a serial or path can recognize a reconnect under a new instance ID. */
    assert(pads[2].id != removed.id);
    strcpy(pads[2].identity, removed.identity);
    host_route(&route, &cfg, pads, 3);
    assert(route.pads[1] == 6 && !route.auto_pad[0]);
    for (unsigned i = 1; i < 3; i++) {
        SDL_CloseGamepad(pads[i].handle);
        assert(SDL_DetachVirtualJoystick(pads[i].id));
    }
}

static void test_capture(void)
{
    HostGamepad pads[2] = {attach_pad("Capture one", 0x2345, 5, false), attach_pad("Capture two", 0x2345, 6, false)};
    Config cfg;
    config_defaults(&cfg);
    cfg.pads = 2;
    HostRoute route = {0};
    host_route(&route, &cfg, pads, 2);
    const HostInputs in = {.cfg = &cfg, .pads = pads, .count = 2, .route = &route};
    SDL_Joystick *two = SDL_GetGamepadJoystick(pads[1].handle);
    assert(SDL_SetJoystickVirtualButton(two, SDL_GAMEPAD_BUTTON_SOUTH, true));
    SDL_UpdateJoysticks();
    HostCapture capture;
    const LinkInputCommand fire = {LINK_BIND_BEGIN, LINK_MAP_PLAYER_2, LINK_BIND_MAP, RACE_FIRE};
    host_capture_begin(&capture, &fire, &in, 1000);
    assert(!host_capture_pads(&capture, &cfg, &in)); /* confirm was down when capture opened */
    LinkInputMenu menu;
    host_input_menu(&menu, &in, &capture, 1000 + 1000000001ull);
    assert(menu.status == LINK_CAPTURE_WAIT && menu.port == LINK_MAP_PLAYER_2 && menu.kind == LINK_BIND_MAP &&
           menu.action == RACE_FIRE && menu.capture_seconds == HOST_CAPTURE_SECONDS - 1);
    assert(SDL_SetJoystickVirtualButton(two, SDL_GAMEPAD_BUTTON_RIGHT_STICK, true));
    SDL_UpdateJoysticks();
    assert(host_capture_pads(&capture, &cfg, &in) && !capture.target.op);
    const unsigned named = config_map_device(&cfg, false, pads[1].identity, "");
    assert(row_has(&cfg, LINK_MAP_PLAYER_2, RACE_FIRE, (InputMapping){(uint8_t)named, BUTTON_CODE(RIGHT_STICK)}));
    assert(!strcmp(cfg.map_devices[named - MAP_DEVICE_FIRST].label, pads[1].label));

    /* The same physical button through player two's automatic slot conflicts and waits for an answer. */
    const LinkInputCommand pause = {LINK_BIND_BEGIN, LINK_MAP_HOTKEYS, LINK_BIND_MAP, LINK_HOTKEY_PAUSE};
    host_capture_begin(&capture, &pause, &in, 0);
    assert(SDL_SetJoystickVirtualButton(two, SDL_GAMEPAD_BUTTON_SOUTH, false));
    SDL_UpdateJoysticks();
    assert(!host_capture_pads(&capture, &cfg, &in));
    assert(SDL_SetJoystickVirtualButton(two, SDL_GAMEPAD_BUTTON_SOUTH, true));
    SDL_UpdateJoysticks();
    assert(host_capture_pads(&capture, &cfg, &in) && capture.conflict && capture.target.op);
    host_input_menu(&menu, &in, &capture, 0);
    assert(menu.status == LINK_CAPTURE_CONFLICT && !strcmp(menu.candidate, "BUTTON 0"));
    host_map_add(&cfg, &in, LINK_MAP_HOTKEYS, LINK_HOTKEY_PAUSE, capture.candidate);
    assert(!row_has(&cfg, LINK_MAP_PLAYER_2, RACE_ACCELERATE, (InputMapping){MAP_PAD_2, BUTTON_CODE(SOUTH)}));
    assert(!row_has(&cfg, LINK_MAP_MENU, LINK_MENU_CONFIRM, (InputMapping){MAP_PAD_ANY, BUTTON_CODE(SOUTH)}));
    assert(row_has(&cfg, LINK_MAP_PLAYER_1, RACE_ACCELERATE, (InputMapping){MAP_PAD_1, BUTTON_CODE(SOUTH)}));

    /* Keys go to any keyboard while SDL cannot tell keyboards apart; stick rows take no keys. */
    HostKeyboards keyboards = {0};
    const HostInputs typing = {.cfg = &cfg, .pads = pads, .count = 2, .route = &route, .keyboards = &keyboards};
    const LinkInputCommand pitch = {LINK_BIND_BEGIN, LINK_MAP_PLAYER_1, LINK_BIND_MAP, LINK_MAP_PITCH};
    host_capture_begin(&capture, &pitch, &typing, 0);
    assert(!host_capture_key(&capture, &cfg, &typing, 3, SDL_SCANCODE_K) && capture.target.op);
    const LinkInputCommand start = {LINK_BIND_BEGIN, LINK_MAP_MENU, LINK_BIND_MAP, LINK_MENU_START};
    host_capture_begin(&capture, &start, &typing, 0);
    assert(!host_capture_key(&capture, &cfg, &typing, 3, SDL_SCANCODE_ESCAPE));
    assert(host_capture_key(&capture, &cfg, &typing, 3, SDL_SCANCODE_K) && !capture.target.op);
    assert(row_has(&cfg, LINK_MAP_MENU, LINK_MENU_START, (InputMapping){MAP_KEYBOARD, SDL_SCANCODE_K}));
    for (unsigned i = 0; i < 2; i++) {
        SDL_CloseGamepad(pads[i].handle);
        assert(SDL_DetachVirtualJoystick(pads[i].id));
    }
}

static void test_keyboards(void)
{
    Config cfg;
    config_defaults(&cfg);
    cfg.pads = 2;
    HostRoute route = {0};
    host_route(&route, &cfg, NULL, 0);
    HostKeyboards keyboards = {.distinct = true};
    bool keys[SDL_SCANCODE_COUNT] = {[SDL_SCANCODE_M] = true, [SDL_SCANCODE_Z] = true};
    HostInputs in = {.cfg = &cfg, .route = &route, .keyboards = &keyboards, .keys = keys};
    SDL_KeyboardEvent key = {.which = 7, .scancode = SDL_SCANCODE_M, .down = true};
    host_keyboard_event(&keyboards, &key, "Left \"board\"");
    const unsigned left = host_keyboard_device(&cfg, &keyboards, 7);
    assert(left >= MAP_DEVICE_FIRST && !strcmp(cfg.map_devices[left - MAP_DEVICE_FIRST].id, "Left 'board'"));
    const InputMapping left_m = {(uint8_t)left, SDL_SCANCODE_M};
    host_map_add(&cfg, &in, LINK_MAP_PLAYER_1, RACE_FIRE, left_m);
    const unsigned right = config_map_device(&cfg, true, "Right board", "RIGHT BOARD");
    assert(right != left);
    assert(!host_map_conflicts(&in, LINK_MAP_PLAYER_2, RACE_FIRE, (InputMapping){(uint8_t)right, SDL_SCANCODE_M}));
    assert(host_map_conflicts(&in, LINK_MAP_PLAYER_2, RACE_FIRE, (InputMapping){MAP_KEYBOARD, SDL_SCANCODE_M}));
    uint32_t axes;
    uint16_t brakes;
    assert(host_player_buttons(&in, 0, false, false, &axes, &brakes) == (PAD_CROSS | PAD_CIRCLE));
    /* The same key on another keyboard is not this keyboard's. */
    key.down = false;
    host_keyboard_event(&keyboards, &key, NULL);
    key.which = 8;
    key.down = true;
    host_keyboard_event(&keyboards, &key, "Right board");
    assert(host_player_buttons(&in, 0, false, false, &axes, &brakes) == PAD_CROSS);
    /* A typing field keeps letters out of every mapping. */
    in.text = true;
    assert(host_player_buttons(&in, 0, false, false, &axes, &brakes) == 0);
    in.text = false;

    /* A hotkey takes its key from race and menu mappings alike. */
    host_map_add(&cfg, &in, LINK_MAP_HOTKEYS, LINK_HOTKEY_PAUSE, (InputMapping){MAP_KEYBOARD, SDL_SCANCODE_Z});
    assert(!row_has(&cfg, LINK_MAP_PLAYER_1, RACE_ACCELERATE, (InputMapping){MAP_KEYBOARD, SDL_SCANCODE_Z}));
    assert(!row_has(&cfg, LINK_MAP_MENU, LINK_MENU_CONFIRM, (InputMapping){MAP_KEYBOARD, SDL_SCANCODE_Z}));
    assert(host_map_held(&in, LINK_MAP_HOTKEYS, LINK_HOTKEY_PAUSE));
    in.blocked = SDL_SCANCODE_Z;
    assert(!host_map_held(&in, LINK_MAP_HOTKEYS, LINK_HOTKEY_PAUSE));
    in.blocked = SDL_SCANCODE_UNKNOWN;

    /* Alt+F4 must not cycle downsampling, even if Alt is released before polling. */
    for (unsigned i = 0; i < 2; i++) {
        key = (SDL_KeyboardEvent){.scancode = SDL_SCANCODE_F4, .down = true,
                                  .mod = i ? SDL_KMOD_RALT : SDL_KMOD_LALT};
        keys[SDL_SCANCODE_F4] = true;
        assert(host_keyboard_event(&keyboards, &key, NULL));
        assert(!host_map_held(&in, LINK_MAP_HOTKEYS, LINK_HOTKEY_BOX));
        assert(host_map_held(&in, LINK_MAP_HOTKEYS, LINK_HOTKEY_PAUSE));
        key.mod = SDL_KMOD_NONE;
        key.repeat = true;
        assert(host_keyboard_event(&keyboards, &key, NULL));
        assert(!host_map_held(&in, LINK_MAP_HOTKEYS, LINK_HOTKEY_BOX));
        key.repeat = false;
        key.down = false;
        host_keyboard_event(&keyboards, &key, NULL);
        key.down = true;
        assert(!host_keyboard_event(&keyboards, &key, NULL));
        assert(host_map_held(&in, LINK_MAP_HOTKEYS, LINK_HOTKEY_BOX));
        key.down = false;
        host_keyboard_event(&keyboards, &key, NULL);
        keys[SDL_SCANCODE_F4] = false;
    }

    /* Resetting defaults never takes the other player's key. */
    host_map_add(&cfg, &in, LINK_MAP_PLAYER_2, RACE_FIRE, (InputMapping){MAP_KEYBOARD, SDL_SCANCODE_W});
    host_map_reset(&cfg, &in, LINK_MAP_PLAYER_1);
    assert(!row_has(&cfg, LINK_MAP_PLAYER_1, RACE_HYPERTHRUST, (InputMapping){MAP_KEYBOARD, SDL_SCANCODE_W}));
    assert(!row_has(&cfg, LINK_MAP_PLAYER_1, RACE_ACCELERATE, (InputMapping){MAP_KEYBOARD, SDL_SCANCODE_Z}));
    assert(row_has(&cfg, LINK_MAP_PLAYER_1, RACE_FIRE, (InputMapping){MAP_KEYBOARD, SDL_SCANCODE_X}));
    keys[SDL_SCANCODE_W] = true;
    assert(host_player_buttons(&in, 0, false, false, &axes, &brakes) == 0);
    assert(host_player_buttons(&in, 1, false, false, &axes, &brakes) == PAD_CIRCLE);

    /* Page Up/Down page menus as L1/R1 do. */
    memset(keys, 0, sizeof keys);
    keys[SDL_SCANCODE_PAGEUP] = true;
    assert(host_menu_buttons(&in, true, false) == PAD_L1);
    keys[SDL_SCANCODE_PAGEUP] = false;
    keys[SDL_SCANCODE_PAGEDOWN] = true;
    assert(host_menu_buttons(&in, true, false) == PAD_R1);
}

static void test_e_mode_chord(void)
{
    HostGamepad pad = attach_pad("DualShock controls", 0x2345, 4, false);
    SDL_Joystick *stick = SDL_GetGamepadJoystick(pad.handle);
    const SDL_GamepadButton buttons[] = {
        SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDL_GAMEPAD_BUTTON_BACK,
    };
    for (unsigned i = 0; i < sizeof buttons / sizeof buttons[0]; ++i)
        assert(SDL_SetJoystickVirtualButton(stick, buttons[i], true));
    assert(SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MAX));
    SDL_UpdateJoysticks();
    host_e_controller_mode(&pad);
    assert(!pad.e_digital && !pad.e_chord);
    assert(SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MAX));
    SDL_UpdateJoysticks();
    for (unsigned i = 0; i < 4; ++i) {
        host_e_controller_mode(&pad);
        assert(pad.e_digital && pad.e_chord);
    }
    assert(SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_BACK, false));
    SDL_UpdateJoysticks();
    host_e_controller_mode(&pad);
    assert(pad.e_digital && pad.e_chord);
    assert(SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_BACK, true));
    SDL_UpdateJoysticks();
    host_e_controller_mode(&pad);
    assert(pad.e_digital && pad.e_chord);
    for (unsigned i = 0; i < sizeof buttons / sizeof buttons[0]; ++i)
        assert(SDL_SetJoystickVirtualButton(stick, buttons[i], false));
    assert(SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MIN));
    assert(SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MIN));
    SDL_UpdateJoysticks();
    host_e_controller_mode(&pad);
    assert(pad.e_digital && !pad.e_chord);
    for (unsigned i = 0; i < sizeof buttons / sizeof buttons[0]; ++i)
        assert(SDL_SetJoystickVirtualButton(stick, buttons[i], true));
    assert(SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MAX));
    assert(SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MAX));
    SDL_UpdateJoysticks();
    host_e_controller_mode(&pad);
    assert(!pad.e_digital && pad.e_chord);
    SDL_CloseGamepad(pad.handle);
    assert(SDL_DetachVirtualJoystick(pad.id));
}

static void test_gamepad_capture(void)
{
    const HostGamepad pad = attach_pad("Steam Controller", 0x28de, 0x1302, false);
    SDL_Joystick *stick = SDL_GetGamepadJoystick(pad.handle);
    uint64_t held = 0;
    assert(SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_SOUTH, true));
    SDL_UpdateJoysticks();
    host_pad_capture(&pad, &held, LINK_BIND_PAD); /* confirm is down when capture opens */

    assert(SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_MISC6, true));
    SDL_UpdateJoysticks();
    assert(!host_pad_capture(&pad, &held, LINK_BIND_PAD)); /* Button 24 is right grip touch */

    assert(SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_MISC5, true));
    assert(SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_MISC3, true));
    assert(SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_MISC4, true));
    SDL_UpdateJoysticks();
    assert(!host_pad_capture(&pad, &held, LINK_BIND_PAD)); /* touching sticks/grips must never win capture */

    assert(SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_EAST, true));
    SDL_UpdateJoysticks();
    assert(host_pad_capture(&pad, &held, LINK_BIND_PAD) == SDL_GAMEPAD_BUTTON_EAST + 1);
    assert(!host_pad_capture(&pad, &held, LINK_BIND_PAD)); /* still held, not a new press */
    assert(SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_MISC2, true));
    SDL_UpdateJoysticks();
    assert(host_pad_capture(&pad, &held, LINK_BIND_PAD) == SDL_GAMEPAD_BUTTON_MISC2 + 1); /* trackpad click */
    assert(SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_RIGHTX, -20000));
    assert(SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_START, true));
    SDL_UpdateJoysticks();
    assert(host_pad_capture(&pad, &held, LINK_BIND_AXIS) == (PAD_BIND_AXIS | PAD_BIND_NEGATIVE | (SDL_GAMEPAD_AXIS_RIGHTX + 1)));
    assert(SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_RIGHTX, 20000));
    SDL_UpdateJoysticks();
    assert(host_pad_capture(&pad, &held, LINK_BIND_AXIS) == (PAD_BIND_AXIS | (SDL_GAMEPAD_AXIS_RIGHTX + 1)));
    assert(SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 20000));
    SDL_UpdateJoysticks();
    assert(host_pad_capture(&pad, &held, LINK_BIND_AXIS) == (PAD_BIND_AXIS | (SDL_GAMEPAD_AXIS_LEFT_TRIGGER + 1)));
    assert(SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_SOUTH, false));
    SDL_UpdateJoysticks();
    assert(!host_pad_capture(&pad, &held, LINK_BIND_PAD));
    assert(SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_SOUTH, true));
    SDL_UpdateJoysticks();
    assert(host_pad_capture(&pad, &held, LINK_BIND_PAD) == SDL_GAMEPAD_BUTTON_SOUTH + 1);

    assert(SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_RIGHTX, 0));
    assert(SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, -32768));
    SDL_UpdateJoysticks();
    assert(!host_pad_capture(&pad, &held, LINK_BIND_STICK));
    assert(SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 20000));
    SDL_UpdateJoysticks();
    assert(!host_pad_capture(&pad, &held, LINK_BIND_STICK));
    const uint16_t stick_axis = PAD_BIND_AXIS | (SDL_GAMEPAD_AXIS_RIGHTX + 1);
    assert(SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_RIGHTX, -20000));
    SDL_UpdateJoysticks();
    assert(host_pad_capture(&pad, &held, LINK_BIND_STICK) == stick_axis);
    assert(SDL_SetJoystickVirtualAxis(stick, SDL_GAMEPAD_AXIS_RIGHTX, 20000));
    SDL_UpdateJoysticks();
    assert(host_pad_capture(&pad, &held, LINK_BIND_STICK) == stick_axis);

    /* In SDL's newer mapping, Misc3 is a trigger click and Misc6 is absent. */
    assert(SDL_SetGamepadMapping(pad.id, "00000000000000000000000000000000,Trigger click,misc3:b22,"));
    assert(SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_MISC3, false));
    SDL_UpdateJoysticks();
    HostGamepad trigger_click_pad;
    host_gamepad_opened(&trigger_click_pad, pad.handle, pad.id);
    held = 0;
    host_pad_capture(&trigger_click_pad, &held, LINK_BIND_PAD);
    assert(SDL_SetJoystickVirtualButton(stick, SDL_GAMEPAD_BUTTON_MISC3, true));
    SDL_UpdateJoysticks();
    assert(host_pad_capture(&trigger_click_pad, &held, LINK_BIND_PAD) == SDL_GAMEPAD_BUTTON_MISC3 + 1);
    SDL_CloseGamepad(pad.handle);
    assert(SDL_DetachVirtualJoystick(pad.id));

    const HostGamepad other = attach_pad("Other controller", 0x2345, 0x1302, false);
    held = 0;
    assert(SDL_SetJoystickVirtualButton(SDL_GetGamepadJoystick(other.handle), SDL_GAMEPAD_BUTTON_MISC6, true));
    SDL_UpdateJoysticks();
    assert(host_pad_capture(&other, &held, LINK_BIND_PAD) == SDL_GAMEPAD_BUTTON_MISC6 + 1);
    SDL_CloseGamepad(other.handle);
    assert(SDL_DetachVirtualJoystick(other.id));
}

static void test_gamepad_labels(void)
{
    const HostGamepad pads[] = {attach_pad("Label fixture", 0x2345, 3, false),
                                attach_pad("Other player", 0x2345, 4, false)};
    Config cfg;
    config_defaults(&cfg);
    HostRoute route = {0};
    host_route(&route, &cfg, pads, 2);
    const HostInputs in = {.cfg = &cfg, .pads = pads, .count = 2, .route = &route};
    const HostCapture conflict = {
        .target = {LINK_BIND_BEGIN, LINK_MAP_PLAYER_1, LINK_BIND_MAP, RACE_FIRE},
        .candidate = {MAP_PAD_1, BUTTON_CODE(SOUTH)}, .conflict = true,
    };
    static const struct {
        const char *type, *south, *east, *west, *north, *left_trigger, *right_shoulder;
    } families[] = {
        {"standard", "BUTTON 0", "BUTTON 1", "BUTTON 2", "BUTTON 3", "LEFT TRIGGER", "BUTTON 10"},
        {"ps5", "CROSS", "CIRCLE", "SQUARE", "TRIANGLE", "L2", "R1"},
        {"xboxone", "A", "B", "X", "Y", "LT", "RB"},
        {"switchpro", "B", "A", "Y", "X", "ZL", "R"},
#if SDL_VERSION_ATLEAST(3, 4, 0)
        {"gamecube", "A", "X", "B", "Y", "L", "Z"},
        {"steam", "A", "B", "X", "Y", "LT", "RB"},
#endif
    };
    LinkInputMenu menu;
    for (unsigned i = 0; i < sizeof families / sizeof *families; i++) {
        char mapping[200];
        snprintf(mapping, sizeof mapping, "00000000000000000000000000000000,Labels,"
                 "a:b0,b:b1,x:b2,y:b3,back:b4,rightshoulder:b10,lefttrigger:a4,type:%s,", families[i].type);
        assert(SDL_SetGamepadMapping(pads[0].id, mapping));
        host_input_menu(&menu, &in, &conflict, 0);
        /* Slot 0 is the keyboard default, slot 1 the controller's. */
        const char (*labels)[LINK_MAP_SLOTS][LINK_INPUT_LABEL] = menu.map_labels[LINK_MAP_PLAYER_1];
        assert(!strcmp(labels[RACE_ACCELERATE][0], "Z"));
        assert(!strcmp(labels[RACE_ACCELERATE][1], families[i].south));
        assert(!strcmp(labels[RACE_FIRE][1], families[i].east));
        assert(!strcmp(labels[RACE_DROP][1], families[i].west));
        assert(!strcmp(labels[RACE_VIEW][1], families[i].north));
        assert(!strcmp(labels[RACE_BRAKE_LEFT][1], families[i].left_trigger));
        assert(!strcmp(labels[RACE_HYPERTHRUST][1], families[i].right_shoulder));
        assert(!strcmp(labels[LINK_MAP_PITCH][0], "LEFT Y") && !strcmp(labels[LINK_MAP_STEER][0], "LEFT X"));
        assert(!strcmp(menu.candidate, families[i].south));
        assert(menu.status == LINK_CAPTURE_CONFLICT && menu.port == LINK_MAP_PLAYER_1 && menu.action == RACE_FIRE);
        assert(!strcmp(menu.map_labels[LINK_MAP_PLAYER_2][RACE_ACCELERATE][1], "BUTTON 0"));
        assert(!strcmp(menu.map_labels[LINK_MAP_MENU][LINK_MENU_UP][2], "LEFT Y NEG"));
        assert(!strcmp(menu.map_labels[LINK_MAP_HOTKEYS][LINK_HOTKEY_SCREENSHOT][0], "F12"));
        assert(!menu.map_labels[LINK_MAP_HOTKEYS][LINK_HOTKEY_SCREENSHOT][1][0]);
    }
    /* With no controller to ask, SDL's own button names stand in. */
    const HostRoute none = {0};
    host_input_menu(&menu, &(HostInputs){.cfg = &cfg, .route = &none}, &(HostCapture){0}, 0);
    assert(!strcmp(menu.map_labels[LINK_MAP_PLAYER_1][RACE_ACCELERATE][1], "A"));
    assert(!menu.status && !menu.candidate[0]);
    for (unsigned i = 0; i < 2; i++) {
        SDL_CloseGamepad(pads[i].handle);
        assert(SDL_DetachVirtualJoystick(pads[i].id));
    }
}

static void test_trigger_feedback(void)
{
    const HostGamepad pads[] = {attach_pad("DualSense without enhanced output", 0x054c, 0x0ce6, false),
                                attach_pad("DualSense with enhanced output", 0x054c, 0x0ce6, true),
                                attach_pad("Steam Controller", 0x28de, 0x1302, true)};
    Config cfg;
    config_defaults(&cfg);
    LinkInputMenu menu;
    const HostCapture capture = {0};
    HostRoute route = {.pads = {1u << 0, 1u << 1}};
    const HostInputs in = {.cfg = &cfg, .pads = pads, .count = 3, .route = &route};
    host_input_menu(&menu, &in, &capture, 0);
    assert(menu.adaptive_ports == (1u << 1));
    route = (HostRoute){.pads = {1u << 1 | 1u << 2, 1u << 2}};
    host_input_menu(&menu, &in, &capture, 0);
    assert(menu.adaptive_ports == (1u << 0));
    route = (HostRoute){.pads = {0, 1u << 2}};
    host_input_menu(&menu, &in, &capture, 0);
    assert(!menu.adaptive_ports);
    for (unsigned i = 0; i < 3; i++) {
        SDL_CloseGamepad(pads[i].handle);
        assert(SDL_DetachVirtualJoystick(pads[i].id));
    }
}

static void test_video_presets(void)
{
    for (VideoPreset preset = VIDEO_CLASSIC; preset < VIDEO_CUSTOM; preset++) {
        VideoProfile p = video_preset(preset);
        const unsigned renderer = preset < VIDEO_MODERN ? TIMING_C : TIMING_R;
        assert(video_match(&p, renderer) == preset);
        assert(video_match(&p, renderer == TIMING_C ? TIMING_R : TIMING_C) == VIDEO_CUSTOM);
        p.box = 1;
        assert(video_match(&p, renderer) == (renderer == TIMING_C ? preset : VIDEO_CUSTOM));
        p.box = 0;
        p.input_lag_original = !p.input_lag_original;
        assert(video_match(&p, renderer) == VIDEO_CUSTOM);
    }
    VideoProfile p = video_preset(VIDEO_REMASTERED);
    p.steps = 0;
    assert(video_match(&p, TIMING_R) == VIDEO_CUSTOM);
    p.draw_distance = video_preset(VIDEO_MODERN).draw_distance;
    assert(video_match(&p, TIMING_R) == VIDEO_MODERN);
    p = video_preset(VIDEO_RIDICULOUS);
    p.resolution = 0;
    assert(video_match(&p, TIMING_R) == VIDEO_CUSTOM);
}

static void test_config(const char *directory)
{
    Config cfg;
    config_defaults(&cfg);
    ViewList views;
    assert(!config_set(&cfg, "view", "l") && cfg.view.cells[0].r);
    assert(view_from_text("l", &views) && !views.cells[0].classic && !views.cells[0].r);
    assert(!strcmp(machine_name(views.machines[0]), "g"));
    assert(view_from_text("l,c", &views) && views.count == 1 && views.cell_count == 2);
    assert(views.cells[1].classic && views.cells[1].machine == views.cells[0].machine);
    assert(view_from_text("C, l", &views) && views.cells[0].classic && !views.cells[1].classic);
    assert(!view_from_text("c,c", &views));
#ifdef SHIP_PROCESSES
    assert(view_from_text("c,e,r,l", &views) && views.count == 2 && views.cell_count == 4);
    assert(views.machines[0] == MACHINE_E && views.machines[1] == MACHINE_G);
    assert(views.cells[0].machine == 1 && views.cells[1].machine == 0 &&
           views.cells[2].machine == 1 && views.cells[3].machine == 1);
    assert(view_from_text("e,c,r", &views) && views.count == 2 && views.machines[1] == MACHINE_G);
    assert(view_from_text("c,r,l,e", &views) && views.machines[0] == MACHINE_E);
    assert(views.cells[0].machine == 1 && views.cells[1].machine == 1 &&
           views.cells[2].machine == 1 && views.cells[3].machine == 0);
    assert(!view_from_text("e,l,c,r,c", &views));
#endif
    const unsigned video_actions[] = {LINK_HOTKEY_BOX, LINK_HOTKEY_RESOLUTION_DOWN, LINK_HOTKEY_RESOLUTION_UP};
    for (unsigned k = 0; k < 3; k++) {
        unsigned matches = 0;
        for (unsigned p = 0; p < LINK_MAP_PAGES; p++)
            for (unsigned r = 0; r < LINK_MAP_ROWS; r++)
                for (unsigned s = 0; s < LINK_MAP_SLOTS; s++) {
                    const InputMapping m = cfg.map[p][r][s];
                    if (m.device != MAP_KEYBOARD || m.code != SDL_SCANCODE_F4 + k) continue;
                    assert(p == LINK_MAP_HOTKEYS && r == video_actions[k]);
                    matches++;
                }
        assert(matches == 1);
    }
    const unsigned boxes[] = {0, 1, 2, 4, 8, 0, 1};
    for (unsigned i = 1; i < sizeof boxes / sizeof *boxes; i++)
        assert(r_next_box(boxes[i - 1], 16) == boxes[i]);
    assert(r_next_box(2, 6) == 0);
    assert(r_hotkey_resolution(0, 0, 16, 3, -1) == 0);
    assert(r_hotkey_resolution(1, 0, 16, 3, -1) == 0);
    assert(r_hotkey_resolution(16, 0, 16, 3, 1) == 16);
    assert(r_hotkey_resolution(0, 4, 16, 13, -1) == 0);
    assert(r_hotkey_resolution(8, 4, 16, 13, -1) == 0);
    assert(r_hotkey_resolution(16, 4, 16, 13, 1) == 16);
    assert(r_step_resolution(8, 2, 16, -1) == 6);
    assert(r_step_resolution(8, 2, 16, 1) == 10);
    assert(r_step_resolution(1, 0, 16, -1) == 0);
    assert(r_step_resolution(0, 0, 16, 1) == 1);
    assert(setenv("XDG_CONFIG_HOME", directory, 1) == 0);
    char folder[256];
    snprintf(folder, sizeof folder, "%s/ship3out", directory);
    assert(mkdir(folder, 0700) == 0);
    assert(video_match(&cfg.video[TIMING_C], TIMING_C) == VIDEO_CLASSIC);
    assert(video_match(&cfg.video[TIMING_R], TIMING_R) == VIDEO_REMASTERED);
    FILE *profile = fopen(config_default_path(), "w");
    assert(profile && fputs("analog-airbrakes = on\nadaptive-airbrakes = strong\nclassic-background = on\nlanguage = ask\ncolor = 16bit\n",
                            profile) >= 0);
    assert(fclose(profile) == 0 && config_load(&cfg, config_default_path()));
    assert(cfg.video[TIMING_C].color == COLOUR_TRUNCATE && cfg.video[TIMING_R].color == COLOUR_TRUNCATE);
    assert(config_set(&cfg, "r-color", "auto") && cfg.video[TIMING_R].color == COLOUR_TRUE &&
           cfg.video[TIMING_C].color == COLOUR_TRUNCATE);
    assert(config_set(&cfg, "c-color", "32bit") && cfg.video[TIMING_C].color == COLOUR_TRUE);
    assert(config_set(&cfg, "r-color", "16bit-dithered") && cfg.video[TIMING_C].color == COLOUR_TRUE);
    assert(cfg.analog_airbrakes[0] && cfg.analog_airbrakes[1]);
    assert(cfg.trigger_feedback[0] == 2 && cfg.trigger_feedback[1] == 2);
    assert(config_set(&cfg, "port-2-analog-airbrakes", "off"));
    assert(config_set(&cfg, "port-1-trigger-feedback", "light"));
    assert(config_set(&cfg, "touch-overlay", "off") && config_set(&cfg, "touch-steering", "digital"));
    assert(!config_set(&cfg, "touch-overlay", "hidden") && !config_set(&cfg, "touch-steering", "stick"));
    assert(cfg.osd_mode == OSD_OFF);
    assert(config_set(&cfg, "overlay", "on") && cfg.osd_mode == OSD_FPS);
    assert(config_set(&cfg, "overlay", "off") && cfg.osd_mode == OSD_OFF);
    assert(config_set(&cfg, "overlay", "fps") && cfg.osd_mode == OSD_FPS);
    assert(config_set(&cfg, "overlay", "graph") && cfg.osd_mode == OSD_GRAPH);
    assert(config_set(&cfg, "overlay", "detailed") && cfg.osd_mode == OSD_FULL);
    assert(config_set(&cfg, "overlay", "dev") && cfg.osd_mode == OSD_CURRENT);
    assert(!config_set(&cfg, "overlay", "current") && !config_set(&cfg, "overlay", "invalid"));
    assert(config_set(&cfg, "classic-background", "off"));

    /* Older profiles: one key, button and axis per action replace that device's mapping. */
    assert(config_set(&cfg, "port-1-key-accelerate", "K"));
    assert(row_has(&cfg, 0, RACE_ACCELERATE, (InputMapping){MAP_KEYBOARD, SDL_SCANCODE_K}));
    assert(!row_has(&cfg, 0, RACE_ACCELERATE, (InputMapping){MAP_KEYBOARD, SDL_SCANCODE_Z}));
    assert(config_set(&cfg, "port-1-key-fire", "J"));
    assert(config_set(&cfg, "port-1-pad-fire", SDL_GetGamepadStringForButton(SDL_GAMEPAD_BUTTON_WEST)));
    assert(row_has(&cfg, 0, RACE_FIRE, (InputMapping){MAP_PAD_1, BUTTON_CODE(WEST)}));
    assert(config_set(&cfg, "port-2-input", "keyboard"));
    assert(config_set(&cfg, "port-1-button-fire", "b"));
    assert(config_set(&cfg, "port-1-axis-fire", "rightx-"));
    assert(!config_set(&cfg, "port-1-button-fire", "rightx-"));
    assert(!config_set(&cfg, "port-1-axis-fire", "b"));
    /* One controller binding per action: the axis replaced the button. */
    const InputMapping fire[LINK_MAP_SLOTS] = {
        {MAP_KEYBOARD, SDL_SCANCODE_J}, {MAP_PAD_1, AXIS_CODE(RIGHTX) | PAD_BIND_NEGATIVE},
    };
    assert(!memcmp(cfg.map[0][RACE_FIRE], fire, sizeof fire));
    assert(config_set(&cfg, "port-1-steering-axis", "righty-"));
    assert(!config_set(&cfg, "port-1-steering-axis", "lefttrigger"));
    assert(cfg.map[0][LINK_MAP_STEER][0].code == AXIS_CODE(RIGHTY) && !cfg.map[0][LINK_MAP_STEER][1].device);
    assert(config_set(&cfg, "port-1-axis-up", "rightx-"));
    assert(cfg.map[0][LINK_MAP_PITCH][0].code == AXIS_CODE(RIGHTX));
    assert(config_set(&cfg, "port-1-pitch-axis", "lefty") && !config_set(&cfg, "port-1-pitch-axis", "righttrigger"));
    assert(cfg.map[0][LINK_MAP_PITCH][0].code == AXIS_CODE(LEFTY) && !cfg.map[0][LINK_MAP_PITCH][1].device);
    assert(cfg.original.present == 1u << LINK_ORIGINAL_MONO && !cfg.original.value[LINK_ORIGINAL_MONO]);
    assert(config_set(&cfg, "port-1-pad-left", "dpup"));
    assert(row_has(&cfg, 0, RACE_LEFT, (InputMapping){MAP_PAD_1, BUTTON_CODE(DPAD_UP)}));
    assert(!row_has(&cfg, 0, RACE_LEFT, (InputMapping){MAP_PAD_1, BUTTON_CODE(DPAD_LEFT)}));
    /* A chosen controller becomes a named device; "none" unassigns the pad mappings. */
    const char *identity = "s0123456789abcdef0123456789abcdef0123456789abcdef";
    assert(!config_set(&cfg, "port-2-controller", "s0123"));
    assert(config_set(&cfg, "port-2-controller", identity));
    const unsigned chosen = cfg.legacy_pad[1];
    assert(chosen >= MAP_DEVICE_FIRST && !strcmp(cfg.map_devices[chosen - MAP_DEVICE_FIRST].id, identity));
    assert(row_has(&cfg, 1, RACE_ACCELERATE, (InputMapping){(uint8_t)chosen, BUTTON_CODE(SOUTH)}));
    assert(config_set(&cfg, "port-2-pad-fire", "a"));
    assert(row_has(&cfg, 1, RACE_FIRE, (InputMapping){(uint8_t)chosen, BUTTON_CODE(SOUTH)}));
    assert(config_set(&cfg, "port-1-controller", "none") && config_set(&cfg, "port-1-pad-drop", "a"));
    for (unsigned r = 0; r < LINK_MAP_PLAYER_ACTIONS; r++)
        for (unsigned s = 0; s < LINK_MAP_SLOTS; s++)
            assert(cfg.map[0][r][s].device == MAP_NONE || cfg.map[0][r][s].device == MAP_KEYBOARD);
    assert(config_set(&cfg, "port-1-controller", "auto") && cfg.legacy_pad[0] == MAP_PAD_1);

    /* Current profiles: the first line of a row replaces its defaults. */
    assert(config_set(&cfg, "hotkey-pause-2", "pad start"));
    assert(config_set(&cfg, "hotkey-pause-1", "key Pause"));
    assert(cfg.map[LINK_MAP_HOTKEYS][LINK_HOTKEY_PAUSE][0].code == SDL_SCANCODE_PAUSE &&
           cfg.map[LINK_MAP_HOTKEYS][LINK_HOTKEY_PAUSE][1].device == MAP_PAD_ANY);
    assert(config_set(&cfg, "menu-confirm-1", "none") && !cfg.map[LINK_MAP_MENU][LINK_MENU_CONFIRM][0].device);
    assert(config_set(&cfg, "port-1-map-analog-steer-1", "pad-1 leftx"));
    assert(!config_set(&cfg, "port-1-map-analog-steer-2", "pad-1 leftx-"));
    assert(!config_set(&cfg, "port-1-map-analog-steer-2", "key A"));
    assert(!config_set(&cfg, "port-1-map-fire-4", "key A"));
    assert(!config_set(&cfg, "port-1-map-fire-1", "key Escape"));
    assert(!config_set(&cfg, "port-1-map-fire-1", "device-9 a"));
    assert(config_set(&cfg, "device-9", "keyboard Left board"));
    assert(config_set(&cfg, "port-2-map-drop-1", "device-9 Keypad Enter"));
    assert(cfg.map[1][RACE_DROP][0].device == MAP_DEVICE_FIRST + 8 &&
           cfg.map[1][RACE_DROP][0].code == SDL_SCANCODE_KP_ENTER && !cfg.map[1][RACE_DROP][1].device);
    assert(config_set(&cfg, "language", "2") && config_set(&cfg, "gpu-adapter", "0"));
    assert(config_update_page(&cfg, 20000) == UPDATE_CONSENT);
    assert(config_set(&cfg, "startup-updates", "off") && config_update_page(&cfg, 20000) == 0);
    assert(config_set(&cfg, "startup-updates", "on") && config_set(&cfg, "last-update-check", "20000"));
    assert(!config_update_page(&cfg, 30800) && config_update_page(&cfg, 30801) == UPDATE_DUE);
    assert(config_set(&cfg, "music-track", "65538"));
    assert(!config_set(&cfg, "music-track", "4294967296"));
    assert(config_set(&cfg, "aspect", "16:9") && config_set(&cfg, "r-aspect", "4:3"));
    assert(config_set(&cfg, "input-lag", "original") && config_set(&cfg, "c-input-lag", "reduced"));
    assert(config_set(&cfg, "c-vsync", "off") && config_set(&cfg, "r-vsync", "on"));
    assert(config_set(&cfg, "c-fps", "uncapped") && config_set(&cfg, "c-sim-steps", "8"));
    assert(config_set(&cfg, "r-fps", "120") && config_set(&cfg, "r-sim-steps", "2"));
    assert(!config_set(&cfg, "c-custom-resolution", "17x") && !cfg.has_custom[TIMING_C]);
    assert(!config_set(&cfg, "c-custom-box", "2x"));
    assert(config_set(&cfg, "c-custom-resolution", "16x"));
    assert(!config_set(&cfg, "r-custom-sim-steps", "9") && !cfg.has_custom[TIMING_R]);
    assert(config_set(&cfg, "c-custom-fps", "60") && config_set(&cfg, "c-custom-sim-steps", "3"));
    assert(config_set(&cfg, "r-custom-resolution", "12x") && config_set(&cfg, "r-custom-box", "3x"));
    assert(config_set(&cfg, "r-custom-draw-distance", "original") && config_set(&cfg, "r-custom-vsync", "off"));
    assert(config_set(&cfg, "presentation", "original"));
    assert(config_save(&cfg));
    cfg.gpu_adapter = -1;
    assert(config_save(&cfg));
    Config loaded;
    config_defaults(&loaded);
    assert(config_load(&loaded, config_default_path()));
    assert(loaded.has_custom[TIMING_C] && loaded.has_custom[TIMING_R]);
    const VideoProfile *custom = &loaded.custom[TIMING_R];
    assert(custom->resolution == 12 && custom->box == 3 && custom->vsync == R_VSYNC_REQUIRED);
    assert(custom->draw_distance == video_preset(VIDEO_MODERN).draw_distance);
    assert(loaded.custom[TIMING_C].steps == 3 && loaded.custom[TIMING_C].fps == R_FPS_60);
    assert(loaded.custom[TIMING_C].resolution == 16);
    assert(loaded.view.cells[0].classic && !loaded.view.cells[0].r);
    const VideoProfile *t = &loaded.video[timing_profile(&loaded.view)];
    assert(t->fps == R_FPS_UNCAPPED && t->steps == 8 && t->color == COLOUR_TRUE);
    assert(t->aspect == ASPECT_16_9 && !t->input_lag_original && t->vsync == R_VSYNC_REQUIRED);
    assert(config_set(&loaded, "presentation", "remastered"));
    assert(loaded.view.cells[0].r && !loaded.view.cells[0].classic);
    t = &loaded.video[timing_profile(&loaded.view)];
    assert(t->fps == R_FPS_120 && t->steps == 2 && t->color == COLOUR_DITHER);
    assert(t->aspect == ASPECT_4_3 && t->input_lag_original && t->vsync && !t->box && !t->resolution);
    assert(loaded.startup_updates == 1 && loaded.last_update_check == 20000);
    assert(!memcmp(cfg.map, loaded.map, sizeof cfg.map));
    for (unsigned i = 0; i < CONFIG_MAP_DEVICES; i++) {
        bool used = false;
        for (unsigned p = 0; p < LINK_MAP_PAGES; p++)
            for (unsigned r = 0; r < LINK_MAP_ROWS; r++)
                for (unsigned s = 0; s < LINK_MAP_SLOTS; s++) used |= cfg.map[p][r][s].device == MAP_DEVICE_FIRST + i;
        if (!used) continue;
        assert(cfg.map_devices[i].keyboard == loaded.map_devices[i].keyboard);
        assert(!strcmp(cfg.map_devices[i].id, loaded.map_devices[i].id));
    }
    assert(loaded.analog_airbrakes[0] && !loaded.analog_airbrakes[1]);
    assert(loaded.trigger_feedback[0] == 1 && loaded.trigger_feedback[1] == 2);
    assert(loaded.touch_overlay == TOUCH_OVERLAY_OFF && loaded.touch_digital);
    assert(loaded.osd_mode == OSD_CURRENT);
    assert(loaded.language == 2 && loaded.gpu_adapter == -1);
    assert(link_original_music_track(&loaded.original) == 65538);
    profile = fopen(config_default_path(), "r");
    assert(profile);
    char line[256];
    while (fgets(line, sizeof line, profile)) {
        assert(strncmp(line, "color =", sizeof "color =" - 1));
        assert(strncmp(line, "analog-airbrakes", sizeof "analog-airbrakes" - 1));
        assert(strncmp(line, "classic-background", sizeof "classic-background" - 1));
        assert(strncmp(line, "adaptive-airbrakes", sizeof "adaptive-airbrakes" - 1));
        assert(strncmp(line, "gpu-adapter", sizeof "gpu-adapter" - 1));
        assert(!strstr(line, "-key-") && !strstr(line, "-pad-") && !strstr(line, "controller"));
        assert(!strstr(line, "(null)"));
    }
    assert(fclose(profile) == 0);
    /* A later save without a custom slot must not resurrect it on reload. */
    cfg.has_custom[TIMING_C] = false;
    assert(config_save(&cfg));
    config_defaults(&loaded);
    assert(config_load(&loaded, config_default_path()));
    assert(!loaded.has_custom[TIMING_C] && loaded.has_custom[TIMING_R]);

    /* A GPU choice or menu edit should not save the launcher's temporary
     * renderer, timing, input mapping or remembered custom profile. */
    Config run = loaded;
    assert(config_set(&run, "presentation", "remastered"));
    assert(config_set(&run, "r-fps", "144"));
    assert(config_set(&run, "port-2-map-drop-1", "key X"));
    config_session(&loaded, &run, false);
    run.gpu_adapter = 3;
    run.custom[TIMING_R] = run.video[TIMING_R];
    assert(config_save(&run));
    config_defaults(&loaded);
    assert(config_load_required(&loaded, config_default_path()));
    assert(loaded.gpu_adapter == 3 && loaded.view.cells[0].classic);
    assert(loaded.video[TIMING_R].fps == R_FPS_120 && loaded.custom[TIMING_R].resolution == 12);
    assert(loaded.map[1][RACE_DROP][0].device == MAP_DEVICE_FIRST + 8);
    config_session(&loaded, &run, true);
    run.gpu_adapter = 4;
    assert(config_save(&run));
    config_defaults(&loaded);
    assert(config_load_required(&loaded, config_default_path()) && loaded.gpu_adapter == 3);

    /* A menu preset saves every field, even ones equal to a CLI override. */
    loaded.video[TIMING_C] = video_preset(VIDEO_CLASSIC);
    loaded.video[TIMING_C].fps = R_FPS_144;
    loaded.music = true;
    run = loaded;
    run.video[TIMING_C].fps = R_FPS_DISPLAY;
    run.music = false;
    config_session(&loaded, &run, false);
    assert(config_select_preset(&run, VIDEO_IMPROVED) == TIMING_C);
    assert(config_save(&run));
    config_defaults(&loaded);
    assert(config_load_required(&loaded, config_default_path()));
    assert(video_match(&loaded.video[TIMING_C], TIMING_C) == VIDEO_IMPROVED && loaded.music);
    /* A distance-only edit creates a Classic custom profile independent of R. */
    assert(config_set(&run, "c-draw-distance", "full"));
    config_remember_custom(&run, TIMING_C);
    assert(config_save(&run));
    config_defaults(&loaded);
    assert(config_load_required(&loaded, config_default_path()));
    assert(video_match(&loaded.video[TIMING_C], TIMING_C) == VIDEO_CUSTOM);
    assert(loaded.custom[TIMING_C].draw_distance == video_preset(VIDEO_REMASTERED).draw_distance);
    assert(loaded.custom[TIMING_R].draw_distance == video_preset(VIDEO_MODERN).draw_distance);
    /* After a change, changing back to the launch value is a user edit. */
    run.music = true;
    assert(config_save(&run));
    run.music = false;
    assert(config_save(&run));
    config_defaults(&loaded);
    assert(config_load_required(&loaded, config_default_path()) && !loaded.music);

    /* A renderer switch can be deferred until the destination frame is ready. */
    run = loaded;
    run.video[TIMING_R].steps = 8;
    config_session(&loaded, &run, false);
    assert(config_select_preset(&run, VIDEO_RIDICULOUS) == TIMING_R);
    assert(config_save(&run));
    config_defaults(&loaded);
    assert(config_load_required(&loaded, config_default_path()) && loaded.view.cells[0].r);
    assert(video_match(&loaded.video[TIMING_R], TIMING_R) == VIDEO_RIDICULOUS);

    /* A save on a machine without a GPU must not replace the preferred renderer. */
    run = loaded;
    config_session(&loaded, &run, false);
    config_fallback_classic(&run);
    assert(run.view.cells[0].classic && !run.view.cells[0].r);
    run.fullscreen = !loaded.fullscreen;
    assert(config_save(&run));
    config_defaults(&loaded);
    assert(config_load_required(&loaded, config_default_path()));
    assert(loaded.fullscreen == run.fullscreen && loaded.view.cells[0].r);

    /* A single menu edit must not bring a temporary CLI scale into Custom. */
    run = loaded;
    run.video[TIMING_R].resolution = 3;
    config_session(&loaded, &run, false);
    run.video[TIMING_R].steps = 5;
    config_remember_custom(&run, TIMING_R);
    assert(config_save(&run));
    assert(config_select_preset(&run, VIDEO_MODERN) == TIMING_R);
    assert(config_save(&run));
    assert(config_select_preset(&run, VIDEO_CUSTOM) == TIMING_R);
    assert(config_save(&run));
    config_defaults(&loaded);
    assert(config_load_required(&loaded, config_default_path()));
    assert(loaded.video[TIMING_R].steps == 5 && loaded.video[TIMING_R].resolution == R_SCALE_MAX);

    /* A separate data directory owns its settings too. Selecting it again
     * with a trailing slash must reopen the same profile, not the default. */
    char other[256];
    snprintf(other, sizeof other, "%s/lab", directory);
    assert(config_data_directory(other));
    config_defaults(&run);
    config_session(&run, &run, false);
    run.gpu_adapter = 7;
    assert(config_save(&run));
    snprintf(other, sizeof other, "%s/lab/", directory);
    assert(config_data_directory(other));
    config_defaults(&loaded);
    assert(config_load_required(&loaded, config_load_path()) && loaded.gpu_adapter == 7);
    assert(unlink(config_default_path()) == 0 && rmdir(other) == 0);
    assert(config_data_directory(NULL));
    config_defaults(&loaded);
    assert(config_load_required(&loaded, config_load_path()) && loaded.gpu_adapter == 3);
    assert(unlink(config_default_path()) == 0);
}

static void test_replay(const char *directory)
{
    char path[256], error[256];
    snprintf(path, sizeof path, "%s/inputs.dmo", directory);
    const uint8_t text[LINK_TEXT_KEYS] = {0};
    const LinkControllers analog = {.axes = {0x80808080}, .airbrakes = 0x320076};
    static const unsigned layouts[] = {
        16, LINK_INPUT_ACTION_MENU, LINK_INPUT_ACTION_MENU | LINK_INPUT_CONTROL_SETUP,
        LINK_INPUT_ACTION_MENU | LINK_INPUT_CONTROL_SETUP | LINK_INPUT_PLAYER_BRAKES |
            (3u << LINK_BRAKE_OPTIONS_SHIFT) | (4u << (LINK_BRAKE_OPTIONS_SHIFT + LINK_BRAKE_OPTIONS_BITS)),
        LINK_INPUT_ACTION_MENU | LINK_INPUT_CONTROL_SETUP | LINK_INPUT_PLAYER_BRAKES | LINK_INPUT_DEVICE_LABELS |
            (3u << LINK_BRAKE_OPTIONS_SHIFT) | (4u << (LINK_BRAKE_OPTIONS_SHIFT + LINK_BRAKE_OPTIONS_BITS)),
        LINK_INPUT_ACTION_MENU | LINK_INPUT_CONTROL_SETUP | LINK_INPUT_PLAYER_BRAKES |
            LINK_INPUT_DEVICE_LABELS | LINK_INPUT_ADAPTIVE_PORTS |
            (3u << LINK_BRAKE_OPTIONS_SHIFT) | (4u << (LINK_BRAKE_OPTIONS_SHIFT + LINK_BRAKE_OPTIONS_BITS)),
        LINK_INPUT_ACTION_MENU | LINK_INPUT_CONTROL_SETUP | LINK_INPUT_PLAYER_BRAKES |
            LINK_INPUT_DEVICE_LABELS | LINK_INPUT_ADAPTIVE_PORTS | LINK_INPUT_SPLIT_BINDINGS |
            (3u << LINK_BRAKE_OPTIONS_SHIFT) | (4u << (LINK_BRAKE_OPTIONS_SHIFT + LINK_BRAKE_OPTIONS_BITS)),
        LINK_INPUT_ACTION_MENU | LINK_INPUT_CONTROL_SETUP | LINK_INPUT_PLAYER_BRAKES |
            LINK_INPUT_DEVICE_LABELS | LINK_INPUT_ADAPTIVE_PORTS | LINK_INPUT_SPLIT_BINDINGS |
            LINK_INPUT_UNIFIED_BINDINGS | LINK_INPUT_RETAIL_TRIAL |
            (3u << LINK_BRAKE_OPTIONS_SHIFT) | (4u << (LINK_BRAKE_OPTIONS_SHIFT + LINK_BRAKE_OPTIONS_BITS)),
        LINK_INPUT_ACTION_MENU | LINK_INPUT_CONTROL_SETUP | LINK_INPUT_PLAYER_BRAKES |
            LINK_INPUT_DEVICE_LABELS | LINK_INPUT_ADAPTIVE_PORTS | LINK_INPUT_SPLIT_BINDINGS |
            LINK_INPUT_UNIFIED_BINDINGS | LINK_INPUT_RETAIL_TRIAL | LINK_INPUT_PAIRED_AXES |
            (3u << LINK_BRAKE_OPTIONS_SHIFT) | (4u << (LINK_BRAKE_OPTIONS_SHIFT + LINK_BRAKE_OPTIONS_BITS)),
        LINK_INPUT_ACTION_MENU | LINK_INPUT_CONTROL_SETUP | LINK_INPUT_PLAYER_BRAKES |
            LINK_INPUT_DEVICE_LABELS | LINK_INPUT_ADAPTIVE_PORTS | LINK_INPUT_SPLIT_BINDINGS |
            LINK_INPUT_UNIFIED_BINDINGS | LINK_INPUT_RETAIL_TRIAL | LINK_INPUT_PAIRED_AXES | LINK_INPUT_MAPPINGS |
            (3u << LINK_BRAKE_OPTIONS_SHIFT) | (4u << (LINK_BRAKE_OPTIONS_SHIFT + LINK_BRAKE_OPTIONS_BITS)),
        LINK_INPUT_ACTION_MENU | LINK_INPUT_CONTROL_SETUP | LINK_INPUT_PLAYER_BRAKES |
            LINK_INPUT_MAPPINGS | LINK_INPUT_COMPACT_MENU |
            (3u << LINK_BRAKE_OPTIONS_SHIFT) | (4u << (LINK_BRAKE_OPTIONS_SHIFT + LINK_BRAKE_OPTIONS_BITS)),
    };
    for (unsigned i = 0; i < sizeof layouts / sizeof *layouts; i++) {
        const bool per_player = layouts[i] & LINK_INPUT_PLAYER_BRAKES;
        const LinkSettings settings = {
            .flags = LINK_SETTINGS_ENABLED | (per_player ? 0 : LINK_SETTINGS_ANALOG_AIRBRAKES |
                (2u << LINK_SETTINGS_ADAPTIVE_SHIFT)),
            .input_devices = layouts[i],
        };
        const bool legacy = !(layouts[i] & LINK_INPUT_ACTION_MENU);
        const LinkOriginal original = {.present = legacy ? 1u << LINK_ORIGINAL_BUTTON : 0,
                                       .buttons = {{PAD_SQUARE}}};
        Demo *d = demo_create(path);
        assert(d && demo_record_session(d, &settings, &original, NULL, 0));
        demo_record_pads(d, 2);
        LinkInputMenu menu = {.status = LINK_CAPTURE_CONFLICT, .action = RACE_FIRE, .candidate = "LEFT X NEG"};
        if (settings.input_devices & LINK_INPUT_DEVICE_LABELS) {
            strcpy(menu.clear[0], "SQUARE");
            strcpy(menu.cancel[0], "CREATE");
            strcpy(menu.clear[1], "BUTTON 2");
            strcpy(menu.cancel[1], "BUTTON 4");
        }
        if (settings.input_devices & LINK_INPUT_ADAPTIVE_PORTS) menu.adaptive_ports = 1u << 1;
        if (settings.input_devices & LINK_INPUT_SPLIT_BINDINGS) {
            menu.kind = LINK_BIND_AXIS;
            strcpy(menu.axis_labels[0][RACE_FIRE], "RIGHT X NEG");
        }
        if (settings.input_devices & LINK_INPUT_PAIRED_AXES) {
            menu.kind = LINK_BIND_STICK;
            menu.action = RACE_DOWN;
            strcpy(menu.candidate, "LEFT Y");
        }
        if (settings.input_devices & LINK_INPUT_MAPPINGS) {
            menu.kind = LINK_BIND_MAP;
            menu.port = LINK_MAP_HOTKEYS;
            menu.action = LINK_HOTKEY_SCREENSHOT;
            strcpy(menu.map_labels[LINK_MAP_PLAYER_2][LINK_MAP_STEER][2], "RIGHT X");
        }
        if (!legacy) demo_record_input_menu(d, &menu);
        assert(demo_record_field(d, PAD_CROSS, analog, 0, &settings, text) == 1);
        DemoMark mark;
        assert(demo_record_mark(d, &mark));
        if (!legacy) demo_record_input_menu(d, NULL);
        demo_record_field(d, PAD_UP, analog, 0, &settings, text);
        assert(demo_record_rewind(d, &mark));
        if (!legacy) demo_record_input_menu(d, &menu);
        assert(demo_record_field(d, PAD_CROSS, analog, 0, &settings, text) == 2);
        if (!legacy) demo_record_input_menu(d, NULL);
        LinkSettings edited = settings;
        if (per_player) edited.input_devices ^= LINK_BRAKE_ANALOG << link_brake_shift(1);
        assert(demo_record_field(d, PAD_L2, analog, 0, &edited, text) == 3);
        demo_close(d);

        d = demo_load(path, error, sizeof error);
        if (!d) fprintf(stderr, "%s\n", error);
        assert(d);
        DemoCursor cursor = {0};
        const LinkOriginal read = demo_original(d);
        assert(read.present == original.present && (!legacy || read.buttons[0][0] == PAD_SQUARE));
        for (unsigned row = 0; row < 2; row++) {
            assert(demo_pad(d, &cursor, PHASE_ELSEWHERE, 0) == PAD_CROSS);
            assert(cursor.settings.input_devices == settings.input_devices);
            assert(link_settings_brakes(&cursor.settings, 0) == (per_player ? 3 : 5));
            assert(link_settings_brakes(&cursor.settings, 1) == (per_player ? 4 : 5));
            assert(cursor.controllers.axes[0] == analog.axes[0] && cursor.controllers.airbrakes == analog.airbrakes);
            if (legacy) assert(!cursor.input_menu);
            else assert(cursor.input_menu && !memcmp(cursor.input_menu, &menu, sizeof menu));
        }
        assert(demo_pad(d, &cursor, PHASE_ELSEWHERE, 0) == PAD_L2 && !cursor.input_menu);
        assert(link_settings_brakes(&cursor.settings, 1) == 5);
        demo_close(d);
    }
    const LinkInputMenu unsafe[] = {
        {.devices = {"\xc3\xa9"}},
        {.kind = LINK_BIND_MAP, .port = LINK_MAP_PAGES},
        {.kind = LINK_BIND_STICK},
        {.map_labels = {[LINK_MAP_MENU] = {[LINK_MENU_UP] = {"\xc3\xa9"}}}},
    };
    for (unsigned i = 0; i < sizeof unsafe / sizeof *unsafe; i++) {
        const LinkSettings settings = {
            .flags = LINK_SETTINGS_ENABLED,
            .input_devices = LINK_INPUT_ACTION_MENU | (i ? LINK_INPUT_SPLIT_BINDINGS | LINK_INPUT_MAPPINGS : 0),
        };
        Demo *bad = demo_create(path);
        assert(bad && demo_record_session(bad, &settings, &(LinkOriginal){0}, NULL, 0));
        demo_record_input_menu(bad, &unsafe[i]);
        demo_record_field(bad, PAD_CROSS, analog, 0, &settings, text);
        demo_close(bad);
        assert(!demo_load(path, error, sizeof error));
    }
    assert(unlink(path) == 0);
}

int main(void)
{
    char directory[] = "/tmp/ship-controller-XXXXXX";
    assert(mkdtemp(directory));
    assert(SDL_Init(SDL_INIT_GAMEPAD));
    test_gamepads();
    test_capture();
    test_keyboards();
    test_e_mode_chord();
    test_gamepad_capture();
    test_gamepad_labels();
    test_trigger_feedback();
    test_video_presets();
    test_config(directory);
    test_replay(directory);
    char path[256];
    snprintf(path, sizeof path, "%s/ship3out", directory);
    assert(rmdir(path) == 0 && rmdir(directory) == 0);
    SDL_Quit();
    puts("controller routing, profile round-trip, and exact replay passed");
}
