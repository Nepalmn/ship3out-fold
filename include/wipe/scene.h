/* The scene section of the link (docs/r-design.md): what G's draw calls were
 * given, for R to draw in the window.  A section is one FIELD, any TEXTURE
 * updates, then the track, model, effect, sky and view records of a new scene.
 *
 * Every record starts with a SceneHeader; `bytes` counts the header and is a
 * multiple of 4.  Every field is a fixed-width little-endian integer, so
 * hosts of different widths send the same bytes. Coordinates keep the game's units. */
#ifndef WIPE_SCENE_H
#define WIPE_SCENE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint16_t type;  /* SCENE_* */
    uint16_t flags;
    uint32_t bytes;
} SceneHeader;

enum { SCENE_FIELD = 1, SCENE_VIEW, SCENE_TEXTURE, SCENE_MESH, SCENE_TRACK, SCENE_SKY,
       SCENE_MODEL, SCENE_INSTANCE, SCENE_EFFECT_CAMERA, SCENE_EFFECT,
       SCENE_OVERLAY, SCENE_ANCHORED_OVERLAY, SCENE_TRACK_BANK, SCENE_SHIP_WALL, SCENE_SHADOW,
       SCENE_RACE_MOTION, SCENE_HUD_DIGITS, SCENE_STEP_VIEW, SCENE_SHIP_FLOOR, SCENE_CONTACT,
       SCENE_CLASSIC_FRUSTUM, SCENE_CLASSIC_MODEL, SCENE_CLASSIC_INSTANCE, SCENE_CLASSIC_SKY_BANK,
       SCENE_CLASSIC_RUN, SCENE_CLASSIC_SHADOW, SCENE_CLASSIC_GLOW,
       /* Resident world: header-only references. Flags are the zero-based
        * scenery owner, or a count of unchanged draws at the same offset. */
       SCENE_SCENERY_REF, SCENE_TRACK_REPEAT,
       /* Flags: ship index. Payload: current floor and rising neighbours
        * as SceneWallPlanes, or no planes when airborne. */
       SCENE_DIRECTOR_ROAD };
/* GP0 packets outside the reconstructed 3D passes, in bucket display order.
 * A RUN's flags are stage:5 | bucket:11. Payload repeats (descriptor, words).
 * Descriptor: view-local patch index:16 | spare digits:2 | patch kind:6 | word count:8.
 * A POOL run belongs to the current phase, not the whole PAL scene. */
enum { SCENE_PATCH_ANCHOR = 1, SCENE_PATCH_INDICATOR, SCENE_PATCH_GAUGE, SCENE_PATCH_DIGIT };
enum { SCENE_CLASSIC_EARLY, SCENE_CLASSIC_MIDDLE, SCENE_CLASSIC_FINAL, SCENE_CLASSIC_POOL,
       SCENE_CLASSIC_BUCKETS = 1074 };
enum { SCENE_VRAM_W = 1024, SCENE_VRAM_H = 512 };
/* The GTE distance H alone does not determine the Classic clipping planes. */
typedef struct {
    SceneHeader head;
    int32_t screen, horizontal, vertical, near, width, height;
    int16_t zsf3, zsf4;
} SceneClassicFrustum;
enum { SCENE_SKY_ROWS = 25, SCENE_SKY_COLUMNS = 8, SCENE_SKY_SECTORS = 64 };
enum {
    SCENE_MESH_STRIP = 0, SCENE_MESH_BATCH = 65536, SCENE_MESH_SKY = 98304,
    SCENE_MESH_LIMIT = SCENE_MESH_SKY + SCENE_SKY_SECTORS * SCENE_SKY_COLUMNS,
};
enum { SCENE_TRACK_BANKS = 2 * 256, SCENE_TRACK_TILES = 16 };
/* Zero disables capture; ORIGINAL uses retail's track visibility lists.
 * ALL skips the radius cutoff and submits the full track. */
enum { SCENE_DRAW_ALL = INT32_MAX };
#define SCENE_DRAW_ORIGINAL (UINT32_C(1) << 31)
/* Internal capture modes. Both carry all Classic texture levels. */
#define SCENE_DRAW_CLASSIC (SCENE_DRAW_ORIGINAL | UINT32_C(1))
#define SCENE_DRAW_CLASSIC_FULL (SCENE_DRAW_ORIGINAL | UINT32_C(2))
enum {
    SCENE_DRAW_TEXTURED = 1, SCENE_DRAW_SEMI = 2, SCENE_DRAW_CULL = 4,
    SCENE_DRAW_FLOOR = 8, /* strip surface may receive projected shadows */
    SCENE_DRAW_RAMP = 16, /* model face or overlay: colour ramps by the next PAL update (see SceneModelFace) */
    SCENE_DRAW_FADE = 32, /* model face or overlay: texture fades to its next frame */
};
enum { SCENE_OVERLAY_FIELD = 1, SCENE_OVERLAY_RAW = 2, SCENE_OVERLAY_FILTERED = 4,
       SCENE_OVERLAY_GAUGE = 8 };
enum { SCENE_GAUGE_THRUST, SCENE_GAUGE_SPEED, SCENE_GAUGE_ENERGY, SCENE_GAUGES };
enum { SCENE_OVERLAY_FRONT = 0, SCENE_OVERLAY_BACK = 1072 };
enum {
    SCENE_LAYOUT_SCREEN, SCENE_LAYOUT_MENU,
    SCENE_LAYOUT_TOP_LEFT, SCENE_LAYOUT_TOP_CENTER, SCENE_LAYOUT_TOP_RIGHT,
    SCENE_LAYOUT_BOTTOM_LEFT, SCENE_LAYOUT_BOTTOM_CENTER, SCENE_LAYOUT_BOTTOM_RIGHT,
    SCENE_LAYOUT_COUNT
};

/* WORLD replaces draw records without advancing the PAL interpolation endpoints.
 * FULL and RETAIL share resident assets; only FULL submits the entire circuit. */
enum { SCENE_FIELD_RESET = 1u << 0, SCENE_FIELD_UI = 1u << 1, SCENE_FIELD_CLASSIC = 1u << 2,
       SCENE_FIELD_WORLD = 1u << 3, SCENE_FIELD_FULL = 1u << 4, SCENE_FIELD_RETAIL = 1u << 5 };

enum { SCENE_HUD_PRECISE = 1, SCENE_HUD_RACE_RUNNING = 2, SCENE_HUD_CHECK_RUNNING = 4 };
/* Detached 1X still advances the game's clocks by four hundredths per tick. */
enum { SCENE_HUD_TICK_MS = 40 };

typedef struct {
    SceneHeader head;
    uint32_t serial;     /* scene numbered from 1; 0 on video or blank fields */
    uint32_t views;      /* its VIEW records, at least 1 */
    int16_t  display[4]; /* its DISPENV disp: x, y, w, h in VRAM */
    uint32_t dropped;    /* scenes recorded but never put on display, so far */
    uint32_t record_ns;  /* time the recorder spent since the last FIELD */
    uint32_t projection_checks; /* integer projections checked since the last FIELD */
    uint32_t generation; /* owner of the displayed scene's mesh ids */
} SceneField;

/* One view of a scene, recorded on submission. UI-only views have no camera
 * and carry a zero projection distance. */
typedef struct {
    SceneHeader head;
    uint32_t view;         /* its place in the scene, from 0 */
    int16_t  clip[4];      /* DRAWENV clip: x, y, w, h in VRAM */
    int16_t  offset[2];    /* DRAWENV ofs */
    int16_t  geometry[2];  /* the GTE's screen offset (SetGeomOffset), whole pixels */
    int16_t  rotation[9];  /* camera rotation, 4.12, row major, before the aspect */
    uint16_t clear_on;     /* DRAWENV isbg: the view is cleared to `clear` */
    int32_t  position[3];  /* the camera translation the world is drawn with */
    int32_t  aspect;       /* vertical scale of the rotation, 8.8 */
    int32_t  screen;       /* the GTE's projection distance H */
    int32_t  distance;     /* twice the view-space Z translation */
    uint8_t  clear[3];     /* r, g, b */
    uint8_t  hud_flags;
    uint16_t classic_flares; /* ship mask: replace projected triangles at live sockets */
    uint8_t classic_live; /* packets delegated to phase-aware Classic passes */
    uint8_t classic_full; /* include world outside the retail visibility lists */
} SceneView;

/* Destination pixels of a texture upload/copy, or the full mirror on reset.
 * Followed by w*h uint16_t pixels, row major, then a zero halfword if odd. */
typedef struct {
    SceneHeader head;
    uint16_t x, y, w, h;
} SceneTexture;

/* Resident owner-local XYZ. IDs are unique within a circuit generation. */
typedef struct {
    SceneHeader head;
    uint32_t id, generation, revision;
    int32_t xyz[4][3];
} SceneMesh;

/* One strip face, batch triangle, or sky quad. The quad corners retain PS1
 * ordering. Materials are per draw (pickup pad colours change in play). */
typedef struct {
    SceneHeader head;
    uint32_t mesh;
    union { uint16_t tpage, bank; }; /* bank for strip faces */
    union { uint16_t clut, strip_selector; }; /* strip: Classic visibility-list subdivision selector */
    uint16_t uv[4];
    uint8_t color[4][4]; /* RGB, 0 */
    uint8_t corners, flags;
    union {
        uint16_t pad_pulse; /* strip: palette and turn phase, or SCENE_PULSE_GLOW */
        struct { uint8_t batch_flags, batch_selector; }; /* Classic circuit triangles */
    };
} SceneDraw;
enum { SCENE_PULSE_GLOW = 1u << 14 };

typedef struct {
    uint16_t tpage, clut, uv[4];
} SceneTextureTile;

/* Highest-detail track material, in row-major 4x4 order. */
typedef struct {
    SceneHeader head;
    uint32_t bank;
    SceneTextureTile tile[SCENE_TRACK_TILES];
} SceneTrackBank;
enum { SCENE_TRACK_COARSE_TILES = 5 }; /* one whole face and four quarters */
typedef struct {
    SceneTrackBank fine;
    SceneTextureTile coarse[SCENE_TRACK_COARSE_TILES];
} SceneClassicTrackBank;

/* SKY starts the sky draws of this view. The scale/translation are the
 * resolved sky transform; the normal VIEW still owns the raster rectangle. */
typedef struct {
    SceneHeader head;
    int16_t rotation[9], cell; /* 64-unit sectors of the backdrop angle */
    int32_t translation[3];
    uint16_t screen;
    int16_t azimuth; /* authored offset, in 4096 units per turn */
    int16_t geometry[2];
} SceneSky;
typedef struct {
    SceneHeader head;
    int16_t vertices[SCENE_SKY_ROWS+1][10][4];
    uint32_t colors[SCENE_SKY_SECTORS][8];
    struct { uint32_t shade; SceneTextureTile tile; } rim[SCENE_SKY_SECTORS];
} SceneClassicSkyBank;

/* Indexed model geometry: XYZ triples of signed halfwords, then a zero
 * halfword if odd. Assigned in order within the displayed race generation. */
typedef struct {
    SceneHeader head;
    uint32_t id, vertices;
} SceneModel;

enum { SCENE_MODEL_VERTICES = 256 };
enum { SCENE_MODEL_RESOLVED, SCENE_MODEL_WORLD, SCENE_MODEL_HULL, SCENE_MODEL_ORIENTED };

/* Stable draw owners; add the slot in its owning game's array. */
enum {
    SCENE_OWNER_TRACK = 1 << 16, SCENE_OWNER_SHIP = 2 << 16,
    SCENE_OWNER_DROID = 3 << 16, SCENE_OWNER_MARKER = 4 << 16,
    SCENE_OWNER_BIRD = 5 << 16, SCENE_OWNER_ANIMATION = 6 << 16,
    SCENE_OWNER_WEAPON = 7 << 16, SCENE_OWNER_TRAIL = 8 << 16,
    SCENE_OWNER_SHIP_EFFECT = 9 << 16,   /* two status overlays per ship */
};

enum { SCENE_SHIP_COUNT = 15, SCENE_PARTICLE_COUNT = 31, SCENE_EVENT_CAPACITY = 2048 };
enum { SCENE_DEBRIS_COUNT = 128, SCENE_DEBRIS_TRAILS = 32 };
enum { SCENE_SHIP_EFFECT_REFLECTOR, SCENE_SHIP_EFFECT_SHIELD };

typedef struct {
    int32_t point[3], normal[3]; /* world point and inward 4.12 normal */
} SceneWallPlane;

enum { SCENE_DIRECTOR_FLOORS = 3 };

/* SCENE_SHIP_FLOOR: the floor face a wreck rests on. SCENE_SHIP_WALL: one
 * wall of the track around a drawn ship (its section and the neighbouring
 * ones), one record per wall. Past a wall it may not be hidden from inside. */
typedef struct {
    SceneHeader head;
    uint32_t ship;
    SceneWallPlane plane;
} SceneShipContact;

/* SCENE_CONTACT: a surface a model instance (key: its owner) or an effect
 * (key: its motion key) touches, such as the floor a missile rides above.
 * That surface may not hide an instance: its fragments past the plane draw
 * just in front of it. An effect stands off it instead. */
typedef struct {
    SceneHeader head;
    uint32_t key;
    SceneWallPlane plane;
} SceneContact;

/* The current ships and player cameras at a real motion substep. Ship
 * transforms are relative to the retained PAL scene; camera transforms are
 * absolute. The two player slots are local players, not order-of-draw or
 * AI indices; opponents are indexed by ship. */
enum { SCENE_RACE_PLAYERS = 2 };
typedef struct {
    uint32_t ship;             /* one-based, 0 for no update */
    int32_t origin[3], position[3];
    float rotation[9];         /* in 4.12 units; fractions are retained */
    float pitch_fraction;      /* also apply the delta at phase zero */
    float floor_normal[3];     /* SceneShadow.normal at this pose; 4.12 units, not normalized */
    int16_t brake_turn[2];     /* local hinge turns since phase zero; 4096 per revolution */
} SceneRacePose;
typedef struct {
    SceneRacePose pose;
    uint32_t view;             /* one-based, 0 to keep the PAL camera */
    int32_t camera[3];
    float camera_rotation[9];  /* in 4.12 units; fractions are retained */
    int32_t camera_screen, camera_aspect, camera_distance; /* live lens; screen 0 keeps PAL */
    uint32_t hud_view;           /* one-based owner of the race HUD */
    float gauges[SCENE_GAUGES];  /* normalized fills */
    uint32_t speed_hundredths;
    uint32_t clock_advance;      /* elapsed hundredths since the retained HUD */
} SceneRacePlayer;
/* A weapon record's world position at the substep; owner is its
 * SCENE_OWNER_WEAPON instance owner, or 0. Indexed by record slot. */
enum { SCENE_RACE_WEAPONS = 32 };
typedef struct {
    uint32_t owner;
    int32_t position[3];
} SceneRaceWeapon;
typedef struct {
    SceneHeader head;
    uint32_t phase;            /* 0: retained PAL scene; >0: live ship delta */
    uint32_t steps;            /* motion steps per PAL update */
    SceneRacePlayer player[SCENE_RACE_PLAYERS];
    SceneRacePose opponent[SCENE_SHIP_COUNT];
    SceneRaceWeapon weapon[SCENE_RACE_WEAPONS];
} SceneRaceMotion;

/* PAL 2X-8X: after the scene's views and before SCENE_RACE_MOTION, one per
 * world view; CONTACT, EFFECT_CAMERA and EFFECT for that substep follow.
 * They replace the view's particle contacts and stepped effects at that phase. */
typedef struct {
    SceneHeader head;
    uint32_t view, phase;
} SceneStepView;

/* The exact floor face, GTE divisor and texture grid of the PAL draw.
 * Only the caster pose and the viewing camera move between draws. */
typedef struct {
    SceneHeader head;
    int32_t plane[3], normal[3], magnitude;
    uint16_t tpage, clut;
    uint8_t u[5], v[5], ship, intensity;
    uint32_t mode;
} SceneClassicShadow;

/* Classic owns the pixels and brightness history. A zero box means no
 * read this tick; the nozzle disc itself is still drawn. */
typedef struct {
    SceneHeader head;
    int16_t x, y, width, height;
    uint16_t mask;
    uint8_t ship, page, color[3], reserved;
} SceneClassicGlow;

enum { SCENE_SHADOW_SECTIONS = 4 };
/* One textured shadow per ship. Its projection is applied to the floor
 * faces in the listed section ranges, not drawn as a floating quad. The
 * normal is the projection direction: the floor normals of neighbouring
 * sections blended by the ship's progress between their centers. */
typedef struct {
    SceneHeader head;
    uint32_t ship;
    int32_t center[3], across[3], aft[3];
    int16_t normal[3];
    uint16_t first[SCENE_SHADOW_SECTIONS], count[SCENE_SHADOW_SECTIONS];
    uint16_t uv[2], tpage, clut;
    uint8_t rgb[3], next_rgb[3]; /* PAL 2X-8X: rgb becomes next_rgb by the next PAL update */
} SceneShadow;

/* Followed by SceneModelFace records. For resolved models, the transform
 * includes the view, aspect and depth offset. For world-space draws the
 * translation is the object origin; oriented models and hulls add a local rotation. */
typedef struct {
    SceneHeader head;
    uint32_t mesh, owner;
    int16_t rotation[9];
    uint8_t mode, pad;
    int32_t translation[3];
    int32_t travel[3];          /* world displacement over the next PAL interval */
} SceneInstance;

/* Classic model: SceneModel followed by the original packed vertex pairs.
 * Classic instance: pose, current draw settings, then fixed-stride asset
 * records. No conversion to R triangles or back to PS1 primitives. */
typedef struct {
    SceneInstance pose;
    uint32_t tint;
    uint16_t primitives;
    uint8_t depth_bias, tinted;
    uint16_t inline_vertices; /* transient mesh: packed pairs directly precede primitives */
    uint16_t has_world;       /* SceneClassicBasis follows header when a substep can move this owner */
} SceneClassicInstance;
typedef struct { int16_t rotation[9], pad; int32_t position[3]; } SceneClassicBasis;

typedef struct SceneModelFace {
    uint8_t indices[4], corners, flags;
    uint16_t tpage, clut, uv[4];
    uint8_t color[4][3];
    /* PAL 2X-8X: with SCENE_DRAW_FADE the texture frame shows for `total`
     * PAL updates, `done` of which precede this one, fading into the next
     * frame (next_tpage/next_clut, UVs moved by next_shift) across them.
     * With SCENE_DRAW_RAMP corner 0's colour becomes next_rgb by the next
     * update and every corner moves by the same amount. */
    uint8_t done, total;
    uint8_t next_rgb[3], pad;
    uint16_t next_tpage, next_clut;
    uint8_t next_shift[2]; /* U, V, modulo 256 */
    uint16_t spare;
} SceneModelFace;

/* A run of effects shares the resolved projection inputs of its original draw
 * calls. Translation is in the same units as the input to the projection. */
typedef struct {
    SceneHeader head;
    int32_t translation[3], geometry[2];
    int16_t rotation[9];
    uint16_t screen;
} SceneEffectCamera;

enum { SCENE_EFFECT_POLY, SCENE_EFFECT_LINE, SCENE_EFFECT_PIXELS,
       SCENE_EFFECT_BILLBOARD, SCENE_EFFECT_FAN, SCENE_EFFECT_ROAD_GLOW, SCENE_EFFECT_ROAD_GLINT,
       SCENE_EFFECT_SIZED };
enum {
    SCENE_EFFECT_HALF = 1,     /* world inputs halved before rotation (billboards) */
    SCENE_EFFECT_DECAL = 2,    /* projected onto track; depth bias toward the eye */
    SCENE_EFFECT_PARTICLE = 4, /* smoke or fire particle volume: carries shrink_depth */
    SCENE_EFFECT_WALL = 8,    /* R stands it off the source contact plane */
    SCENE_EFFECT_FLARE = 16,  /* R depth tests its light centre, not its pixels */
    SCENE_EFFECT_VOLUME = 32, /* camera-facing sprite with a rounded front surface */
    SCENE_EFFECT_STEPPED = 64, /* steps with the ships: no blend; a step block replaces it */
    SCENE_EFFECT_SOCKET = 128, /* exhaust geometry in world axes, projected with the hull's lens */
};

/* Effect identities are per view, with separate ranges for each emitter. */
enum {
    SCENE_EFFECT_KEY_EXHAUST = 1u << 28,
    SCENE_EFFECT_KEY_SPRAY = 3u << 28, SCENE_EFFECT_KEY_WATER = 4u << 28,
    SCENE_EFFECT_KEY_WEAPON = 5u << 28,
    SCENE_EFFECT_KEY_EVENT = 6u << 28,
    SCENE_EFFECT_KEY_DEBRIS = 7u << 28,
    SCENE_EFFECT_KEY_PARTICLE = 8u << 28,
    SCENE_EFFECT_KEY_MARKER = 9u << 28, /* checkpoint lights: slot, side, sweep */
    SCENE_EFFECT_KEY_PLASMA = 10u << 28, /* flying core */
    SCENE_EFFECT_KEY_GLINT = 11u << 28, /* low bits: ship * SCENE_ROAD_GLINTS + glint */
    SCENE_EFFECT_KEY_SPARK = 12u << 28, /* one-shot line: slot only, never interpolated */
    /* Event, particle, debris and spark pools only. Except for one-shots,
     * bits 16..26 hold the slot (including the trail bit), 0..15 its generation. */
    SCENE_EFFECT_PRIVATE = 1u << 27,
};
enum { SCENE_PLASMA_FLOOR = 34, SCENE_PLASMA_WALLS = 35 }; /* contact-only layers */
/* TIP0/TIP1 are the player's wing-tip strips, ship_tips[0] and [1]. */
enum { SCENE_EXHAUST_FLARE, SCENE_EXHAUST_INNER, SCENE_EXHAUST_OUTER, SCENE_EXHAUST_HOT,
       SCENE_EXHAUST_CORE, SCENE_EXHAUST_RIBBON, SCENE_EXHAUST_TIP0, SCENE_EXHAUST_TIP1,
       SCENE_EXHAUST_LAYERS };
/* Four Classic gouraud quads between successive rings of a stepped ribbon. */
static const uint8_t scene_trail_faces[4][4] = {{4,0,6,2}, {5,1,4,0}, {1,5,3,7}, {3,7,2,6}};

enum { SCENE_ROAD_GLINTS = 3 };
typedef struct {
    int32_t center[3]; /* world units */
    int16_t across[3], along[3]; /* authored fan edges, 4.12 units */
    uint16_t ship, first[4], count[4];
    uint8_t rgb[3];
} SceneRoadGlow;

/* SIZED uses the existing offset payload for unprojected sizing inputs.
 * Rotated particles carry two 4.12 axes; smoke uses the GTE depth cue. */
enum { SCENE_SIZE_ROTATED, SCENE_SIZE_PERSPECTIVE, SCENE_SIZE_GROW, SCENE_SIZE_SHRINK, SCENE_SIZE_SMOKE };
typedef struct {
    uint32_t size;
    int16_t axis[2][2];
    int32_t dqb;
    int16_t dqa;
    uint8_t mode, pad;
} SceneSpriteScale;

/* Full-width, camera-relative input, or local XYZ for resolved trail meshes.
 * Sprites and fans carry the anchor and four offsets in the picture/view plane.
 * Billboards carry authored dimensions and roll; the presenter forms the
 * corners in the view it actually draws.
 * Line records have two endpoints or four points forming a three-segment strip. */
typedef struct {
    SceneHeader head;
    union {
        int32_t xyz[4][3];
        SceneRoadGlow road;
        struct { int32_t center[3]; int8_t size_jitter; } glint; /* world-space sprite centre */
        struct {
            int32_t anchor[3];
            union { int32_t offset[4][2]; SceneSpriteScale scale; };
        } sprite;
        struct {
            int32_t anchor[3];
            int16_t width, height, turn, captured_roll;
            int32_t captured_aspect;
            int32_t origin[3]; /* Classic: world centre of charging burst */
        } billboard;
    };
    uint16_t uv[4], tpage, clut;
    uint8_t color[4][3], kind, corners, flags, space;
    uint32_t motion_key; /* zero means no interpolation history */
    /* Serialized only with SCENE_EFFECT_WALL or SCENE_EFFECT_PARTICLE. */
    SceneWallPlane wall;
    /* The depth beyond which a particle's original size stops shrinking (its
     * floor), or 0 if it never does. */
    int32_t shrink_depth;
} SceneEffect;
enum { SCENE_EFFECT_BASE_BYTES = offsetof(SceneEffect, wall) };

/* Picture-local coordinates, or pixel offsets from a source anchor projected
 * with the latest EFFECT_CAMERA. Space chooses the full display or the
 * view's offset and clip; layout anchors HUD groups or fits menu content.
 * Higher buckets draw first, in reverse submission order within a bucket. */
typedef struct {
    SceneHeader head;
    int16_t xy[4][2];
    union {
        int16_t anchor[3];
        struct { uint16_t index, width; int16_t original; } gauge;
        /* SCENE_DRAW_FADE on a screen-local, additive textured overlay. */
        struct { uint16_t tpage, clut, uv_shift; } fade;
    };
    uint16_t uv[4], tpage, clut, bucket;
    uint8_t color[4][3], corners, flags, space, layout;
    union {
        /* SCENE_DRAW_RAMP: every corner moves by corner 0's colour delta. */
        struct { uint8_t next_rgb[3], target_ship; }; /* anchored marker: one-based, 0 for static */
        /* SCENE_DRAW_FADE: elapsed and total PAL updates for this frame. */
        struct { uint8_t age, span; } fade_time;
    };
} SceneOverlay;

enum { SCENE_HUD_RACE_CLOCK, SCENE_HUD_CHECK_CLOCK, SCENE_HUD_SPEED };
enum { SCENE_HUD_TIME, SCENE_HUD_FRACTION, SCENE_HUD_DECIMAL, SCENE_HUD_LAP, SCENE_HUD_DIGIT_LIMIT = 8 };
typedef struct {
    SceneHeader head;
    uint32_t value;
    int16_t x, y;
    uint16_t tpage, clut;
    uint8_t glyph[12][3]; /* texture U, V, and width for 0..9, ':' and '.' */
    uint8_t height, source, format, flags, layout;
} SceneHudDigits;

_Static_assert(sizeof(SceneHeader) == 8, "SceneHeader must not pad");
_Static_assert(sizeof(SceneField) == 40, "SceneField must not pad");
_Static_assert(sizeof(SceneView) == 80, "SceneView must not pad");
_Static_assert(offsetof(SceneView, position) == 48, "SceneView must not pad");
_Static_assert(sizeof(SceneTexture) == 16, "SceneTexture must not pad");
_Static_assert(sizeof(SceneMesh) == 68, "SceneMesh must not pad");
_Static_assert(sizeof(SceneDraw) == 44, "SceneDraw must not pad");
_Static_assert(sizeof(SceneTrackBank) == 204, "SceneTrackBank must not pad");
_Static_assert(sizeof(SceneSky) == 48, "SceneSky must not pad");
_Static_assert(sizeof(SceneModel) == 16, "SceneModel must not pad");
_Static_assert(sizeof(SceneInstance) == 60, "SceneInstance must not pad");
_Static_assert(sizeof(SceneShipContact) == 36, "SceneShipContact must not pad");
_Static_assert(sizeof(SceneContact) == 36, "SceneContact must not pad");
_Static_assert(sizeof(SceneShadow) == 84, "SceneShadow must not pad");
_Static_assert(sizeof(SceneModelFace) == 44, "SceneModelFace must not pad");
_Static_assert(sizeof(SceneEffectCamera) == 48, "SceneEffectCamera must not pad");
_Static_assert(sizeof(SceneEffect) == 116, "SceneEffect must not pad");
_Static_assert(sizeof(SceneOverlay) == 64, "SceneOverlay must not pad");
_Static_assert(sizeof(SceneHudDigits) == 64, "SceneHudDigits wire layout");
_Static_assert(sizeof(SceneStepView) == 16, "SceneStepView must not pad");

#endif
