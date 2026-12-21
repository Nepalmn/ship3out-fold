#include "touch_pad.h"
#include "wipe/pad.h"
#include <float.h>

/* Fold cover screen (ShipActivity.rearButtons): bit 0 = L2, bit 1 = R2. */
static SDL_AtomicInt rear_buttons;
#ifdef __ANDROID__
#include <jni.h>
JNIEXPORT void JNICALL Java_org_ship3out_game_ShipActivity_rearButtons(JNIEnv *env, jclass activity, jint buttons)
{
    (void)env;
    (void)activity;
    SDL_SetAtomicInt(&rear_buttons, buttons);
}
#endif

static uint16_t rear_pad(void)
{
    const int bits = SDL_GetAtomicInt(&rear_buttons);
    return (bits & 1 ? PAD_L2 : 0) | (bits & 2 ? PAD_R2 : 0);
}

enum { DIRECTIONS = PAD_UP | PAD_DOWN | PAD_LEFT | PAD_RIGHT };
/* Positions in a 540-unit landscape height, inset from the safe edges. */
enum { STEER, CONFIRM, BACK, PLAY, START, BRAKE_L, BRAKE_R, BOOST, FIRE, THROTTLE, VIEW, REAR, DROP, DELETE };

void touch_pad_cancel(TouchPad *pad)
{
    SDL_zeroa(pad->fingers);
    pad->pressed = 0;
    pad->taps = 0;
    pad->throttle_on = false;
}

static void set_visible(TouchPad *pad, bool visible)
{
    touch_pad_cancel(pad);
    pad->visible = visible;
}

void touch_pad_physical_event(TouchPad *pad, const SDL_Event *event)
{
    switch (event->type) {
        case SDL_EVENT_KEY_DOWN:
            if (event->key.repeat) return;
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            break;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            /* Ignore stick drift and releases back to center. */
            if (SDL_abs(event->gaxis.value) <= 8000) return;
            break;
        default:
            return;
    }
    pad->used_physical = true;
    if (pad->visible) set_visible(pad, false);
}

void touch_pad_configure(TouchPad *pad, int width, int height, SDL_Rect safe, float display_scale,
                         bool menu, bool digital, TouchOverlay policy)
{
    if (!pad->configured || pad->policy != policy) {
        pad->configured = true;
        pad->policy = policy;
        set_visible(pad, policy == TOUCH_OVERLAY_ON || (policy == TOUCH_OVERLAY_AUTO && !pad->used_physical));
    }
    digital |= menu;
    if (width == pad->width && height == pad->height && SDL_RectsEqual(&safe, &pad->safe) &&
        display_scale == pad->display_scale && menu == pad->menu && digital == pad->digital) return;
    touch_pad_cancel(pad);
    pad->width = width;
    pad->height = height;
    pad->safe = safe;
    pad->display_scale = display_scale;
    pad->menu = menu;
    pad->digital = digital;
    pad->count = 0;
    pad->brake_zones = !menu && height > 0 && (float)width / height < 1.5f && (float)width / height > 0.67f;
    pad->zones[0] = (TouchControl){{0, 0}, 0, PAD_L2, BRAKE_L};
    pad->zones[1] = (TouchControl){{0, 0}, 0, PAD_R2, BRAKE_R};
    const float layout = SDL_min(safe.h / 540.0f, safe.w / 780.0f);
    const float radius = 24 * display_scale;
    const float s = pad->scale = SDL_max(layout, radius / 27);
    if (layout <= 0) return;
    /* Fold open (near-square): pull the controls toward the centre and up, away from the grip. */
    const bool square = height > 0 && (float)width / height < 1.5f && (float)width / height > 0.67f;
    const float inset = square ? safe.w * 0.10f : 0, lift = square ? safe.h * 0.08f : 0;
    const float left = (float)safe.x, right = (float)(safe.x + safe.w), top = (float)safe.y,
        bottom = (float)(safe.y + safe.h) - lift, center = left + safe.w * 0.5f;
    const float left_controls = left - 16*s + inset, right_controls = right + 16*s - inset;
    pad->controls[pad->count++] = (TouchControl){{left_controls + 103*s, bottom - 105*s}, 65*s, 0, STEER};
    if (menu) {
        pad->controls[pad->count++] = (TouchControl){{right_controls - 80*s, bottom - 82*s}, 43*s, PAD_CROSS, CONFIRM};
        pad->controls[pad->count++] = (TouchControl){{right_controls - 158*s, bottom - 156*s}, 32*s, PAD_TRIANGLE, BACK};
        pad->controls[pad->count++] = (TouchControl){{right_controls - 45*s, bottom - 165*s}, 22*s, PAD_SQUARE, DELETE};
        pad->controls[pad->count++] = (TouchControl){{right_controls - 45*s, top + 45*s}, 23*s, PAD_START, PLAY};
    } else {
        pad->controls[pad->count++] = (TouchControl){{right_controls - 78*s, bottom - 80*s}, 43*s, PAD_CROSS, THROTTLE};
        pad->controls[pad->count++] = (TouchControl){{right_controls - 163*s, bottom - 126*s}, 32*s, PAD_CIRCLE, FIRE};
        pad->controls[pad->count++] = (TouchControl){{right_controls - 105*s, bottom - 183*s}, 28*s, PAD_R1, BOOST};
        pad->controls[pad->count++] = (TouchControl){{right_controls - 48*s, bottom - 235*s}, 26*s, PAD_R2, BRAKE_R};
        pad->controls[pad->count++] = (TouchControl){{left_controls + 59*s, bottom - 222*s}, 26*s, PAD_L2, BRAKE_L};
        pad->controls[pad->count++] = (TouchControl){{center - 82*s, top + 40*s}, 21*s, PAD_TRIANGLE, VIEW};
        pad->controls[pad->count++] = (TouchControl){{center - 28*s, top + 40*s}, 21*s, PAD_L1, REAR};
        pad->controls[pad->count++] = (TouchControl){{center + 28*s, top + 40*s}, 21*s, PAD_SQUARE, DROP};
        pad->controls[pad->count++] = (TouchControl){{center + 82*s, top + 40*s}, 21*s, PAD_START, START};
    }
    if (safe.h < 270 * display_scale) {
        /* Stagger controls on short landscape canvases so the shoulder
         * controls don't collapse into the top row. */
        const float d = display_scale;
        const SDL_FPoint race[] = {
            {left + 61*d, bottom - 45*d}, {right - 36*d, bottom - 36*d},
            {right - 126*d, bottom - 61*d}, {right - 81*d, top + 77*d},
            {right - 28*d, top + 72*d}, {left + 27*d, top + 72*d},
            {center - 75*d, top + 26*d}, {center - 25*d, top + 26*d},
            {center + 25*d, top + 26*d}, {center + 75*d, top + 26*d},
        };
        const SDL_FPoint menus[] = {
            {left + 47*d, bottom - 45*d}, {right - 39*d, bottom - 41*d}, {left + 29*d, top + 27*d},
            {right - 88*d, top + 27*d}, {right - 33*d, top + 27*d},
        };
        for (unsigned i = 0; i < pad->count; ++i)
            pad->controls[i].center = menu ? menus[i] : race[i];
        pad->controls[0].radius = 43*d;
        pad->controls[1].radius = 32*d;
    }
    for (unsigned i = 0; i < pad->count; ++i) {
        TouchControl *c = &pad->controls[i];
        c->radius = SDL_max(c->radius, radius);
        if (pad->left_gap_px > 0 && (c->icon == STEER || c->icon == BRAKE_L ||
            (c->icon == BACK && c->center.x < center)))
            c->center.x = pad->left_gap_px + c->radius + inset;
        c->center.x = SDL_clamp(c->center.x, left + c->radius, right - c->radius);
        c->center.y = SDL_clamp(c->center.y, top + c->radius, bottom - c->radius);
    }
}

static bool near(SDL_FPoint a, SDL_FPoint b, float radius)
{
    const float x = a.x - b.x, y = a.y - b.y;
    return x*x + y*y <= radius*radius;
}

static uint16_t direction(const TouchPad *pad, const TouchFinger *finger)
{
    const TouchControl *control = finger->control;
    const float x = finger->at.x - control->center.x, y = finger->at.y - control->center.y;
    const float limit = control->radius * 0.34f;
    const uint16_t horizontal = x < -limit ? PAD_LEFT : x > limit ? PAD_RIGHT : 0;
    const uint16_t vertical = y < -limit ? PAD_UP : y > limit ? PAD_DOWN : 0;
    if (!pad->menu) return horizontal | vertical;
    return SDL_fabsf(x) > SDL_fabsf(y) ? horizontal : vertical;
}

static const TouchControl *control_at(const TouchPad *pad, SDL_FPoint point)
{
    const TouchControl *control = NULL;
    float nearest = FLT_MAX;
    for (unsigned i = 0; i < pad->count; ++i) {
        const TouchControl *candidate = &pad->controls[i];
        const float x = point.x - candidate->center.x, y = point.y - candidate->center.y;
        const float distance = x*x + y*y;
        if (distance <= candidate->radius * candidate->radius && distance < nearest) {
            nearest = distance;
            control = candidate;
        }
    }
    return control;
}

bool touch_pad_over_control(const TouchPad *pad, const SDL_TouchFingerEvent *event)
{
    return pad->visible && event->touchID != SDL_MOUSE_TOUCHID &&
           control_at(pad, (SDL_FPoint){event->x * pad->width, event->y * pad->height}) != NULL;
}

void touch_pad_event(TouchPad *pad, const SDL_TouchFingerEvent *event)
{
    if (!pad->count || event->touchID == SDL_MOUSE_TOUCHID) return;
    const SDL_FPoint point = {event->x * pad->width, event->y * pad->height};
    TouchFinger *finger = NULL, *free_slot = NULL;
    bool alone = true, steering = false;
    for (unsigned i = 0; i < TOUCH_FINGERS; ++i) {
        TouchFinger *f = &pad->fingers[i];
        if (!f->active) {
            if (!free_slot) free_slot = f;
        } else {
            if (f->device == event->touchID && f->id == event->fingerID) finger = f;
            alone = false;
            steering |= f->control == &pad->controls[0];
        }
    }
    if (event->type == SDL_EVENT_FINGER_DOWN) {
        if (finger) return;
        const TouchControl *control = pad->visible ? control_at(pad, point) : NULL;
        if (pad->visible && !control && pad->brake_zones && !(SDL_GetAtomicInt(&rear_buttons) & 4))
            control = &pad->zones[point.x < pad->safe.x + pad->safe.w * 0.5f ? 0 : 1];
        if (pad->visible && !control) return;
        const bool tap = !pad->visible && alone;
        if (!tap) {
            pad->taps = 0;
            for (unsigned i = 0; i < TOUCH_FINGERS; ++i) pad->fingers[i].tap = false;
        }
        if (!free_slot) return;
        if (steering && control == &pad->controls[0]) control = NULL;
        if (control && control->icon == THROTTLE) {
            pad->throttle_on = !pad->throttle_on;
            control = NULL;
        }
        *free_slot = (TouchFinger){.device = event->touchID, .id = event->fingerID, .down = point, .at = point,
            .since = event->timestamp, .control = control, .active = true, .tap = tap};
        if (control && control->button) pad->pressed |= control->button;
        else if (control && pad->digital) pad->pressed = (pad->pressed & ~DIRECTIONS) | direction(pad, free_slot);
    } else if (finger) {
        if (event->type == SDL_EVENT_FINGER_MOTION) {
            if (finger->control == &pad->controls[0] && pad->digital) {
                finger->at = point;
                const uint16_t next = direction(pad, finger);
                /* A drag has one current direction, not a queue of crossed directions. */
                pad->pressed = (pad->pressed & ~DIRECTIONS) | next;
            } else finger->at = point;
            if (finger->tap && !near(point, finger->down, 21 * pad->scale)) {
                finger->tap = false;
                pad->taps = 0;
            }
        } else if (event->type == SDL_EVENT_FINGER_UP || event->type == SDL_EVENT_FINGER_CANCELED) {
            const bool tap = finger->tap && event->type == SDL_EVENT_FINGER_UP &&
                event->timestamp - finger->since <= SDL_MS_TO_NS(210) && near(point, finger->down, 21 * pad->scale);
            finger->active = false;
            if (event->type == SDL_EVENT_FINGER_CANCELED) {
                pad->taps = 0;
                if (finger->control) pad->pressed &= ~(finger->control->button ? finger->control->button :
                    pad->digital ? direction(pad, finger) : 0);
            } else if (tap) {
                if (!pad->taps || event->timestamp - pad->tap_since > SDL_MS_TO_NS(660) ||
                    !near(point, pad->tap_at, 42 * pad->scale)) {
                    pad->taps = 0;
                    pad->tap_since = event->timestamp;
                    pad->tap_at = point;
                }
                if (++pad->taps == 3) {
                    pad->used_physical = false;
                    set_visible(pad, true);
                }
            } else pad->taps = 0;
        }
    }
}

static SDL_FPoint stick(const TouchFinger *finger)
{
    const TouchControl *c = finger->control;
    float x = (finger->at.x - c->center.x) / c->radius;
    float y = (finger->at.y - c->center.y) / c->radius;
    const float r = SDL_sqrtf(x*x + y*y);
    const float deadzone = 0.15f;
    if (r <= deadzone) return (SDL_FPoint){0, 0};
    const float gain = (SDL_min(r, 1.0f) - deadzone) / (r * (1.0f - deadzone));
    return (SDL_FPoint){x * gain, y * gain};
}

TouchSample touch_pad_sample(TouchPad *pad)
{
    if (!pad->visible) return (TouchSample){.buttons = pad->menu ? 0 : rear_pad()};
    /* Releasing the stick centers it; it does not change the controller type. */
    TouchSample sample = {.buttons = pad->pressed, .axes = pad->digital ? 0 : 0x80808080u};
    pad->pressed = 0;
    if (pad->throttle_on && !pad->menu) sample.buttons |= PAD_CROSS;
    if (!pad->menu) sample.buttons |= rear_pad();
    for (unsigned i = 0; i < TOUCH_FINGERS; ++i) {
        const TouchFinger *finger = &pad->fingers[i];
        if (!finger->active || !finger->control) continue;
        sample.buttons |= finger->control->button;
        if (finger->control->button) continue;
        if (pad->digital) sample.buttons |= direction(pad, finger);
        else {
            const SDL_FPoint value = stick(finger);
            const unsigned x = 128 + (int)SDL_roundf(value.x * (value.x < 0 ? 128 : 127));
            const unsigned y = 128 + (int)SDL_roundf(value.y * (value.y < 0 ? 128 : 127));
            sample.axes = 0x8080u | x << 16 | y << 24;
            sample.steering = true;
        }
    }
    return sample;
}

/* An outline and a line icon leave the scene visible. No full-screen layer or texture. */
static void ring(SDL_Renderer *renderer, SDL_FPoint center, float radius, float width, SDL_FColor color)
{
    enum { SIDES = 32 };
    SDL_Vertex vertices[SIDES * 2];
    int index[SIDES * 6];
    float x = 1, y = 0;
    const float cos_step = 0.98078528f, sin_step = 0.19509032f;
    for (int i = 0; i < SIDES; ++i) {
        const int a = i * 2, b = (a + 2) % (SIDES * 2);
        vertices[a] = (SDL_Vertex){{center.x + x * radius, center.y + y * radius}, color, {0, 0}};
        vertices[a + 1] = (SDL_Vertex){{center.x + x * (radius - width), center.y + y * (radius - width)}, color, {0, 0}};
        int *face = &index[i * 6];
        face[0] = a; face[1] = b; face[2] = a + 1;
        face[3] = a + 1; face[4] = b; face[5] = b + 1;
        const float next = x * cos_step - y * sin_step;
        y = x * sin_step + y * cos_step;
        x = next;
    }
    SDL_RenderGeometry(renderer, NULL, vertices, SDL_arraysize(vertices), index, SDL_arraysize(index));
}

static void strokes(SDL_Renderer *renderer, SDL_FPoint origin, float scale, float width,
                    SDL_FColor color, const int8_t (*segments)[4], unsigned count)
{
    SDL_Vertex vertices[12 * 4];
    int indices[12 * 6];
    for (unsigned i = 0; i < count; ++i) {
        const int8_t *s = segments[i];
        const float x1 = origin.x + s[0]*scale, y1 = origin.y + s[1]*scale;
        const float x2 = origin.x + s[2]*scale, y2 = origin.y + s[3]*scale;
        const float dx = x2 - x1, dy = y2 - y1, k = width * 0.5f / SDL_sqrtf(dx*dx + dy*dy);
        const float u = -dy*k, v = dx*k;
        const int a = i*4;
        vertices[a] = (SDL_Vertex){{x1+u, y1+v}, color, {0, 0}};
        vertices[a+1] = (SDL_Vertex){{x1-u, y1-v}, color, {0, 0}};
        vertices[a+2] = (SDL_Vertex){{x2+u, y2+v}, color, {0, 0}};
        vertices[a+3] = (SDL_Vertex){{x2-u, y2-v}, color, {0, 0}};
        int *face = &indices[i*6];
        face[0] = a; face[1] = a+1; face[2] = a+2;
        face[3] = a+2; face[4] = a+1; face[5] = a+3;
    }
    SDL_RenderGeometry(renderer, NULL, vertices, 4*count, indices, 6*count);
}

void touch_pad_draw(const TouchPad *pad, SDL_Renderer *renderer)
{
    if (!pad->visible || !pad->count) return;
    static const struct { unsigned count; int8_t segments[10][4]; } icons[] = {
        [CONFIRM] = {2, {{-10,0,-3,7},{-3,7,11,-8}}},
        [PLAY] = {3, {{-5,-9,-5,9},{-5,9,9,0},{9,0,-5,-9}}},
        [BACK] = {3, {{-10,0,10,0},{-10,0,-2,-8},{-10,0,-2,8}}},
        [DELETE] = {4, {{-8,-8,8,-8},{8,-8,8,8},{8,8,-8,8},{-8,8,-8,-8}}},
        [START] = {2, {{-4,-9,-4,9},{4,-9,4,9}}},
        [BRAKE_L] = {2, {{-5,-9,-5,9},{-5,9,6,9}}},
        [BRAKE_R] = {5, {{-6,9,-6,-9},{-6,-9,5,-9},{5,-9,5,0},{5,0,-6,0},{0,0,7,9}}},
        [BOOST] = {5, {{2,-12,-7,1},{-7,1,0,1},{0,1,-2,11},{-2,11,8,-2},{8,-2,1,-2}}},
        [FIRE] = {4, {{0,-12,0,-5},{0,5,0,12},{-12,0,-5,0},{5,0,12,0}}},
        [THROTTLE] = {4, {{-12,8,0,0},{0,0,12,8},{-12,0,0,-8},{0,-8,12,0}}},
        [VIEW] = {8, {{-10,-8,-5,-8},{-10,-8,-10,-3},{10,-8,5,-8},{10,-8,10,-3},
                      {-10,8,-5,8},{-10,8,-10,3},{10,8,5,8},{10,8,10,3}}},
        [REAR] = {4, {{-9,1,9,1},{9,1,9,8},{-9,1,-3,-5},{-9,1,-3,7}}},
        [DROP] = {3, {{0,-10,0,9},{0,9,-7,2},{0,9,7,2}}},
    };
    const SDL_FColor light = {0.93f, 0.99f, 1.0f, 0.30f}, ice = {0.53f, 0.89f, 1.0f, 0.30f},
        gold = {1.0f, 0.82f, 0.52f, 0.30f};
    const TouchFinger *steer = NULL;
    uint16_t held = pad->pressed | (pad->throttle_on && !pad->menu ? PAD_CROSS : 0);
    for (unsigned i = 0; i < TOUCH_FINGERS; ++i) {
        const TouchFinger *f = &pad->fingers[i];
        if (!f->active || !f->control) continue;
        held |= f->control->button;
        if (!f->control->button) steer = f;
    }
    SDL_BlendMode prior = SDL_BLENDMODE_NONE;
    SDL_GetRenderDrawBlendMode(renderer, &prior);
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    const float s = pad->scale;
    for (unsigned i = 1; i < pad->count; ++i) {
        const TouchControl *c = &pad->controls[i];
        const bool down = (held & c->button) != 0;
        const SDL_FColor color = c->icon == BOOST || c->icon == THROTTLE ? gold : ice;
        ring(renderer, c->center, c->radius, s * (down ? 6 : 2.5f), down ? light : color);
        strokes(renderer, c->center, c->radius / 25, s * 2.7f, light, icons[c->icon].segments, icons[c->icon].count);
    }
    const TouchControl *c = &pad->controls[0];
    const float steer_scale = c->radius / 65;
    if (pad->digital) {
        static const int8_t outline[][4] = {
            {-20,-54,20,-54}, {20,-54,20,-20}, {20,-20,54,-20},
            {54,-20,54,20}, {54,20,20,20}, {20,20,20,54},
            {20,54,-20,54}, {-20,54,-20,20}, {-20,20,-54,20},
            {-54,20,-54,-20}, {-54,-20,-20,-20}, {-20,-20,-20,-54},
        };
        strokes(renderer, c->center, steer_scale, 4*steer_scale, ice, outline, SDL_arraysize(outline));
        static const uint16_t directions[] = {PAD_UP, PAD_RIGHT, PAD_DOWN, PAD_LEFT};
        static const int8_t chevrons[][2][4] = {
            {{-9,-30,0,-39},{0,-39,9,-30}}, {{30,-9,39,0},{39,0,30,9}},
            {{-9,30,0,39},{0,39,9,30}}, {{-30,-9,-39,0},{-39,0,-30,9}},
        };
        held |= steer ? direction(pad, steer) : 0;
        for (unsigned i = 0; i < SDL_arraysize(directions); ++i)
            strokes(renderer, c->center, steer_scale, (held & directions[i] ? 6 : 3)*steer_scale, light, chevrons[i], 2);
    } else {
        ring(renderer, c->center, c->radius, 2.5f*steer_scale, ice);
        const SDL_FPoint vector = steer ? stick(steer) : (SDL_FPoint){0, 0};
        const SDL_FPoint knob = {c->center.x + vector.x * 40*steer_scale, c->center.y + vector.y * 40*steer_scale};
        ring(renderer, knob, 20*steer_scale, (steer ? 5 : 3)*steer_scale, light);
    }
    SDL_SetRenderDrawBlendMode(renderer, prior);
}
