#include "../src/touch_pad.h"
#include "../src/menu_touch.h"
#include "wipe/pad.h"

#include <assert.h>
#include <stdio.h>

static void finger(TouchPad *pad, SDL_EventType type, SDL_FingerID id, float x, float y, Uint64 ms)
{
    touch_pad_event(pad, &(SDL_TouchFingerEvent){.type = type, .touchID = 1, .fingerID = id,
        .x = x / pad->width, .y = y / pad->height, .timestamp = SDL_MS_TO_NS(ms)});
}

static void tap(TouchPad *pad, float x, float y, Uint64 ms)
{
    finger(pad, SDL_EVENT_FINGER_DOWN, 1, x, y, ms);
    finger(pad, SDL_EVENT_FINGER_UP, 1, x, y, ms + 40);
}

static void steering(void)
{
    TouchPad pad = {0};
    const SDL_Rect safe = {0, 0, 960, 540};
    touch_pad_configure(&pad, 960, 540, safe, 1, false, false, TOUCH_OVERLAY_AUTO);
    TouchSample sample = touch_pad_sample(&pad);
    assert(!sample.buttons && sample.axes == 0x80808080 && !sample.steering);
    finger(&pad, SDL_EVENT_FINGER_DOWN, 1, 87, 435, 100);
    finger(&pad, SDL_EVENT_FINGER_DOWN, 2, 938, 460, 105);
    finger(&pad, SDL_EVENT_FINGER_DOWN, 3, 20, 318, 106);
    sample = touch_pad_sample(&pad);
    assert(sample.buttons == (PAD_CROSS | PAD_L2) && sample.axes == 0x80808080 && sample.steering);
    finger(&pad, SDL_EVENT_FINGER_MOTION, 1, 123, 435, 110);
    sample = touch_pad_sample(&pad);
    const unsigned proportional = sample.axes >> 16 & 255;
    assert(proportional > 128 && proportional < 255 && sample.buttons == (PAD_CROSS | PAD_L2));
    finger(&pad, SDL_EVENT_FINGER_MOTION, 1, 290, 435, 115);
    assert(touch_pad_sample(&pad).axes == 0x80ff8080);
    finger(&pad, SDL_EVENT_FINGER_UP, 1, 290, 435, 120);
    finger(&pad, SDL_EVENT_FINGER_CANCELED, 3, 20, 318, 130);
    sample = touch_pad_sample(&pad);
    assert(sample.axes == 0x80808080 && !sample.steering && sample.buttons == PAD_CROSS);
    touch_pad_cancel(&pad);
    assert(!touch_pad_sample(&pad).buttons);
    tap(&pad, 797, 414, 145);
    assert(touch_pad_sample(&pad).buttons == PAD_CIRCLE && !touch_pad_sample(&pad).buttons);
    finger(&pad, SDL_EVENT_FINGER_DOWN, 3, 20, 318, 190);
    finger(&pad, SDL_EVENT_FINGER_CANCELED, 3, 20, 318, 191);
    assert(!touch_pad_sample(&pad).buttons);

    touch_pad_configure(&pad, 960, 540, safe, 1, false, true, TOUCH_OVERLAY_AUTO);
    finger(&pad, SDL_EVENT_FINGER_DOWN, 1, 122, 394, 200);
    sample = touch_pad_sample(&pad);
    assert(sample.buttons == (PAD_UP | PAD_RIGHT) && !sample.axes);
    finger(&pad, SDL_EVENT_FINGER_MOTION, 1, 51, 435, 205);
    assert(touch_pad_sample(&pad).buttons == PAD_LEFT);
    touch_pad_configure(&pad, 960, 540, safe, 1, true, false, TOUCH_OVERLAY_AUTO);
    assert(!touch_pad_sample(&pad).buttons); /* no race input spills into a pause menu */
    tap(&pad, 122, 394, 220);
    assert(touch_pad_sample(&pad).buttons == PAD_UP); /* one menu direction */
    tap(&pad, 802, 384, 280);
    assert(touch_pad_sample(&pad).buttons == PAD_TRIANGLE);
    tap(&pad, 915, 375, 335);
    assert(touch_pad_sample(&pad).buttons == PAD_SQUARE);

    /* Rotating mid-press releases the old control. Confirm follows the new bottom right. */
    finger(&pad, SDL_EVENT_FINGER_DOWN, 1, 880, 458, 400);
    assert(touch_pad_sample(&pad).buttons == PAD_CROSS);
    touch_pad_configure(&pad, 540, 960, (SDL_Rect){0, 0, 540, 960}, 1, true, false, TOUCH_OVERLAY_AUTO);
    assert(!touch_pad_sample(&pad).buttons);
    tap(&pad, 485, 903, 500);
    assert(touch_pad_sample(&pad).buttons == PAD_CROSS);
    touch_pad_configure(&pad, 960, 540, safe, 1, true, false, TOUCH_OVERLAY_AUTO);
    tap(&pad, 880, 458, 600);
    assert(touch_pad_sample(&pad).buttons == PAD_CROSS);
}

static void visibility(void)
{
    TouchPad pad = {0};
    const SDL_Rect safe = {0, 0, 960, 540};
    touch_pad_configure(&pad, 960, 540, safe, 1, true, false, TOUCH_OVERLAY_AUTO);
    finger(&pad, SDL_EVENT_FINGER_DOWN, 2, 880, 458, 40);
    assert(touch_pad_sample(&pad).buttons == PAD_CROSS);
    const SDL_Event key = {.key = {.type = SDL_EVENT_KEY_DOWN, .scancode = SDL_SCANCODE_F12}};
    const SDL_Event button = {.gbutton = {.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN, .button = SDL_GAMEPAD_BUTTON_SOUTH}};
    touch_pad_physical_event(&pad, &key);
    tap(&pad, 880, 458, 80);
    assert(!pad.visible && !touch_pad_sample(&pad).buttons);
    tap(&pad, 480, 270, 1000);
    tap(&pad, 480, 270, 1140);
    assert(!pad.visible);
    tap(&pad, 480, 270, 1900); /* late third tap starts a new sequence */
    assert(!pad.visible);
    finger(&pad, SDL_EVENT_FINGER_DOWN, 1, 480, 270, 1990);
    finger(&pad, SDL_EVENT_FINGER_MOTION, 1, 550, 270, 2010);
    finger(&pad, SDL_EVENT_FINGER_UP, 1, 550, 270, 2020);
    tap(&pad, 480, 270, 2070);
    finger(&pad, SDL_EVENT_FINGER_DOWN, 1, 480, 270, 2160);
    finger(&pad, SDL_EVENT_FINGER_DOWN, 2, 510, 270, 2170);
    finger(&pad, SDL_EVENT_FINGER_UP, 1, 480, 270, 2190);
    finger(&pad, SDL_EVENT_FINGER_UP, 2, 510, 270, 2200);
    tap(&pad, 480, 270, 2300);
    tap(&pad, 481, 270, 2400);
    assert(!pad.visible);
    tap(&pad, 484, 272, 2530);
    assert(pad.visible && !touch_pad_sample(&pad).buttons);
    touch_pad_physical_event(&pad, &(SDL_Event){.key = {.type = SDL_EVENT_KEY_DOWN, .repeat = true}});
    assert(pad.visible); /* a held key's repeats don't undo the gesture */
    for (Uint64 ms = 2600; ms < 2900; ms += 100) tap(&pad, 480, 270, ms);
    assert(pad.visible && !touch_pad_sample(&pad).buttons); /* triple tap never hides */
    touch_pad_configure(&pad, 960, 540, safe, 1, false, false, TOUCH_OVERLAY_AUTO);
    assert(pad.visible); /* a layout change must not reapply the Auto policy */
    touch_pad_configure(&pad, 960, 540, safe, 1, true, false, TOUCH_OVERLAY_AUTO);
    for (Uint64 ms = 2900; ms < 3200; ms += 100) tap(&pad, 880, 458, ms);
    assert(pad.visible); /* repeated accelerate/confirm isn't a gesture */
    touch_pad_physical_event(&pad, &(SDL_Event){.type = SDL_EVENT_GAMEPAD_ADDED});
    touch_pad_physical_event(&pad, &(SDL_Event){.gaxis = {.type = SDL_EVENT_GAMEPAD_AXIS_MOTION, .value = -1000}});
    assert(pad.visible); /* idle controllers and stick drift don't hide the overlay */
    touch_pad_physical_event(&pad, &button);
    assert(!pad.visible && !touch_pad_sample(&pad).buttons);
    touch_pad_configure(&pad, 960, 540, safe, 1, true, false, TOUCH_OVERLAY_OFF);
    assert(!pad.visible);
    for (Uint64 ms = 3300; ms < 3600; ms += 100) tap(&pad, 880, 458, ms);
    assert(pad.visible && !touch_pad_sample(&pad).buttons); /* the third tap does not click Confirm */
    touch_pad_physical_event(&pad, &(SDL_Event){.gaxis = {.type = SDL_EVENT_GAMEPAD_AXIS_MOTION, .value = -16000}});
    assert(!pad.visible); /* deliberate analog steering also hides */
    touch_pad_configure(&pad, 960, 540, safe, 1, true, false, TOUCH_OVERLAY_AUTO);
    assert(!pad.visible); /* Auto respects the last input */
    touch_pad_configure(&pad, 960, 540, safe, 1, true, false, TOUCH_OVERLAY_ON);
    assert(pad.visible); /* the menu can explicitly show touch controls */
    touch_pad_physical_event(&pad, &key);
    touch_pad_configure(&pad, 960, 540, safe, 1, true, false, TOUCH_OVERLAY_ON);
    assert(!pad.visible); /* On does not defeat a new physical press */
    for (Uint64 ms = 3600; ms < 3900; ms += 100) tap(&pad, 480, 270, ms);
    assert(pad.visible);
    touch_pad_physical_event(&pad, &(SDL_Event){.type = SDL_EVENT_GAMEPAD_BUTTON_UP});
    touch_pad_physical_event(&pad, &(SDL_Event){.type = SDL_EVENT_KEY_UP});
    touch_pad_physical_event(&pad, &(SDL_Event){.type = SDL_EVENT_GAMEPAD_REMOVED});
    assert(pad.visible); /* releasing or unplugging doesn't undo the gesture */
    touch_pad_configure(&pad, 960, 540, safe, 1, true, false, TOUCH_OVERLAY_OFF);
    assert(!pad.visible);
}

static void compact_controls(void)
{
    for (int scale = 1; scale <= 2; ++scale) {
        const int w = 320 * scale, h = 180 * scale;
        const SDL_Rect safe = {3 * scale, 0, w - 3 * scale, h};
        for (int menu = 0; menu <= 1; ++menu) {
            TouchPad pad = {0};
            touch_pad_configure(&pad, w, h, safe, (float)scale, menu, false, TOUCH_OVERLAY_ON);
            for (unsigned i = 1; i < pad.count; ++i) {
                const TouchControl *control = &pad.controls[i];
                /* A finger landing off-center still hits the intended button. */
                tap(&pad, control->center.x, control->center.y + 17 * scale, 100 + i * 60);
                assert(touch_pad_sample(&pad).buttons == control->button);
                pad.throttle_on = false; /* The throttle toggles; switch it back off. */
                assert(control->radius >= 24 * scale);
                assert(control->center.x - control->radius >= safe.x && control->center.x + control->radius <= w);
            }
        }
    }
}

static void physical_left_gap(void)
{
    TouchPad pad = {.left_gap_px = 100}; /* 5 mm at 508 dpi. */
    touch_pad_configure(&pad, 2400, 1080, (SDL_Rect){40, 0, 2320, 1080}, 2, false, false, TOUCH_OVERLAY_ON);
    assert(pad.controls[0].center.x - pad.controls[0].radius == 100);
    touch_pad_configure(&pad, 2400, 1080, (SDL_Rect){120, 0, 2240, 1080}, 2, false, false, TOUCH_OVERLAY_ON);
    assert(pad.controls[0].center.x - pad.controls[0].radius == 120);
    touch_pad_configure(&pad, 700, 400, (SDL_Rect){0, 0, 700, 400}, 2, true, false, TOUCH_OVERLAY_ON);
    assert(pad.controls[0].center.x - pad.controls[0].radius == 100);
    tap(&pad, 101, pad.controls[0].center.y, 200);
    assert(touch_pad_sample(&pad).buttons == PAD_LEFT);
}

static void render(const char *preview)
{
    TouchPad pad = {0};
    SDL_Surface *surface = SDL_CreateSurface(1200, 540, SDL_PIXELFORMAT_RGBA32);
    assert(surface);
    SDL_Renderer *renderer = SDL_CreateSoftwareRenderer(surface);
    assert(renderer);
    const SDL_Rect safe = {68, 18, 1064, 510};
    touch_pad_configure(&pad, surface->w, surface->h, safe, 1, false, false, TOUCH_OVERLAY_AUTO);
    assert(SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255) && SDL_RenderClear(renderer));
    touch_pad_draw(&pad, renderer);
    assert(SDL_RenderPresent(renderer));
    /* Partway through the throttle outline: gold over black at 30% opacity. */
    Uint8 r, g, b, a;
    bool outline = false;
    for (int x = 1109; x <= 1115; ++x) {
        assert(SDL_ReadSurfacePixel(surface, x, 452, &r, &g, &b, &a));
        outline |= r >= 74 && r <= 78 && g > b && b > 30 && a == 255;
    }
    assert(outline);
    assert(SDL_ReadSurfacePixel(surface, 600, 270, &r, &g, &b, &a));
    assert(!r && !g && !b); /* no pad drawn across the racing line */
    tap(&pad, 1057, 452, 100);
    assert(touch_pad_sample(&pad).buttons == PAD_CROSS);
    if (preview) assert(SDL_SavePNG(surface, preview));
    /* Only the D-pad has a flat upper edge across the end of its up arm. */
    bool cross_edge = false;
    for (int y = 375; y <= 380; ++y)
        assert(SDL_ReadSurfacePixel(surface, 150, y, &r, &g, &b, &a) && !r && !g && !b);
    touch_pad_configure(&pad, surface->w, surface->h, safe, 1, false, true, TOUCH_OVERLAY_AUTO);
    assert(SDL_RenderClear(renderer));
    touch_pad_draw(&pad, renderer);
    assert(SDL_RenderPresent(renderer));
    for (int y = 375; y <= 380; ++y) {
        assert(SDL_ReadSurfacePixel(surface, 150, y, &r, &g, &b, &a));
        cross_edge |= b > 60;
    }
    assert(cross_edge);
    touch_pad_physical_event(&pad, &(SDL_Event){.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN});
    assert(SDL_RenderClear(renderer));
    touch_pad_draw(&pad, renderer);
    assert(SDL_RenderPresent(renderer));
    for (int x = 1109; x <= 1115; ++x)
        assert(SDL_ReadSurfacePixel(surface, x, 452, &r, &g, &b, &a) && !r && !g && !b);
    SDL_DestroyRenderer(renderer);
    SDL_DestroySurface(surface);
}

static void menu_targets(void)
{
    MenuTouch touch = {0};
    const LinkFrame frame = {.width = 512, .height = 256, .menu_view = 4};
    const LinkMenu menu = {.targets = {{0, 8, 30, 20}, [3] = {32, 40, 100, 20}}};
    menu_touch_picture(&touch.picture, (SDL_FRect){144, 36, 768, 576},
        (SDL_FRect){112, 32, 768, 576}, &frame, &menu);
    SDL_TouchFingerEvent event = {.type = SDL_EVENT_FINGER_DOWN, .touchID = 1, .fingerID = 1,
                                 .x = 130.0f / 960, .y = 75.0f / 640};
    assert(!menu_touch_event(&touch, &event, 960, 640, false)); /* clipped */
    event.x = 190.0f / 960;
    event.y = 147.0f / 640;
    assert(!menu_touch_event(&touch, &event, 960, 640, true)); /* virtual pad wins */
    assert(menu_touch_event(&touch, &event, 960, 640, false) && !touch.pending);
    event.type = SDL_EVENT_FINGER_UP;
    event.fingerID = 2;
    assert(!menu_touch_event(&touch, &event, 960, 640, false) && !touch.pending);
    event.fingerID = 1;
    assert(menu_touch_event(&touch, &event, 960, 640, false) && touch.pending == 0x404);
    touch.pending = 0;
    assert(!menu_touch_event(&touch, &event, 960, 640, false) && !touch.pending);

    event.type = SDL_EVENT_FINGER_DOWN;
    assert(menu_touch_event(&touch, &event, 960, 640, false));
    event.type = SDL_EVENT_FINGER_MOTION;
    event.x = 240.0f / 960;
    assert(menu_touch_event(&touch, &event, 960, 640, false));
    event.type = SDL_EVENT_FINGER_UP;
    event.x = 190.0f / 960;
    assert(menu_touch_event(&touch, &event, 960, 640, false) && !touch.pending);

    event.type = SDL_EVENT_FINGER_DOWN;
    assert(menu_touch_event(&touch, &event, 960, 640, false));
    event.type = SDL_EVENT_FINGER_CANCELED;
    assert(menu_touch_event(&touch, &event, 960, 640, false) && !touch.pending);
    event.type = SDL_EVENT_FINGER_DOWN;
    assert(menu_touch_event(&touch, &event, 960, 640, false));
    touch.picture.view++;
    event.type = SDL_EVENT_FINGER_UP;
    assert(menu_touch_event(&touch, &event, 960, 640, false) && !touch.pending);
}

int main(int argc, char **argv)
{
    steering();
    visibility();
    compact_controls();
    physical_left_gap();
    menu_targets();
    render(argc > 1 ? argv[1] : NULL);
    puts("touch steering, multi-touch, physical input, triple-tap, menu targets and safe-area rendering passed");
}
