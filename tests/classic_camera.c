#include "classic_camera.h"
#include "classic_circuit.h"
#include "classic_models.h"
#include "classic_ot.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "classic_billboards.inc"
#include "classic_live.inc"
#include "classic_wake.inc"
#include "classic_instruments.inc"

static void test_scaled_raster(void)
{
    /* Offset the display onto the second page. A shaded right triangle
     * crosses the middle of native pixel (2,1); a sprite adds blue over
     * both sides. The native feedback page remains a single sample. */
    static uint16_t page[VRAM_W*VRAM_H];
    uint16_t scaled[64*64];
    uint8_t rgb[64*64*3];
    const uint32_t commands[] = {
        0xe3000000, 0xe407ffff, 0xe5000000 | (256<<11) | 8,
        0x60000000, 0, 0x00040004,
        0x30000000, 0, 128, 4, 128<<8, 4<<16,
        0xe1000020, 0x6a400000, 0x00010002,
    };
    classic_raster_begin(page,COLOUR_TRUE);
    classic_raster_scale(scaled,rgb,8,256,4,4,16);
    classic_raster_words(commands,sizeof commands/sizeof *commands);
    classic_raster_rgb(rgb,64*3,8,256,4,4);
    const uint8_t *inside=rgb+3*(24*64+39);
    const uint8_t *outside=inside+3;
    assert(inside[0]==78 && inside[1]==48 && inside[2]==64);
    assert(!outside[0] && !outside[1] && outside[2]==64);
    assert(page[257*VRAM_W+10]==(8 | 4<<5 | 8<<10));
}

static void test_full_effects(void)
{
    static DecodedScene scene;
    SceneView *view=&scene.views[0].view;
    *view=(SceneView){.aspect=256,.screen=256,.geometry={160,120},.classic_full=1,
                      .rotation={4096,0,0,0,4096,0,0,0,4096}};
    DecodedEffect pool[5]={0};
    scene.effects=pool;
    scene.views[0].effects_end=5;
    pool[0].draw=(SceneEffect){.kind=SCENE_EFFECT_SIZED,.corners=4,.motion_key=SCENE_EFFECT_KEY_PARTICLE,
        .flags=SCENE_DRAW_TEXTURED|SCENE_DRAW_SEMI,.space=SCENE_EFFECT_VOLUME|SCENE_EFFECT_PARTICLE,
        .sprite={.anchor={16384,0,65536},.scale={.size=32,.mode=SCENE_SIZE_SHRINK}}};
    /* 65536 to the right must not reappear at x=0 in camera space. */
    pool[1]=pool[0];
    pool[1].draw.sprite.anchor[0]=65536;
    pool[1].draw.sprite.anchor[2]=1024;
    pool[2].draw=(SceneEffect){.kind=SCENE_EFFECT_SIZED,.corners=4,.motion_key=SCENE_EFFECT_KEY_EVENT,
        .flags=SCENE_DRAW_TEXTURED|SCENE_DRAW_SEMI,.space=SCENE_EFFECT_VOLUME,
        .sprite={.anchor={0,0,40000},.scale={.size=32,.mode=SCENE_SIZE_SMOKE,.dqb=2048<<12}}};
    pool[3].draw=(SceneEffect){.kind=SCENE_EFFECT_LINE,.corners=2,.motion_key=SCENE_EFFECT_KEY_DEBRIS,
        .xyz={{0,0,40000},{5000,0,40000}},.color={{0},{96,64,32}}};
    pool[4].draw=(SceneEffect){.kind=SCENE_EFFECT_LINE,.corners=2,.motion_key=SCENE_EFFECT_KEY_DEBRIS|(1u<<16),
        .xyz={{0,0,-65535},{32,0,-65535}}};
    Gte gte={0};
    ClassicGlow glow={0};
    ShipOrderingTag ot[SCENE_CLASSIC_BUCKETS]={0};
    struct { POLY_FT4 particle, smoke; LINE_G2 line; POLY_FT4 spare[2]; } result;
    ShipRenderer r={.gte=&gte,.ot=ot,.packets=(void *)&result};
    classic_models_submit(&scene,0,1,false,glow.view,&r);
    assert(r.packets==(uint8_t *)result.spare);
    assert(nextPrim(ot+511)==&result.particle && result.particle.x0==220 && result.particle.x3==228);
    assert(nextPrim(ot+625)==&result.smoke && result.smoke.x0==152 && result.smoke.x3==168);
    assert(nextPrim(ot+630)==&result.line && result.line.x0==160 && result.line.x1==192);
    /* An orphan from the other pool cannot steal the first partner, and a
     * saturated private pool cannot consume the native pair's budget. */
    static DecodedEffect lines[SCENE_DEBRIS_COUNT+3];
    for (unsigned i=0; i<SCENE_DEBRIS_COUNT; ++i) {
        lines[i]=pool[4]; /* behind the camera */
        lines[i].draw.motion_key=SCENE_EFFECT_KEY_DEBRIS|SCENE_EFFECT_PRIVATE|(i<<16);
    }
    lines[SCENE_DEBRIS_COUNT]=pool[3];
    lines[SCENE_DEBRIS_COUNT].draw.motion_key|=SCENE_EFFECT_PRIVATE;
    lines[SCENE_DEBRIS_COUNT+1]=pool[3];
    lines[SCENE_DEBRIS_COUNT+2]=pool[4];
    scene.effects=lines;
    for (unsigned first=0; first<=SCENE_DEBRIS_COUNT; first+=SCENE_DEBRIS_COUNT) {
        scene.views[0].effects_first=first;
        scene.views[0].effects_end=SCENE_DEBRIS_COUNT+3;
        memset(ot,0,sizeof ot);
        r.packets=(void *)&result;
        classic_models_submit(&scene,0,1,false,glow.view,&r);
        assert(r.packets==(uint8_t *)&result+sizeof(LINE_G2) && nextPrim(ot+630)==&result);
    }
    scene.views[0].effects_first=0;
    scene.effects=pool;
    /* A matching empty substep clears live sprites, but not the PAL pool
     * retained when presentation is fixed to the PAL update. */
    scene.motion.steps=8;
    scene.motion.phase=scene.step_phase=1;
    scene.views[0].effects_end=1;
    pool[0].draw.sprite.scale.mode=SCENE_SIZE_GROW;
    pool[0].draw.sprite.anchor[0]=0;
    pool[0].draw.sprite.anchor[2]=1024;
    memset(ot,0,sizeof ot);
    r.packets=(void *)&result;
    classic_models_submit(&scene,0,1,false,glow.view,&r);
    assert(nextPrim(ot+8)==&result.particle && result.particle.x0==152 && result.particle.x3==168);
    view->classic_live=1;
    memset(ot,0,sizeof ot);
    r.packets=(void *)&result;
    classic_models_submit(&scene,0,1,false,glow.view,&r);
    assert(r.packets==(uint8_t *)&result && !nextPrim(ot+8));
}

/* A moving eye on a flat road strip, with one half-pixel-free screen-space
 * displacement per world unit. Inspect OT-linked PS1 packets, not submissions. */
int main(void)
{
    test_live_packets();
    test_full_effects();
    test_billboards();
    test_wake();
    test_instruments();
    static DecodedScene scene;
    scene.previous = true;
    SceneView *view = &scene.views[0].view;
    *view = (SceneView){.aspect=256,.screen=256,.geometry={160,120},.rotation={4096,0,0,0,4096,0,0,0,4096}};
    scene.previous_views[0].view = *view;
    view->position[0] = 16;
    Gte gte;
    gte_reset(&gte);
    ShipOrderingTag ot[1074] = {0};
    POLY_FT4 quad = {0};
    setPolyFT4(&quad);
    ShipTrackVertex vertices[15];
    ShipClipInput clip = {0};
    ShipRenderer renderer = {.gte=&gte,.ot=ot,.clip=&clip,.track_workspace=vertices,.width=319,.height=239};
    const ShipTrackPoint points[] = {{0,0,512},{32,0,512},{0,32,512},{32,32,512}};
    const ShipTrackFace face = {.point={1,3,2,0}};
    const uint8_t bank[504]={0};
    scene.motion.steps=8;
    for (unsigned phase=0; phase<8; ++phase) {
        scene.motion.phase=phase;
        classic_world_camera(&renderer,&scene,0,1);
        renderer.quads=&quad;
        assert(ship_renderer_track(&renderer,points,&face,0,1,0,bank));
        assert(renderer.quads==&quad+1 && quad.x0==160+(int)phase && quad.x1==176+(int)phase);
    }
    SceneRacePlayer *live=&scene.motion.player[0];
    live->view=1; live->camera[0]=-12;
    for (unsigned i=0;i<9;i++) live->camera_rotation[i]=view->rotation[i];
    classic_world_camera(&renderer,&scene,0,1);
    renderer.quads=&quad;
    assert(ship_renderer_track(&renderer,points,&face,0,1,0,bank) && quad.x0==154);
    live->camera_rotation[0]=live->camera_rotation[8]=-4096;
    classic_world_camera(&renderer,&scene,0,1);
    renderer.quads=&quad;
    assert(ship_renderer_track(&renderer,points,&face,0,1,0,bank) && quad.x0==168);
    /* A mirrored material with distinct whole, quarter and sixteenth tiles.
     * Read it through the same link decoder as a displayed race scene. */
    struct {
        SceneField field;
        SceneClassicTrackBank material;
        SceneMesh mesh;
        SceneDraw draw;
        SceneMesh batch_mesh;
        SceneDraw batch;
        SceneClassicFrustum frustum;
        SceneModel model;
        int16_t pairs[2][6];
        SceneClassicInstance ship;
        SceneClassicBasis basis;
        uint8_t primitive[12];
        SceneClassicInstance trail;
        SceneClassicBasis nozzle;
        int16_t trail_pairs[2][6];
        uint8_t trail_primitive[12];
        SceneView view;
    } packet = {
        .field = {.head = {SCENE_FIELD, 0, sizeof(SceneField)}, .serial = 1,
                  .views = 1, .display = {0,0,320,240}, .generation = 1},
        .material.fine = {.head = {SCENE_TRACK_BANK, 0, sizeof(SceneClassicTrackBank)}, .bank = 3},
        .mesh = {.head = {SCENE_MESH, 0, sizeof(SceneMesh)}, .generation = 1, .revision = 1, .id = 1,
                 .xyz = {{0,0,512}, {32,0,512}, {0,32,512}, {32,32,512}}},
        .draw = {.head = {SCENE_TRACK, 0, sizeof(SceneDraw)}, .mesh = 1, .bank = 3,
                 .flags = SCENE_DRAW_TEXTURED, .corners = 4},
        .batch_mesh = {.head = {SCENE_MESH, 0, sizeof(SceneMesh)}, .id = SCENE_MESH_BATCH,
            .generation = 1, .revision = 1, .xyz = {{0,0,4096},{512,0,4096},{0,512,4096}}},
        .batch = {.head = {SCENE_TRACK, 0, sizeof(SceneDraw)}, .mesh = SCENE_MESH_BATCH,
            .corners = 3, .color = {{123,45,67}}},
        .frustum = {.head = {SCENE_CLASSIC_FRUSTUM, 0, sizeof(SceneClassicFrustum)},
            .screen=256,.horizontal=160,.vertical=120,.near=250,.width=319,.height=239,.zsf3=1365,.zsf4=1024},
        .model = {.head={SCENE_CLASSIC_MODEL,0,sizeof(SceneModel)+24},.vertices=3},
        .pairs = {{0,0,0,0,32,0}, {0,32,0,0,0,0}},
        .ship = {.pose={.head={SCENE_CLASSIC_INSTANCE,0,sizeof(SceneClassicInstance)+sizeof(SceneClassicBasis)+12},
            .owner=SCENE_OWNER_SHIP,.mode=SCENE_MODEL_RESOLVED,.rotation={4096,0,0,0,4096,0,0,0,4096},
            .translation={16,0,512}},.has_world=1,.primitives=1,.tinted=1,.tint=0x824921,.depth_bias=5},
        .basis = {.rotation={4096,0,0,0,4096,0,0,0,4096},.position={0,0,512}},
        .primitive = {1,0,0,0,0,1,2,0,128,128,128,0},
        .trail = {.pose={.head={SCENE_CLASSIC_INSTANCE,0,sizeof(SceneClassicInstance)+sizeof(SceneClassicBasis)+36},
            .owner=SCENE_OWNER_TRAIL,.mesh=UINT32_MAX,.mode=SCENE_MODEL_RESOLVED,
            .rotation={4096,0,0,0,4096,0,0,0,4096},.translation={48,0,512}},
            .has_world=1,.primitives=1,.inline_vertices=3},
        .nozzle = {.rotation={4096,0,0,0,4096,0,0,0,4096},.position={32,0,512}},
        .trail_pairs = {{0,0,0,0,16,0}, {0,16,0,0,0,0}},
        .trail_primitive = {1,0,0,0,0,1,2,0,128,128,128,0},
        .view = *view,
    };
    packet.view.head = (SceneHeader){SCENE_VIEW, 0, sizeof(SceneView)};
    for (unsigned i = 0; i < SCENE_TRACK_COARSE_TILES; ++i) packet.material.coarse[i].clut = 20+i;
    for (unsigned i = 0; i < SCENE_TRACK_TILES; ++i) packet.material.fine.tile[i].clut = 60+i;
    DecodedScene decoded = {0};
    decoded.vram = calloc(SCENE_VRAM_W * SCENE_VRAM_H, sizeof *decoded.vram);
    char error[160];
    assert(scene_read(&decoded, (void *)&packet, sizeof packet, 0, error, sizeof error));
    ClassicCircuit *circuit = classic_circuit_create();
    assert(circuit && classic_circuit_prepare(circuit,&decoded));
    renderer.quads=&quad;
    classic_circuit_strips(circuit,&decoded,0,1,&renderer);
    assert(renderer.quads==&quad+1 && quad.clut==20 && quad.x0==168);
    ShipTriangleWorkspace triangles = {0};
    POLY_F3 triangle = {0};
    renderer.packets = (uint8_t *)&triangle;
    renderer.triangle_workspace = &triangles;
    classic_circuit_batches(circuit,&decoded,0,1,&renderer);
    assert(renderer.packets==(uint8_t *)(&triangle+1) && triangle.r0==123 && triangle.g0==45 &&
           triangle.b0==67 && triangle.x1>triangle.x0 && triangle.y2>triangle.y0);
    decoded.motion.steps=8;
    SceneRacePose *ship=&decoded.motion.opponent[0];
    ship->ship=1;
    ship->origin[2]=ship->position[2]=512;
    ship->rotation[0]=ship->rotation[4]=ship->rotation[8]=4096;
    /* The inline plume starts at hull vertex 1, not the ship pivot. */
    ClassicGlow glow={0};
    POLY_F3 models[2];
    for (unsigned i=0;i<8;++i) {
        decoded.motion.phase=i;
        ship->position[0]=2*i;
        if (i==4) {
            ship->rotation[0]=ship->rotation[4]=0;
            ship->rotation[1]=-4096;
            ship->rotation[3]=4096;
        }
        renderer.packets=(uint8_t *)models;
        classic_models_submit(&decoded,0,1,false,&glow.view[0],&renderer);
        assert(renderer.packets==(uint8_t *)(models+2) && models[0].x0==168+(int)i &&
               models[0].r0==0x21 && models[0].g0==0x49 && models[0].b0==0x82);
        assert(models[0].x1==models[0].x0+(i<4 ? 16 : 0) && models[0].y1==120+(i<4 ? 0 : 16));
        assert(models[1].x0==models[0].x1 && models[1].y0==models[0].y1);
    }
    /* A moving socket and a changing, independently sampled plume. The
     * ribbon already includes ship travel, unlike the retained flare. */
    DecodedEffect pal[60]={0}, step[4]={0};
    for (unsigned i=0;i<4;++i)
        pal[i].draw=(SceneEffect){.kind=SCENE_EFFECT_FAN,.corners=3,.motion_key=SCENE_EFFECT_KEY_EXHAUST+i,
            .sprite={.anchor={48,0,512},.offset={{0,0},{8,8},{16,-16}}},.color={{200,100,50}}};
    decoded.effects=pal;
    decoded.views[0].effects_end=60;
    decoded.views[0].view.classic_flares=1 | (1u<<3);
    for (unsigned i=0;i<4;++i) {
        pal[8+i]=pal[i];
        pal[8+i].draw.motion_key+=3*SCENE_EXHAUST_LAYERS<<20;
    }
    for (unsigned i=0;i<24;++i) {
        pal[12+i]=pal[0];
        pal[12+i].draw.motion_key=SCENE_EFFECT_KEY_EXHAUST | ((SCENE_EXHAUST_INNER+i/8)<<20) | (i%8);
        pal[36+i].draw=(SceneEffect){.kind=SCENE_EFFECT_POLY,.corners=3,
            .motion_key=SCENE_EFFECT_KEY_EXHAUST | (SCENE_EXHAUST_CORE<<20) | i,
            .xyz={{48,0,512},{64,0,512},{48,16,512}},.color={{254,254,254},{128,64,0},{128,64,0}}};
    }
    SceneRacePose *ai=&decoded.motion.opponent[3];
    ai->ship=4;
    ai->rotation[0]=ai->rotation[4]=ai->rotation[8]=4096;
    decoded.step_effects=step;
    decoded.step_end[0]=4;
    ship->rotation[0]=ship->rotation[4]=4096;
    ship->rotation[1]=ship->rotation[3]=0;
    for (unsigned phase=0;phase<8;++phase) {
        decoded.step_phase=decoded.motion.phase=phase;
        ship->position[0]=2*phase;
        DecodedEffect *faces=phase ? step : pal+4;
        for (unsigned f=0;f<4;++f) {
            SceneEffect *face=&faces[f].draw;
            face->motion_key=SCENE_EFFECT_KEY_EXHAUST | (SCENE_EXHAUST_RIBBON<<20) | f;
            face->space=phase ? 0 : SCENE_EFFECT_STEPPED;
            face->corners=4;
            for (unsigned k=0;k<4;++k) {
                const unsigned vertex=scene_trail_faces[f][k];
                face->xyz[k][0]=48+2*phase+(vertex>=4 ? 32 : 0);
                face->xyz[k][1]=(vertex&2) ? 16 : -16;
                face->xyz[k][2]=512;
                face->color[k][0]=100+phase;
            }
        }
        ai->position[0]=-2*(int)phase;
        struct { POLY_G3 flare[8], halo[24], disc[24]; POLY_F3 hull; POLY_G4 plume[4]; } draw={0};
        renderer.packets=(void *)&draw;
        classic_models_submit(&decoded,0,1,false,&glow.view[0],&renderer);
        for (unsigned i=0;i<4;++i) assert(draw.flare[i].x0==184+(int)phase);
        for (unsigned i=4;i<8;++i) assert(draw.flare[i].x0==184-(int)phase);
        for (unsigned i=0;i<24;++i) {
            assert(draw.halo[i].x0==draw.flare[0].x0 && draw.halo[i].r1==0);
            assert(draw.disc[i].x0==draw.flare[0].x0 && draw.disc[i].x1==192+(int)phase);
            assert(draw.disc[i].r0==254 && draw.disc[i].g2==64);
        }
        assert(draw.plume[0].r0==100+phase);
        assert(draw.plume[0].x0==184+(int)phase || draw.plume[0].x1==184+(int)phase);
    }
    /* Sampling is delayed by one read, even as substeps redraw the same
     * page. The destroyed camera accepts a lower threshold than replay. */
    uint16_t *vram=decoded.vram;
    decoded.views[0].classic.glow_count=1;
    SceneClassicGlow *box=decoded.views[0].classic.glows;
    *box=(SceneClassicGlow){.x=10,.y=1,.width=2,.height=1,.mask=0x7fff,.color={255,128,32}};
    vram[SCENE_VRAM_W+10]=0x4210;
    decoded.held=1;
    classic_glow_sample(&glow,&decoded,1,true);
    assert(!glow.view[0].volume[0]);
    ++decoded.held;
    classic_glow_sample(&glow,&decoded,1,true);
    assert(!glow.view[0].volume[0]);
    box->mask=0x4210;
    ++decoded.held;
    classic_glow_sample(&glow,&decoded,1,true);
    assert(glow.view[0].volume[0]==255);
    vram[SCENE_VRAM_W+10]=0;
    decoded.views[0].effects_first=36;
    decoded.step_end[0]=0;
    for (unsigned phase=0;phase<8;++phase) {
        decoded.step_phase=decoded.motion.phase=phase;
        ship->position[0]=2*phase;
        classic_glow_sample(&glow,&decoded,1,true);
        assert(glow.brightness[0]==63);
        struct { POLY_G3 star[4],halo[24],disc[24]; POLY_F3 hull[2]; } draw={0};
        renderer.packets=(void *)&draw;
        classic_models_submit(&decoded,0,1,false,&glow.view[0],&renderer);
        assert(draw.star[0].r0==254 && draw.halo[0].x0==184+(int)phase);
        assert(draw.disc[0].x0==draw.halo[0].x0 && draw.disc[0].r0==254);
    }
    /* Stock demo: no motion packet. During paced playback the camera
     * turns and the hull travels between PAL endpoints. The recorded
     * star, regenerated halo and core must stay on hull vertex 1. */
    DecodedScene playback=decoded;
    playback.motion=(SceneRaceMotion){0};
    playback.previous=true;
    playback.previous_views[0].view=packet.view;
    SceneView *past=&playback.previous_views[0].view;
    past->position[0]=0;
    past->rotation[0]=past->rotation[4]=0;
    past->rotation[1]=-4096;
    past->rotation[3]=4096;
    SceneInstance prior=packet.ship.pose;
    memcpy(prior.rotation,past->rotation,sizeof prior.rotation);
    prior.translation[0]=0;
    prior.translation[1]=-96;
    playback.previous_poses=&prior;
    playback.pose_end[1]=1;
    playback.views[0].effects_first=0;
    playback.views[0].view.classic_flares=1;
    DecodedEffect previous[52];
    EffectPose keys[52];
    for (unsigned i=0;i<52;++i) {
        previous[i]=pal[i<4 ? i : i+8]; /* skip the ribbon and opponent */
        keys[i]=(EffectPose){previous[i].draw.motion_key,i};
        if (i<28) previous[i].draw.sprite.anchor[0]=-64;
        else for (unsigned j=0;j<3;++j) previous[i].draw.xyz[j][0]-=112;
    }
    playback.previous_effects=keys;
    playback.previous_effect_draws=previous;
    playback.effect_pose_end[1]=52;
    playback.views[0].classic.instances_end=packet.ship.pose.head.bytes;
    for (unsigned i=0;i<=4;++i) {
        struct { POLY_G3 flare[4], fans[24], star[4], halo[24], disc[24]; POLY_F3 hull; } draw;
        renderer.packets=(void *)&draw;
        classic_models_submit(&playback,0,i/4.0,false,&glow.view[0],&renderer);
        assert(renderer.packets==(uint8_t *)(&draw+1));
        assert(draw.flare[0].x0==draw.hull.x1 && draw.flare[0].y0==draw.hull.y1);
        assert(draw.fans[0].x0==draw.hull.x1 && draw.fans[0].y0==draw.hull.y1);
        assert(draw.halo[0].x0==draw.hull.x1 && draw.halo[0].y0==draw.hull.y1);
        assert(draw.disc[0].x0==draw.hull.x1 && draw.disc[0].y0==draw.hull.y1);
        assert(draw.disc[0].x1==draw.hull.x1+2*(int)i);
    }
    /* Half the distance in one PAL interval, irrespective of cadence.
     * Only the last projected nozzle is lit, not the recorded PAL box. */
    for (unsigned steps=2;steps<=8;steps*=2) {
        ClassicGlow timed={0};
        classic_glow_sample(&timed,&decoded,0,false);
        ClassicGlowView *live=&timed.view[0];
        for (unsigned i=1;i<=steps;++i) {
            live->visible=1;
            live->center[0][0]=100+i;
            live->center[0][1]=260;
            vram[260*SCENE_VRAM_W+100+i]=0x4210;
            classic_glow_sample(&timed,&decoded,(double)i/steps,false);
            vram[260*SCENE_VRAM_W+100+i]=0;
            const double level=live->brightness[0];
            classic_glow_sample(&timed,&decoded,(double)i/steps,false);
            assert(live->brightness[0]==level);
        }
        assert(live->brightness[0]>63.749 && live->brightness[0]<63.751);
        ++decoded.held;
        classic_glow_sample(&timed,&decoded,0.5,false);
        assert(live->brightness[0]>45.07 && live->brightness[0]<45.09);
    }
    decoded.views[0].effects_first=decoded.views[0].classic.glow_count=0;
    decoded.effects=decoded.step_effects=NULL;
    decoded.views[0].effects_end=decoded.step_end[0]=0;
    decoded.views[0].view.classic_flares=decoded.step_phase=0;
    /* Chimney smoke rises in a moving view. Substeps replace, never
     * supplement, the original puff; an empty step removes it. */
    scene.views[0].view.classic_live=1;
    live->camera_rotation[0]=live->camera_rotation[8]=4096;
    scene.effects=pal;
    scene.step_effects=step;
    scene.views[0].effects_end=scene.step_end[0]=1;
    pal[0].draw=(SceneEffect){.kind=SCENE_EFFECT_PIXELS,.corners=4,.motion_key=SCENE_EFFECT_KEY_PARTICLE,
        .sprite={.anchor={16,0,512},.offset={{0,-4},{4,0},{-4,0},{0,4}}},
        .uv={0x1234,0x5678,0x9abc,0xdef0},.clut=42,.tpage=35};
    step[0]=pal[0];
    for (unsigned phase=0;phase<8;++phase) {
        scene.step_phase=scene.motion.phase=phase;
        live->camera[0]=2*phase;
        step[0].draw.sprite.anchor[1]=-2*(int)phase;
        renderer.packets=(void *)&quad;
        classic_models_submit(&scene,0,1,false,&glow.view[0],&renderer);
        assert(renderer.packets==(void *)(&quad+1) && nextPrim(ot+4)==(void *)&quad);
        assert(quad.x0==160+(int)phase && quad.y0==116-(int)phase);
        assert(quad.u0==0x34 && quad.v3==0xde && quad.clut==42 && quad.tpage==35);
    }
    /* Fountain droplets use flat, semi-transparent quads and the event
     * depth scale. Their current step replaces the recorded PAL position. */
    pal[0].draw=(SceneEffect){.kind=SCENE_EFFECT_PIXELS,.corners=4,.motion_key=SCENE_EFFECT_KEY_EVENT,
        .flags=SCENE_DRAW_SEMI,.tpage=32,.color={{24,32,64}},
        .sprite={.anchor={16,0,512},.offset={{-1,-1},{1,-1},{-1,1},{1,1}}}};
    step[0]=pal[0];
    POLY_F4 drop;
    for (unsigned phase=0;phase<8;++phase) {
        scene.step_phase=scene.motion.phase=phase;
        live->camera[0]=2*phase;
        step[0].draw.sprite.anchor[1]=2*phase;
        renderer.packets=(void *)&drop;
        classic_models_submit(&scene,0,1,false,&glow.view[0],&renderer);
        assert(renderer.packets==(void *)(&drop+1) && nextPrim(ot+8)==(void *)&drop);
        assert(drop.code==0x2a && drop.b0==64 && drop.x0==159+(int)phase && drop.y0==119+(int)phase);
    }
    /* The optional sparkle is a one-sample semi-transparent point, not
     * another puff and not a PAL line retained behind the next step. */
    step[0].draw.motion_key=SCENE_EFFECT_KEY_SPARK;
    LINE_F2 point;
    renderer.packets=(void *)&point;
    classic_models_submit(&scene,0,1,false,&glow.view[0],&renderer);
    assert(renderer.packets==(void *)(&point+1) && nextPrim(ot+8)==&point);
    assert(point.code==0x42 && point.r0==255 && point.x0==167 && point.y0==127);
    assert(point.x0==point.x1 && point.y0==point.y1);
    /* Both impact lines sort by the fourth endpoint, even though the first
     * one is twice as far away. Their geometry and fade follow the step. */
    struct { LINE_G2 sparks[2]; LINE_G4 trail; } debris;
    scene.views[0].effects_end=scene.step_end[0]=3;
    pal[0].draw=(SceneEffect){.kind=SCENE_EFFECT_LINE,.corners=2,.motion_key=SCENE_EFFECT_KEY_DEBRIS,
        .xyz={{16,0,1024},{32,0,1024}},.color={{0},{96,64,32}}};
    pal[1].draw=(SceneEffect){.kind=SCENE_EFFECT_LINE,.corners=2,.motion_key=SCENE_EFFECT_KEY_DEBRIS|(1u<<16),
        .xyz={{16,0,512},{32,0,512}},.color={{0},{80,64,48}}};
    pal[2].draw=(SceneEffect){.kind=SCENE_EFFECT_LINE,.corners=4,.motion_key=SCENE_EFFECT_KEY_DEBRIS|(1u<<23),
        .xyz={{16,0,512},{20,8,512},{24,4,512},{28,2,512}},.color={{0},{1,2,3},{4,5,6},{7,8,9}}};
    for (unsigned i=0;i<3;++i) step[i]=pal[i];
    for (unsigned phase=0;phase<8;++phase) {
        scene.step_phase=scene.motion.phase=phase;
        live->camera[0]=2*phase;
        step[0].draw.xyz[1][1]=4*phase;
        step[1].draw.color[1][0]=80-8*phase;
        step[2].draw.xyz[2][1]=4+2*phase;
        renderer.packets=(void *)&debris;
        classic_models_submit(&scene,0,1,false,&glow.view[0],&renderer);
        assert(renderer.packets==(void *)(&debris+1) && nextPrim(ot+13)==&debris.trail);
        assert(nextPrim(&debris.trail)==debris.sparks+1 && nextPrim(debris.sparks+1)==debris.sparks);
        assert(debris.sparks[0].code==0x52 && debris.sparks[0].y1==120+(int)phase);
        assert(debris.sparks[1].x0==160+(int)phase && debris.sparks[1].r1==80-8*phase);
        assert(debris.trail.code==0x5e && debris.trail.y2==122+(int)phase && debris.trail.b3==9);
    }
    scene.step_end[0]=0;
    renderer.packets=(void *)&quad;
    classic_models_submit(&scene,0,1,false,&glow.view[0],&renderer);
    assert(renderer.packets==(void *)&quad);
    /* Flyby: no particles or live ship pose, only the camera advances. */
    SceneClassicShadow grid={.head={SCENE_CLASSIC_SHADOW,0,sizeof grid},.intensity=128,
        .ship=1,.plane={0,0,512},.normal={0,0,4096},.magnitude=4096};
    decoded.views[0].shadows[1]=(SceneShadow){.head={SCENE_SHADOW,0,sizeof(SceneShadow)},
        .center={16,16,540},.across={16,0,0},.aft={0,16,0}};
    decoded.views[0].classic.grids[0]=grid;
    decoded.views[0].classic.grid_count=1;
    decoded.previous=true;
    decoded.previous_views[0]=decoded.views[0];
    decoded.previous_views[0].view.position[0]=0;
    struct { POLY_FT4 tiles[16]; DR_MODE modes[4]; POLY_F3 hull[2]; } projected;
    for (unsigned phase=0;phase<8;++phase) {
        decoded.motion.phase=phase;
        renderer.packets=(void *)&projected;
        classic_models_submit(&decoded,0,1,false,&glow.view[0],&renderer);
        assert(projected.tiles[0].x0==160+(int)phase && projected.tiles[15].x3==176+(int)phase);
    }
    decoded.previous=false;
    /* Fixed eye and center, only the AI hull turns. Measure the edge
     * direction, not translation of the first corner. */
    SceneRacePose *yaw=&decoded.motion.opponent[1];
    yaw->ship=2;
    yaw->floor_normal[1]=4096; /* R's normal must not change the Classic plane. */
    int last_y=-1;
    for (unsigned phase=0;phase<8;++phase) {
        decoded.motion.phase=phase;
        const float angle=phase*0.15f;
        yaw->rotation[0]=yaw->rotation[4]=4096*SDL_cosf(angle);
        yaw->rotation[3]=4096*SDL_sinf(angle);
        yaw->rotation[1]=-yaw->rotation[3];
        renderer.packets=(void *)&projected;
        classic_models_submit(&decoded,0,1,false,&glow.view[0],&renderer);
        const int edge_y=projected.tiles[3].y1-projected.tiles[0].y0;
        assert(edge_y>last_y);
        assert(abs(projected.tiles[0].x0+projected.tiles[15].x3-352)<=1);
        assert(abs(projected.tiles[0].y0+projected.tiles[15].y3-256)<=1);
        last_y=edge_y;
    }
    /* Motion parallel to the face moves the grid. Changing the ship's
     * altitude at the same time must not lift it off the Classic floor. */
    yaw->rotation[0]=yaw->rotation[4]=yaw->rotation[8]=4096;
    yaw->rotation[1]=yaw->rotation[3]=0;
    for (unsigned phase=1;phase<8;++phase) {
        decoded.motion.phase=phase;
        yaw->position[0]=2*phase;
        yaw->position[2]=32*phase;
        renderer.packets=(void *)&projected;
        classic_models_submit(&decoded,0,1,false,&glow.view[0],&renderer);
        assert(projected.tiles[0].x0==168+(int)phase && projected.tiles[0].r0==128);
    }
    decoded.views[0].classic.grid_count=0;
    /* The previous height, not the next PAL height, owns phase zero. */
    ++decoded.held;
    ++decoded.draw_version;
    decoded.previous=true;
    decoded.previous_views[0].view=decoded.views[0].view;
    decoded.track_motion[1]=(DecodedTrackMotion){.serial=decoded.held,.delta_y={32,32,32,32}};
    assert(classic_circuit_prepare(circuit,&decoded));
    for (unsigned i=0;i<8;++i) {
        decoded.motion.phase=i;
        renderer.quads=&quad;
        classic_circuit_strips(circuit,&decoded,0,1,&renderer);
        assert(renderer.quads==&quad+1 && quad.y0==136-2*(int)i && quad.y2==quad.y0+16);
    }
    /* Same PAL anchor, different road section at the last motion sample. */
    struct {
        SceneField field;
        SceneMesh mesh;
        SceneDraw draw;
        SceneClassicFrustum frustum;
        SceneView view;
        SceneRaceMotion motion;
    } turn = {packet.field, packet.mesh, packet.draw, packet.frustum, packet.view, decoded.motion};
    turn.field.serial = decoded.held;
    turn.field.head.flags = SCENE_FIELD_WORLD;
    turn.motion.head = (SceneHeader){SCENE_RACE_MOTION, 0, sizeof turn.motion};
    turn.mesh.id = turn.draw.mesh = 3;
    for (unsigned k = 0; k < 4; ++k) turn.mesh.xyz[k][0] += 64;
    assert(scene_read(&decoded, (void *)&turn, sizeof turn, 0, error, sizeof error));
    assert(classic_circuit_prepare(circuit, &decoded));
    renderer.quads = &quad;
    classic_circuit_strips(circuit, &decoded, 0, 1, &renderer);
    assert(renderer.quads == &quad + 1 && quad.x0 == 200);
    decoded.previous=false;
    classic_circuit_free(circuit);
    ShipTrackPoint compiled[4];
    ShipTrackFace surface;
    static SceneTextureTile materials[SCENE_TRACK_BANKS][21];
    classic_track_materials(&decoded, materials);
    assert(classic_strip_count(decoded.draws, decoded.draw_count) == 1);
    classic_strip_compile(&decoded, decoded.draws, 1, &surface, compiled);
    classic_world_camera(&renderer,&decoded,0,1);
    for (unsigned level = 0; level < 3; ++level) {
        POLY_FT4 patches[16] = {0};
        for (unsigned i = 0; i < 16; ++i) { setPolyFT4(&patches[i]); }
        renderer.quads = patches;
        assert(ship_renderer_track(&renderer,compiled,&surface,0,1,level ? level+1 : 0,(const uint8_t *)materials));
        const unsigned count = 1u << (2*level);
        assert(renderer.quads == patches+count);
        uint32_t tiles = 0;
        for (unsigned i = 0; i < count; ++i) {
            const unsigned tile = patches[i].clut - (level == 2 ? 60 : level == 1 ? 21 : 20);
            assert(tile < count);
            tiles |= 1u << tile;
        }
        assert(tiles == (1u << count)-1);
    }
    /* Consecutive faces share one projected edge. A new visibility strip
     * starts from its own trailing edge even when its index is consecutive. */
    SceneDraw adjacent[] = {packet.draw, packet.draw, packet.draw};
    adjacent[1].mesh = 2;
    adjacent[2].mesh = 5;
    assert(classic_strip_count(adjacent, 3) == 2);
    decoded.meshes[2] = (SceneMesh){.xyz={{32,0,512},{64,0,512},{32,32,512},{64,32,512}}};
    ShipTrackPoint strip_points[6];
    ShipTrackFace strip_faces[2];
    classic_strip_compile(&decoded, adjacent, 2, strip_faces, strip_points);
    POLY_FT4 strip_quads[2] = {0};
    ShipTrackVertex strip_workspace[17];
    renderer.track_workspace = strip_workspace;
    renderer.quads = strip_quads;
    assert(ship_renderer_track(&renderer, strip_points, strip_faces, 0, 2, 0, (const uint8_t *)materials));
    assert(renderer.quads == strip_quads+2 && strip_quads[0].x1 == strip_quads[1].x0 &&
           strip_quads[0].y1 == strip_quads[1].y0 && strip_quads[0].x3 == strip_quads[1].x2 &&
           strip_quads[0].y3 == strip_quads[1].y2 && strip_quads[1].x1 > strip_quads[1].x0);
    /* Submit the actual FT4 packets, then a front-bucket overlay. Both see
     * the mirrored texture page. Neither draw can change the simulation GPU. */
    static uint16_t before[VRAM_W * VRAM_H], after[VRAM_W * VRAM_H];
    static uint8_t rgb[320 * 240 * 3];
    gpu_copy_vram(before);
    for (unsigned i = 0; i < 2; ++i) {
        setPolyFT4(&strip_quads[i]);
        strip_quads[i].r0 = strip_quads[i].g0 = strip_quads[i].b0 = 128;
        strip_quads[i].tpage = 0x108;
    }
    decoded.vram[512] = 31;
    POLY_F4 overlay = {0};
    setPolyF4(&overlay);
    setRGB0(&overlay,0,255,0);
    setXY4(&overlay,170,122,175,122,170,127,175,127);
    ShipOrderingTag head = { .tag = 0xffffff };
    ship_renderer_link(&head,&overlay);
    ship_renderer_link(&head,&strip_quads[0]);
    ship_renderer_link(&head,&strip_quads[1]);
    classic_raster_begin(decoded.vram, COLOUR_DITHER);
    classic_submit_ot(&head);
    classic_raster_rgb(rgb,320*3,0,0,320,240);
    assert(rgb[(123*320+169)*3] == 255 && rgb[(123*320+171)*3+1] == 255);
    gpu_copy_vram(after);
    assert(memcmp(before,after,sizeof before) == 0);
    scene_free(&decoded);
    test_scaled_raster();
    puts("Classic strip: eight distinct substep projections; live eye overrides PAL pair");
}
