.DEFAULT_GOAL := all

# Only the top-level make chooses a default. Recursive builds share its
# jobserver; don't pass a new parallelism flag to the dependency builders.
ifeq ($(MAKELEVEL),0)
ifeq ($(filter -j% --jobserver%,$(MAKEFLAGS)),)
DEFAULT_JOBS := $(shell nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 1)
MAKEFLAGS += -j$(DEFAULT_JOBS)
endif
endif

CC     ?= cc
CFLAGS ?= -O2 -g
# Physics must match on every platform bit for bit. GNU C lets GCC and Clang
# fuse a * b + c into one fused multiply-add where the CPU has one (AArch64
# always does: Switch, Android, Apple silicon, ARM Linux; baseline x86-64
# does not), and that rounds once instead of twice. override keeps the flag
# when CFLAGS comes from the command line; target-specific CFLAGS += still
# add to it, but a plain global CFLAGS += after this line would be ignored.
override CFLAGS += -ffp-contract=off
# Nothing reads errno after a math call, so sqrt and lround can be single
# instructions; both round exactly as the library does.
override CFLAGS += -fno-math-errno
# LTO=1 adds link-time optimisation, which lets the compiler inline the GTE,
# PSY-Z and the many small game helpers across files. For release builds:
# make windows turns it on; on Linux and macOS use make LTO=1 in a clean
# build directory. Tests that wrap functions with -Wl,--wrap can't intercept
# calls that LTO has inlined, so run the checks without it. GCC objects are
# fat, so archives made with plain ar still link.
ifeq ($(LTO),1)
ifneq ($(findstring clang,$(shell $(CC) --version 2>/dev/null)),)
override CFLAGS += -flto
else
override CFLAGS += -flto=auto -ffat-lto-objects
endif
endif
CPPFLAGS += -Iinclude -Ithird_party -MMD -MP
WARN   := -std=c11 -Wall -Wextra
SDL_CFLAGS := $(shell pkg-config --cflags sdl3)
SDL_LIBS   := $(shell pkg-config --libs sdl3)
GLSLC ?= glslc

BUILD ?= build

MUSIC_CODECS ?= 1
ifneq ($(MUSIC_CODECS),0)
ifneq ($(MUSIC_CODECS),1)
$(error MUSIC_CODECS must be 0 or 1)
endif
endif
MUSIC_HAS_SNDFILE := 0
ifeq ($(MUSIC_CODECS),1)
MUSIC_FLAC_SRC := src/dr_flac_impl.c
ifeq ($(strip $(findstring emcc,$(CC))$(findstring mingw32,$(CC))$(findstring aarch64-none-elf,$(CC))$(findstring linux-android,$(CC))),)
MUSIC_SNDFILE ?= $(shell pkg-config --exists sndfile && echo 1 || echo 0)
ifeq ($(MUSIC_SNDFILE),1)
MUSIC_HAS_SNDFILE := 1
SNDFILE_CFLAGS ?= $(shell pkg-config --cflags sndfile)
SNDFILE_LIBS ?= $(shell pkg-config --libs sndfile)
MUSIC_DECODER_CFLAGS := $(SNDFILE_CFLAGS)
MUSIC_DECODER_LIBS := $(SNDFILE_LIBS)
endif
endif
endif
MUSIC_CPPFLAGS := -DSHIP_MUSIC_CODECS=$(MUSIC_CODECS) -DSHIP_MUSIC_SNDFILE=$(MUSIC_HAS_SNDFILE)
MUSIC_CONFIG := $(BUILD)/.music-config

.PHONY: force-music-config
$(MUSIC_CONFIG): force-music-config | $(BUILD)
	@printf '%s\n' '$(MUSIC_CPPFLAGS)' '$(MUSIC_DECODER_CFLAGS)' '$(MUSIC_DECODER_LIBS)' > $@.tmp
	@cmp -s $@.tmp $@ && rm $@.tmp || mv $@.tmp $@

# The window is a 64-bit SDL program; G runs as one of its threads. The
# semantic registry is shared: the window compares with it, E's guest
# extraction reads its field table. The window renders sound effects with
# G's SPU.
SHARED_SRCS  := src/log.c src/semantic_registry.c src/spu.c
WINDOW_SRCS  := src/main.c src/config.c src/host_input.c src/demo.c src/dev.c src/link_pipe.c src/semantic.c src/scene/scene.c src/r/r_gpu.c src/r/r_profile.c src/r/r_world.c src/r/r_track.c src/r/r_models.c src/r/r_trace.c $(SHARED_SRCS)
WINDOW_SRCS += src/cli.c src/shot_png.c src/menu_ink.c src/menu_touch.c src/osd.c
$(BUILD)/cli.o $(BUILD)/video-cli.o: WARN += $(SDL_CFLAGS)
ifneq ($(or $(findstring linux-android,$(CC)),$(findstring emcc,$(CC))),)
WINDOW_SRCS += src/touch_pad.c
endif
ifneq ($(findstring linux-android,$(CC)),)
WINDOW_SRCS += src/android/perf_hint.c
endif
WINDOW_OBJS  := $(WINDOW_SRCS:src/%.c=$(BUILD)/%.o)
CLASSIC_DRAW_OBJS := $(addprefix $(BUILD)/classic/classic_,models.o circuit.o sky.o raster.o)
WINDOW_OBJS += $(BUILD)/classic/classic_present.o $(CLASSIC_DRAW_OBJS)
include src/disc_import.mk

# Desktop relaunches can carry authorization to focus a Wayland window.
ifneq ($(filter %-linux-gnu %-linux-musl,$(shell $(CC) -dumpmachine 2>/dev/null)),)
WAYLAND_PROTOCOLS := $(shell pkg-config --variable=pkgdatadir wayland-protocols)
ACTIVATION_XML := $(WAYLAND_PROTOCOLS)/staging/xdg-activation/xdg-activation-v1.xml
ifneq ($(shell command -v wayland-scanner >/dev/null && pkg-config --exists wayland-client && \
    test -f "$(ACTIVATION_XML)" && echo yes),)
ACTIVATION_HEADER := $(BUILD)/xdg-activation-client.h
ACTIVATION_CODE := $(BUILD)/xdg-activation.c
WINDOW_OBJS += $(BUILD)/xdg-activation.o
ACTIVATION_LIBS := $(shell pkg-config --libs wayland-client)
$(BUILD)/main.o: CPPFLAGS += -DSHIP_WAYLAND_ACTIVATION -I$(BUILD) $(shell pkg-config --cflags wayland-client)
$(BUILD)/main.o: $(ACTIVATION_HEADER)
$(ACTIVATION_HEADER): $(ACTIVATION_XML) | $(BUILD)
	wayland-scanner client-header $< $@
$(ACTIVATION_CODE): $(ACTIVATION_XML) | $(BUILD)
	wayland-scanner private-code $< $@
$(BUILD)/xdg-activation.o: $(ACTIVATION_CODE)
	$(CC) $(CFLAGS) $(shell pkg-config --cflags wayland-client) -c -o $@ $<
endif
endif
# G links the window's copies; they keep G's overflow and aliasing rules.
$(SHARED_SRCS:src/%.c=$(BUILD)/%.o): CFLAGS += -fwrapv -fno-strict-aliasing

# UBSan links C test binaries against libubsan.so, which in turn needs the
# compiler's libstdc++.so.6. Some GCC installations keep that C++ runtime
# outside ld's default indirect-dependency search path, so add its directory.
# Darwin's ld64 does not accept -rpath-link and uses libc++ instead.
ifneq ($(shell uname -s),Darwin)
LIBSTDCXX := $(shell $(CC) -print-file-name=libstdc++.so.6)
ifneq ($(filter /%,$(LIBSTDCXX)),)
LDFLAGS += -Wl,-rpath-link,$(patsubst %/,%,$(dir $(LIBSTDCXX)))
endif
endif

# GNU ld groups archives to resolve cycles. ld64 has no group option, so give
# each archive repeated lazy passes instead of force-loading duplicate members.
ifeq ($(shell uname -s),Darwin)
GROUP_LIBS = $(1) $(1) $(1)
else
GROUP_LIBS = -Wl,--start-group $(1) -Wl,--end-group
endif

# PSY-Z belongs exclusively to G.
include src/psyz/build.mk

# Maintained sources build for G at native width. Imports are explicit staged
# tools, never normal prerequisites.
GAME_HEAP_UNITS := heap_alloc_rear heap_alloc_front heap_init \
    heap_release_block heap_diagnostics
GAME_HEAP_SRCS := $(addprefix src/game/,$(addsuffix .c,$(GAME_HEAP_UNITS)))
GAME_HEAP_SUPPORT := src/game/bios_libc.c src/game/heap_state.c src/game/data/movie_heap_and_front_end_strings.c
GAME_HEAP_OBJS := $(addprefix $(BUILD)/game/,$(addsuffix .o,$(GAME_HEAP_UNITS))) \
    $(BUILD)/game/bios_libc.o $(BUILD)/game/heap_state.o $(BUILD)/game/heap_data.o
GAME_ABI_CFLAGS := -std=gnu11 -Wall -Wextra -Werror=pointer-to-int-cast -Werror=int-to-pointer-cast \
    -fwrapv -fno-strict-aliasing -D__psyz -DPSYZ_RAW_GPU -DPSYZ_RETAIL_LAYOUT -I$(PSYZ)/psyz/include
GAME_CFLAGS := $(GAME_ABI_CFLAGS) -Isrc/game/types -Isrc/game -Isrc/psyz

GAME_LOADER_UNITS := model_loader file_loader file_size file_backend archive archive_open resource_complete resource_lzss
GAME_LOADER_SRCS := $(addprefix src/game/,$(addsuffix .c,$(GAME_LOADER_UNITS))) \
    src/game/display_dither.c
GAME_FRAME_UNITS := frame_state frame_init frame_resize frame_claim frame_submit frame_upload frame_vblank frame_complete frame_enter frame_leave frame_wait frame_barrier frame_mask frame_reset frame_color frame_restore_draw frame_redraw
GAME_FRAME_SRCS := $(addprefix src/game/,$(addsuffix .c,$(GAME_FRAME_UNITS)))
GAME_TEXTURE_UNITS := texture_bank_quarters texture_bank_tiles texture_banks texture_indices hud_resources effect_textures texture_game texture_opaque texture_unpack texture_publish texture_publish_opaque texture_publish_alternate \
    $(GAME_FRAME_UNITS) scene_record
GAME_NATIVE_TRIG_SRCS := src/game/data/rsin_quarter_wave_table.c
# Frame submission and redraw materialize the sky through scene_submit.
GAME_SKY_SRCS := src/game/scene_submit.c src/game/scene_transform.c src/game/scene_transform_scale.c src/game/transform_rotation.c
GAME_TEXTURE_SRCS := $(addprefix src/game/,$(addsuffix .c,$(GAME_TEXTURE_UNITS))) $(GAME_SKY_SRCS) $(GAME_NATIVE_TRIG_SRCS) src/gte.c
GAME_TEXT_RESOURCE_UNITS := language_normalize language_select font_resources
GAME_TEXT_RESOURCE_SRCS := $(addprefix src/game/,$(addsuffix .c,$(GAME_TEXT_RESOURCE_UNITS)))
GAME_CIRCUIT_UNITS := section_raise section_lower section_flatten section_next circuit_mirror_sections circuit_mirror_points circuit_mirror_faces circuit_clear_marks billboards_load billboards_insert circuit_nearest_section circuit_nearest_object circuit_number_routes circuit_points circuit_faces circuit_sections circuit_visibility circuit_triangle_source circuit_triangles circuit_overlap circuit_objects circuit_face_slots circuit_laps circuit_config_load circuit_routes
GAME_CIRCUIT_SRCS := $(addprefix src/game/,$(addsuffix .c,$(GAME_CIRCUIT_UNITS)))
GAME_SCENE_LOAD_UNITS := animation_assets event_data scene_models droid_load $(GAME_TEXT_RESOURCE_UNITS)
GAME_SCENE_LOAD_SRCS := $(addprefix src/game/,$(addsuffix .c,$(GAME_SCENE_LOAD_UNITS)))
include src/game/model_instances.mk
GAME_RECORD_UNITS := winding_swap3 winding_swap4 winding_swap_uv3 winding_swap_uv4 winding_swap_colours4 winding_swap_colours3 object_recolour matrix_copy
GAME_RECORD_SRCS := $(addprefix src/game/,$(addsuffix .c,$(GAME_RECORD_UNITS)))
GAME_RESOURCE_UNITS := scene_resources texture_upload $(GAME_RECORD_UNITS) $(GAME_CIRCUIT_UNITS) $(GAME_SCENE_LOAD_UNITS) $(GAME_TEXTURE_UNITS) $(GAME_LOADER_UNITS)
GAME_RESOURCE_SRCS := $(addprefix src/game/,$(addsuffix .c,$(GAME_RESOURCE_UNITS)))
GAME_RESOURCE_OBJS := $(addprefix $(BUILD)/game/graphics/,$(addsuffix .o,$(GAME_RESOURCE_UNITS)))

GAME_BILLBOARD_SRCS := src/game/billboards_submit.c src/game/billboards_advance.c
GAME_BILLBOARD_OBJS := $(BUILD)/game/graphics/billboards_submit.o $(BUILD)/game/graphics/billboards_advance.o
GAME_GRAPHICS_UNITS := grid_primitives text text_extended scene_submit scene_transform scene_transform_scale backdrop_setup transform_rotation
GAME_GRAPHICS_SRCS := $(addprefix src/game/,$(addsuffix .c,$(GAME_GRAPHICS_UNITS)))
GAME_GRAPHICS_HEADERS := src/game/types/grid_primitive_set.h $(addprefix $(PSYZ)/psyz/include/,psyz/types.h libgpu.h libgte.h) src/game/types/speed_class.h
# text.c records link-menu glyphs into ship_frame_current (frame_state.c).
GAME_GRAPHICS_SUPPORT := src/game/graphics_state.c src/game/scene_record.c src/game/frame_state.c $(GAME_NATIVE_TRIG_SRCS) src/gte.c
GAME_GRAPHICS_OBJS := $(addprefix $(BUILD)/game/graphics/,$(addsuffix .o,$(GAME_GRAPHICS_UNITS))) \
    $(addprefix $(BUILD)/game/graphics/,graphics_state.o scene_record.o frame_state.o rsin_quarter_wave_table.o)
GAME_GRAPHICS_CFLAGS := $(GAME_ABI_CFLAGS) -Isrc/game/types -Isrc/game -Iinclude -Isrc/psyz

RENDERER_TABLES := src/game/data/view_camera_lookup_block.c src/game/data/view_camera_index_block.c
RENDERER_CLIP := src/game/renderer_clip.c
RENDERER_CORE := src/game/renderer.c src/game/model_renderer.c $(RENDERER_CLIP)
RENDERER_NATIVE_OBJS := $(BUILD)/game/renderer/renderer.o $(BUILD)/game/renderer/model_renderer.o $(BUILD)/game/renderer/renderer_clip.o $(BUILD)/game/renderer/gte.o
MATH_CORE := src/game/gte_math.c
MATH_TABLE := src/game/data/square_root_coefficients.c
MATH_CFLAGS := $(GAME_ABI_CFLAGS) -Iinclude -Isrc/game
MATH_NATIVE_OBJS := $(BUILD)/game/math/gte_math.o $(BUILD)/game/math/square_root_coefficients.o \
    $(BUILD)/game/graphics/rsin_quarter_wave_table.o $(BUILD)/game/renderer/gte.o

TEXT_CORE := src/game/text.c
TEXT_HEADERS := src/game/text.h src/game/renderer.h src/game/types/glyph.h src/game/types/quad_texture.h src/game/types/variable_records.h
TEXT_HEADERS += src/game/scene_overlay.h src/game/scene_record.h include/wipe/scene.h
TEXT_EXTENDED_CORE := src/game/text_extended.c

$(BUILD)/game/graphics/text.o $(BUILD)/game/graphics/text_extended.o: $(TEXT_HEADERS)

$(BUILD)/game/check-text: tests/game_text.c $(TEXT_HEADERS) $(BUILD)/game/graphics.a $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(BUILD)/game/graphics.a $(BUILD)/game/psyz.a

$(BUILD)/game/check-text-sanitize: tests/game_text.c $(TEXT_HEADERS) $(TEXT_CORE) $(TEXT_EXTENDED_CORE) src/game/scene_record.c src/game/frame_state.c src/gte.c $(GAME_GRAPHICS_HEADERS) $(BUILD)/game/psyz.a Makefile | $(BUILD)/game
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -fno-omit-frame-pointer -o $@ $< $(TEXT_CORE) $(TEXT_EXTENDED_CORE) src/game/scene_record.c src/game/frame_state.c src/gte.c $(BUILD)/game/psyz.a

check-game-text: $(BUILD)/game/check-text $(BUILD)/game/check-text-sanitize
	$(BUILD)/game/check-text $(BUILD)/game/text-native.bin
	tools/check_capture.sh $(BUILD)/game/text-native.bin text.bin
	$(BUILD)/game/check-text-sanitize $(BUILD)/game/text-sanitize.bin
	tools/check_capture.sh $(BUILD)/game/text-sanitize.bin text.bin

all: $(BUILD)/game/billboards.a $(BUILD)/game/resources.a $(BUILD)/ship3out $(BUILD)/game/heap.a $(BUILD)/game/graphics.a $(BUILD)/game/renderer.a $(BUILD)/game/math.a $(BUILD)/game/events.o $(BUILD)/game/event_data.o

# Keep editor commands synchronized with the real ABI/SDK/overlay recipes.
# The dry-run collector must not recursively collect itself.
ifneq ($(GENERATING_COMPDB),1)
all: compdb
endif
compdb: | $(BUILD)
	python3 tools/compile_commands.py --compiler '$(CC)'

.PHONY: diffs
# Diff the last comparison's captures in the user screenshots directory. Needs Pillow.
diffs:
	python3 tools/desync_diff.py

.PHONY: compdb

$(BUILD)/game/events.o: src/game/events.c src/game/events.h src/game/event_data.h \
    src/game/event_core.h src/game/event_orient.h src/game/event_translate.h \
    src/game/event_retarget.h src/game/event_reroute.h src/game/sound_effects.h \
    src/game/sound_state.h src/game/sound_spatial.h src/game/texture_store.h src/game/asset.h Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

$(BUILD)/game/events.a: $(BUILD)/game/events.o $(BUILD)/game/event_data.o
	rm -f $@
	$(AR) rcs $@ $^

all: $(BUILD)/game/events.a

$(BUILD)/game/event_data.o: src/game/event_data.h

$(BUILD)/game/events.o: src/game/types/event_script.h src/game/types/object_header.h src/game/types/variable_records.h src/game/types/transform_object.h

$(BUILD)/game/math/gte_math.o: $(MATH_CORE) src/game/gte_math.h include/wipe/gte.h Makefile | $(BUILD)/game/math
	$(CC) $(MATH_CFLAGS) $(CFLAGS) -c -o $@ $<

$(BUILD)/game/math/square_root_coefficients.o: $(MATH_TABLE) Makefile | $(BUILD)/game/math
	$(CC) $(MATH_CFLAGS) -Isrc/game/types $(CFLAGS) -c -o $@ $<

$(BUILD)/game/math.a: $(MATH_NATIVE_OBJS)
	$(AR) rcs $@ $^

$(BUILD)/game/check-math: tests/game_math.c src/game/gte_math.h $(BUILD)/game/math.a Makefile
	$(CC) $(MATH_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(BUILD)/game/math.a

$(BUILD)/game/check-math-sanitize: tests/game_math.c src/game/gte_math.h $(MATH_CORE) $(MATH_TABLE) src/game/data/rsin_quarter_wave_table.c src/gte.c Makefile | $(BUILD)/game
	$(CC) $(MATH_CFLAGS) -Isrc/game/types $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -fno-omit-frame-pointer -o $@ $< $(MATH_CORE) $(MATH_TABLE) src/game/data/rsin_quarter_wave_table.c src/gte.c

check-game-math: $(BUILD)/game/check-math $(BUILD)/game/check-math-sanitize
	$(BUILD)/game/check-math $(BUILD)/game/math-native.bin
	tools/check_capture.sh $(BUILD)/game/math-native.bin math.bin
	$(BUILD)/game/check-math-sanitize $(BUILD)/game/math-sanitize.bin
	tools/check_capture.sh $(BUILD)/game/math-sanitize.bin math.bin

$(BUILD)/game/renderer/renderer.o: src/game/renderer.c src/game/renderer.h $(GAME_GRAPHICS_HEADERS) Makefile | $(BUILD)/game/renderer
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) -c -o $@ $<

$(BUILD)/game/renderer/renderer_clip.o: $(RENDERER_CLIP) src/game/renderer.h $(GAME_GRAPHICS_HEADERS) Makefile | $(BUILD)/game/renderer
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) -c -o $@ $<

# The GTE runs for every vertex the renderer transforms, lights or clips;
# -O3 suits its small integer stages. The rest of the game stays at -O2.
$(BUILD)/game/renderer/gte.o: src/gte.c include/wipe/gte.h Makefile | $(BUILD)/game/renderer
	$(CC) $(WARN) $(CPPFLAGS) -fwrapv $(CFLAGS) -O3 -c -o $@ $<

$(BUILD)/game/renderer/model_renderer.o: src/game/model_renderer.c src/game/renderer.h src/game/billboard_shape.h include/wipe/scene.h $(GAME_GRAPHICS_HEADERS) Makefile | $(BUILD)/game/renderer
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) -c -o $@ $<

$(BUILD)/game/renderer.a: $(RENDERER_NATIVE_OBJS)
	$(AR) rcs $@ $^

$(BUILD)/game/check-renderer: tests/game_renderer.c src/game/renderer.h $(RENDERER_TABLES) $(GAME_GRAPHICS_HEADERS) $(BUILD)/game/renderer.a $(BUILD)/game/graphics.a $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(RENDERER_TABLES) $(BUILD)/game/renderer.a $(BUILD)/game/graphics.a $(BUILD)/game/psyz.a

$(BUILD)/game/check-renderer-sanitize: tests/game_renderer.c src/game/renderer.h src/game/billboard_shape.h include/wipe/scene.h $(RENDERER_CORE) $(RENDERER_TABLES) $(GAME_GRAPHICS_HEADERS) src/gte.c src/gpu.c $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -fno-omit-frame-pointer -o $@ $< $(RENDERER_CORE) $(RENDERER_TABLES) src/gte.c src/gpu.c $(BUILD)/game/psyz.a

check-game-renderer: $(BUILD)/game/check-renderer $(BUILD)/game/check-renderer-sanitize
	$(BUILD)/game/check-renderer $(BUILD)/game/renderer-native.bin
	tools/check_capture.sh $(BUILD)/game/renderer-native.bin renderer.bin
	$(BUILD)/game/check-renderer-sanitize $(BUILD)/game/renderer-sanitize.bin
	tools/check_capture.sh $(BUILD)/game/renderer-sanitize.bin renderer.bin

$(BUILD)/game/billboards.a: $(GAME_BILLBOARD_OBJS)
	$(AR) rcs $@ $^

$(GAME_BILLBOARD_OBJS): $(BUILD)/game/graphics/%.o: src/game/%.c src/game/billboards.h src/game/billboard_shape.h src/game/scene_effect.h src/game/scene_record.h include/wipe/scene.h Makefile
	mkdir -p $(dir $@)
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

$(addprefix $(BUILD)/game/graphics/,file_loader.o file_size.o file_backend.o archive.o model_loader.o): src/game/file_io.h src/game/files.h


GAME_RUNTIME_UNITS := gpu_packet_primitives track_path ship_appearance route_marker_build event_clock droid_steer ship_view_proximity face_glow_pulse challenge_start pause_blocked weapon_record_bursts ship_grid_place ship_grid_boost ship_race_construct ship_grid_restart recording_grid_restore recording_restart recording_save progression_awards challenge_reset race_progress_reset view_allocate racers_allocate racer_restart screen_dim screen_fade view_position weapon_callbacks weapon_notifies weapon_idle weapon_idle_launch homing_launch drain_draw homing_steer homing_update wave_spray gate_grid effect_square_points effect_oriented_points effect_glow_box effect_glow_sample effect_expanding_burst effect_spawn_emit effect_spawn_step effect_spawns lock_on_project lock_on_targets transform_camera_rotation byte_swap16 words6_set racer_button_held mode_alternate_set menu_value_set sound_pair_set racer_input_edges racer_mark_active racer_idle_elapsed racer_clear_pressed random_signed bird_record_reset bird_record_reset_disabled random_wide_peek text_map_symbols text_parse_number cd_frame_location record_size byte_swap32 byte_reverse4 effect_copy_xy4 effect_copy_xyz4 matrix_set_translation code_flags_set track_alternate challenge_class challenge_track racer_primary racer_secondary racer_feedback_configure random_next pickup_draw ship_airbrakes ship_start_countdown vector_zero ship_ai_setup ship_ai_hover light_back_color light_color_identity light_matrix_identity scalar_abs random_peek random_offset_peek ship_face_offsets ship_face_edge_forward ship_face_edge_reverse ship_wander_edge ship_avoidance ship_neighbor_forward ship_neighbor_active ship_boost_speed vector_magnitude inverse_angle angle_fold vector_copy ship_models_intersect vector_dot vector_cross vector_delta ship_surface_push weapon_plane_projection ship_active_order racer_reset_flags racers_disabled triangle_angle signed_shift racer_type_zero_mode_zero racer_feedback_reset racer_feedback_request racer_feedback_effect ship_wall_soft racer_type_zero racer_type_zero_mode_one ship_section_nearest ship_section_containing ship_orientation vector_angle race_place race_timing race_points race_records control_map_defaults control_latch control_decode control_hold recording_play recording_play_remote recording_begin control_frame ship_neighbor model_vertex_transform quad_angle face_contains progression_unlock progression_track material_animate frame_state frame_enter frame_leave frame_mask frame_init frame_submit frame_complete frame_vblank frame_claim frame_upload frame_barrier frame_reset frame_resize frame_color frame_restore_draw frame_wait controller_take controller_pad controller_record controller_clock controller_delay controller_publish controller_calibrate text_string text_string_width text_character text_signed text_race_time effect_spawn_init effect_lock_on hud_layout text_number hud_border hud_pulse hud_energy hud_icon_frame hud_icon hud_plate hud_split_border hud_corners_load hud_corners_mirror hud_corners_flip hud_corners_rotate hud_corners_rotate_back hud_route_icon hud_rival_arrow hud_bar_frames hud_race_timer hud_lap_times hud_pickup hud_standing text_extended_string text_extended_integer text_extended_time text_extended_button hud_draw race_result_finish race_result standings_sort standings_list standings_round standings_championship challenge_track_order challenge_craft_order challenge_next_slot challenge_encode records_screen next_course challenge_summary challenge_report pickup_weights pickup_roll pickup_roll_ai weapons_reset track_weapons_reset weapon_type_flag effect_particle_burst kill_credit effect_near_section effect_plane_distance effect_normalize effect_surface_glow effect_shadow_init effect_shadows effect_weather text_semi effect_texture_rect effect_screen_sprite effect_screen_shade effect_flat_quad effect_flat_triangle effect_flat_line effect_debris_init effect_particle_init effect_event_init effect_event_spawn effect_particle_rebuild effect_particle_spawn effect_particle_reset effect_particle_update effect_event_update effect_particle_sequence effect_walk_section effect_hull effect_particles effect_events effect_random effect_rotation effect_debris_update effect_trails effect_debris effect_drawmode effect_backdrop_quads effect_backdrop effect_flare effect_screen_fan effect_axis_fan effect_trail_points effect_gouraud_quad effect_ship_trail effect_texture_quad effect_marker effect_normal effect_face_basis game_camera_matrix game_camera_direction game_visibility game_models record_model_draw record_model_pitch_draw record_model_first_draw gate_hazard_draw racer_clone_stamp_draw racer_clone_animate_draw route_marker_draw route_markers_draw bird_reset bird_turn bird_grid_place bird_choose_target bird_drift bird_signal bird_mode_step bird_steer bird_frame bird_draw bird_place bird_regroup bird_gull_model bird_bbird_model bird_layout bird_gulls bird_bbirds bird_restart bird_init bird_proximity bird_wake bird_update bird_project game_world display_dither display_init racer_projection game_projection camera_tracking_reset camera_start racers_reset racers_init hud_points_init hud_point hud_flash recording_buttons recording_buttons_apply recording_read_buttons recording_read_remote_buttons recording_write_1b recording_write_1a recording_write_19 recording_read_1b recording_read_remote_1b recording_read_1a recording_read_remote_1a recording_read_19 recording_read_remote_19 recording_write track_return
GAME_RUNTIME_UNITS += racer_rumble_step matrix_euler effect_track_glow
GAME_RUNTIME_TABLES := inverse_cosine_angles view_camera_lookup_block view_camera_index_block hud_layout_modes race_hud_labels_and_tables pickup_type_labels check_sound_name format_round_names challenge_result_strings medal_labels challenge_increment_profiles challenge_time_limits cheat_activation_messages ship_class_red ship_class_green ship_class_blue weapon_damage_table speed_increments class_effect_multipliers
GAME_RUNTIME_SRCS := $(addprefix src/game/,$(addsuffix .c,$(GAME_RUNTIME_UNITS))) \
    $(addprefix src/game/data/,$(addsuffix .c,$(GAME_RUNTIME_TABLES)))
GAME_RUNTIME_OBJS := $(addprefix $(BUILD)/game/runtime/,$(addsuffix .o,$(GAME_RUNTIME_UNITS))) \
    $(addprefix $(BUILD)/game/runtime/data/,$(addsuffix .o,$(GAME_RUNTIME_TABLES)))
$(addprefix $(BUILD)/game/runtime/,$(addsuffix .o,$(GAME_RUNTIME_UNITS))): $(BUILD)/game/runtime/%.o: src/game/%.c Makefile
	mkdir -p $(dir $@)
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<
$(addprefix $(BUILD)/game/runtime/data/,$(addsuffix .o,$(GAME_RUNTIME_TABLES))): $(BUILD)/game/runtime/data/%.o: src/game/data/%.c Makefile
	mkdir -p $(dir $@)
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<
$(BUILD)/game/game.a: $(GAME_RUNTIME_OBJS)
	rm -f $@
	$(AR) rcs $@ $^
all: $(BUILD)/game/game.a
-include $(GAME_RUNTIME_OBJS:.o=.d)

$(BUILD)/game/resources.a: $(GAME_RESOURCE_OBJS) $(BUILD)/game/renderer/gte.o
	rm -f $@
	$(AR) rcs $@ $^

$(filter $(BUILD)/game/graphics/%,$(GAME_RESOURCE_OBJS)): $(BUILD)/game/graphics/%.o: src/game/%.c src/game/resources.h src/game/heap.h src/game/graphics.h $(GAME_GRAPHICS_HEADERS) Makefile
	mkdir -p $(dir $@)
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

$(addprefix $(BUILD)/game/graphics/,$(addsuffix .o,$(GAME_GRAPHICS_UNITS))): $(BUILD)/game/graphics/%.o: src/game/%.c src/game/scene_submit.h $(GAME_GRAPHICS_HEADERS) src/game/gpu_packets.h src/game/graphics.h Makefile
	mkdir -p $(dir $@)
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

$(addprefix $(BUILD)/game/graphics/,scene_record.o scene_submit.o circuit_triangles.o section_raise.o section_lower.o section_flatten.o): src/game/scene_record.h include/wipe/scene.h

$(BUILD)/game/graphics/graphics_state.o: $(BUILD)/game/graphics/%.o: src/game/%.c $(GAME_GRAPHICS_HEADERS) src/game/gpu_packets.h src/game/graphics.h Makefile | $(BUILD)/game/graphics
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<
-include $(GAME_BILLBOARD_OBJS:.o=.d) $(GAME_RESOURCE_OBJS:.o=.d) $(GAME_GRAPHICS_OBJS:.o=.d)

$(BUILD)/game/graphics/rsin_quarter_wave_table.o: src/game/data/rsin_quarter_wave_table.c Makefile | $(BUILD)/game/graphics
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) -c -o $@ $<

$(BUILD)/game/graphics.a: $(GAME_GRAPHICS_OBJS) $(BUILD)/game/renderer/gte.o
	rm -f $@
	$(AR) rcs $@ $^

$(BUILD)/game/check-graphics: tests/game_graphics.c $(GAME_GRAPHICS_HEADERS) src/game/graphics.h $(BUILD)/game/graphics.a $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -Wl,--wrap=gpu_gp0_list -o $@ $< $(BUILD)/game/graphics.a $(BUILD)/game/psyz.a

$(BUILD)/game/check-graphics-sanitize: tests/game_graphics.c $(GAME_GRAPHICS_SRCS) $(GAME_GRAPHICS_SUPPORT) $(GAME_GRAPHICS_HEADERS) src/game/gpu_packets.h src/game/graphics.h $(BUILD)/game/psyz.a Makefile | $(BUILD)/game
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -fno-omit-frame-pointer -Wl,--wrap=gpu_gp0_list -o $@ $< $(GAME_GRAPHICS_SRCS) $(GAME_GRAPHICS_SUPPORT) $(BUILD)/game/psyz.a

check-game-graphics: $(BUILD)/game/check-graphics $(BUILD)/game/check-graphics-sanitize
	$(BUILD)/game/check-graphics $(BUILD)/game/graphics-native.bin
	$(BUILD)/game/check-graphics-sanitize $(BUILD)/game/graphics-sanitize.bin
	cmp $(BUILD)/game/graphics-native.bin $(BUILD)/game/graphics-sanitize.bin

$(BUILD)/game/%.o: src/game/%.c src/game/types/heap_blk.h $(PSYZ)/psyz/include/psyz/types.h Makefile | $(BUILD)/game
	$(CC) $(GAME_CFLAGS) $(CFLAGS) -c -o $@ $<

$(BUILD)/game/heap_state.o: src/game/heap_state.c src/game/heap.h src/game/types/heap_blk.h Makefile | $(BUILD)/game
	$(CC) $(GAME_CFLAGS) $(CFLAGS) -c -o $@ $<

$(BUILD)/game/heap_data.o: src/game/data/movie_heap_and_front_end_strings.c $(PSYZ)/psyz/include/psyz/types.h Makefile | $(BUILD)/game
	$(CC) $(GAME_CFLAGS) $(CFLAGS) -c -o $@ $<

$(BUILD)/game/heap.a: $(GAME_HEAP_OBJS)
	$(AR) rcs $@ $^

$(BUILD)/game/check-heap: tests/game_heap.c src/game/heap.h src/game/types/heap_blk.h $(BUILD)/game/heap.a Makefile | $(BUILD)/game
	$(CC) $(GAME_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc/game -o $@ $< $(BUILD)/game/heap.a

$(BUILD)/game/check-heap-lifecycle: tests/game_heap_lifecycle.c src/game/heap.h src/game/types/heap_blk.h $(BUILD)/game/heap.a $(BUILD)/game/psyz.a Makefile | $(BUILD)/game
	$(CC) $(GAME_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc/game -o $@ $< $(BUILD)/game/heap.a $(BUILD)/game/psyz.a

$(BUILD)/game/check-heap-sanitize: tests/game_heap.c src/game/heap.h src/game/types/heap_blk.h $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(BUILD)/game/psyz.a Makefile | $(BUILD)/game
	$(CC) $(GAME_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc/game -O1 -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -fno-omit-frame-pointer -o $@ $< $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(BUILD)/game/psyz.a

$(BUILD)/game/check-heap-lifecycle-sanitize: tests/game_heap_lifecycle.c src/game/heap.h src/game/types/heap_blk.h $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(BUILD)/game/psyz.a Makefile | $(BUILD)/game
	$(CC) $(GAME_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc/game -O1 -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -fno-omit-frame-pointer -o $@ $< $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(BUILD)/game/psyz.a

game-checks: $(BUILD)/game/check-heap $(BUILD)/game/check-heap-sanitize \
    $(BUILD)/game/check-heap-lifecycle $(BUILD)/game/check-heap-lifecycle-sanitize check-game-graphics check-game-renderer check-game-math check-game-text
	$(BUILD)/game/check-heap
	$(BUILD)/game/check-heap-sanitize
	$(BUILD)/game/check-heap-lifecycle
	$(BUILD)/game/check-heap-lifecycle-sanitize

# game-checks collects every check; this wrapper names the checks
# skipped for missing retail assets last, even when other checks failed.
check-game:
	@rm -rf $(SKIPPED_CHECKS); status=0; $(MAKE) --no-print-directory game-checks || status=$$?; \
	if ls $(SKIPPED_CHECKS)/* >/dev/null 2>&1; then \
	    echo "warning: skipped for missing retail assets: $$(cd $(SKIPPED_CHECKS) && echo *)" >&2; fi; \
	exit $$status

$(BUILD)/check-log: tests/log.c src/log.c include/wipe/log.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(WARN) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^)

check-log: $(BUILD)/check-log tests/log.py
	python3 tests/log.py $(BUILD)/check-log
game-checks: check-log
.PHONY: check-log

# Check guest registry coverage and the semantic comparator.
# Generate the catalogue from the live registry; the storage audit is optional.
SEMANTIC_HEADERS := include/wipe/semantic.h include/wipe/semantic_fields.h include/wipe/semantic_pools.h include/wipe/semantic_guest.h
$(BUILD)/game/check-semantic: tests/semantic.c src/semantic.c src/semantic_registry.c src/log.c src/spu.c include/wipe/log.h $(SEMANTIC_HEADERS) Makefile | $(BUILD)/game
	$(CC) $(WARN) -Iinclude -Ithird_party $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^)

$(BUILD)/semantic-registry.md: $(BUILD)/game/check-semantic
	$< --catalogue > $@

semantic-catalogue semantic-html: $(BUILD)/semantic-registry.md tools/semantic_html.py tools/semantic_html.html
	python3 tools/semantic_html.py --registry $< $(if $(INVENTORY),--inventory "$(INVENTORY)") --output $(BUILD)/semantic-catalogue.html

check-semantic-html: tests/semantic_html.py tools/semantic_html.py tools/semantic_html.html tools/semantic_inventory.py
	python3 tests/semantic_html.py

$(BUILD)/game/check-semantic-guest: tests/semantic_guest.c src/semantic_guest.c src/semantic_registry.c $(SEMANTIC_HEADERS) Makefile | $(BUILD)/game
	$(CC) $(WARN) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^)

check-semantic: $(BUILD)/game/check-semantic $(BUILD)/game/check-semantic-guest check-semantic-html
	$(BUILD)/game/check-semantic
	$(BUILD)/game/check-semantic-guest
game-checks: check-semantic
.PHONY: check-semantic check-semantic-html semantic-catalogue semantic-html

# Resource entrypoints run in G with real heap/GPU dependencies.

$(BUILD)/game/check-scene-resources: tests/game_scene_resources.c src/game/resources.h $(BUILD)/game/resources.a $(BUILD)/game/heap.a $(BUILD)/game/graphics.a $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -Wl,--wrap=gpu_gp0 -o $@ $< $(BUILD)/game/resources.a $(BUILD)/game/heap.a $(BUILD)/game/graphics.a $(BUILD)/game/psyz.a

$(BUILD)/game/check-scene-resources-sanitize: tests/game_scene_resources.c src/game/resources.h src/game/scene_resources.c src/game/texture_upload.c $(GAME_LOADER_SRCS) $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(GAME_GRAPHICS_SRCS) $(GAME_GRAPHICS_SUPPORT) $(GAME_FRAME_SRCS) $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -Wl,--wrap=gpu_gp0 -o $@ $< $(sort src/game/scene_resources.c src/game/texture_upload.c $(GAME_LOADER_SRCS) $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(GAME_GRAPHICS_SRCS) $(GAME_GRAPHICS_SUPPORT) $(GAME_FRAME_SRCS)) $(BUILD)/game/psyz.a

check-game-scene-resources: $(BUILD)/game/check-scene-resources-sanitize $(BUILD)/game/check-scene-resources
	$(BUILD)/game/check-scene-resources $(BUILD)/game/scene-resources-native.bin
	tools/check_capture.sh $(BUILD)/game/scene-resources-native.bin scene-resources.bin
	$(BUILD)/game/check-scene-resources-sanitize $(BUILD)/game/scene-resources-sanitize.bin
	tools/check_capture.sh $(BUILD)/game/scene-resources-sanitize.bin scene-resources.bin

game-checks: check-game-scene-resources
.PHONY: check-game-scene-resources


$(BUILD)/game/check-scene-submit: tests/game_scene_submit.c src/game/scene_submit.h $(BUILD)/game/graphics.a $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -Wl,--wrap=gpu_gp0_list -o $@ $< $(BUILD)/game/graphics.a $(BUILD)/game/psyz.a

$(BUILD)/game/check-scene-submit-sanitize: tests/game_scene_submit.c src/game/scene_submit.h $(GAME_GRAPHICS_SRCS) $(GAME_GRAPHICS_SUPPORT) $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -Wl,--wrap=gpu_gp0_list -o $@ $< $(GAME_GRAPHICS_SRCS) $(GAME_GRAPHICS_SUPPORT) $(BUILD)/game/psyz.a

check-game-scene-submit: $(BUILD)/game/check-scene-submit-sanitize $(BUILD)/game/check-scene-submit
	$(BUILD)/game/check-scene-submit $(BUILD)/game/scene-submit-native.bin
	tools/check_capture.sh $(BUILD)/game/scene-submit-native.bin scene-submit.bin
	$(BUILD)/game/check-scene-submit-sanitize $(BUILD)/game/scene-submit-sanitize.bin
	tools/check_capture.sh $(BUILD)/game/scene-submit-sanitize.bin scene-submit.bin


$(BUILD)/game/check-billboards: tests/game_billboards.c src/game/billboards.h $(BUILD)/game/billboards.a $(BUILD)/game/renderer.a $(BUILD)/game/graphics.a $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -Wl,--wrap=gpu_gp0_list -o $@ $< $(filter %.a,$^)

$(BUILD)/game/check-billboards-sanitize: tests/game_billboards.c src/game/billboards.h $(GAME_BILLBOARD_SRCS) $(RENDERER_CORE) $(GAME_GRAPHICS_SUPPORT) $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -Wl,--wrap=gpu_gp0_list -o $@ $(filter %.c %.a,$^)

check-game-billboards: $(BUILD)/game/check-billboards-sanitize $(BUILD)/game/check-billboards
	$(BUILD)/game/check-billboards $(BUILD)/game/billboards-native.bin
	tools/check_capture.sh $(BUILD)/game/billboards-native.bin billboards.bin
	$(BUILD)/game/check-billboards-sanitize $(BUILD)/game/billboards-sanitize.bin
	tools/check_capture.sh $(BUILD)/game/billboards-sanitize.bin billboards.bin


$(BUILD)/game/check-files: tests/game_files.c src/game/file_io.h src/game/files.h $(BUILD)/game/resources.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(BUILD)/game/resources.a

$(BUILD)/game/check-files-sanitize: tests/game_files.c src/game/file_io.h src/game/files.h src/game/file_loader.c src/game/file_size.c src/game/file_backend.c Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -o $@ $< src/game/file_loader.c src/game/file_size.c src/game/file_backend.c

check-game-files: $(BUILD)/game/check-files-sanitize $(BUILD)/game/check-files
	$(BUILD)/game/check-files $(BUILD)/game/files-native.bin
	tools/check_capture.sh $(BUILD)/game/files-native.bin files.bin
	$(BUILD)/game/check-files-sanitize $(BUILD)/game/files-sanitize.bin
	tools/check_capture.sh $(BUILD)/game/files-sanitize.bin files.bin


$(BUILD)/game/check-scene-models: tests/game_scene_models.c $(BUILD)/game/resources.a $(BUILD)/game/graphics.a $(BUILD)/game/heap.a $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -Wl,--wrap=gpu_gp0 -o $@ $< $(BUILD)/game/resources.a $(BUILD)/game/graphics.a $(BUILD)/game/heap.a $(BUILD)/game/psyz.a $(TEST_ASSETS_LINK)

$(BUILD)/game/check-scene-models-sanitize: tests/game_scene_models.c $(GAME_SCENE_LOAD_SRCS) $(GAME_RECORD_SRCS) $(GAME_TEXTURE_SRCS) src/game/texture_upload.c src/game/graphics_state.c $(GAME_LOADER_SRCS) $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -Wl,--wrap=gpu_gp0 -o $@ $< $(GAME_SCENE_LOAD_SRCS) $(GAME_RECORD_SRCS) $(GAME_TEXTURE_SRCS) src/game/texture_upload.c src/game/graphics_state.c $(GAME_LOADER_SRCS) $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(BUILD)/game/psyz.a $(TEST_ASSETS_LINK)

# Test scene-owner adapters without booting the whole game.
check-game-scene-models: $(BUILD)/game/check-scene-models $(BUILD)/game/check-scene-models-sanitize
	$(call RUN_CAPTURE,$(BUILD)/game/check-scene-models,$(BUILD)/game/scene-models-native.bin,scene-models.bin)
	$(call RUN_CAPTURE,$(BUILD)/game/check-scene-models-sanitize,$(BUILD)/game/scene-models-sanitize.bin,scene-models.bin)
game-checks: check-game-scene-models
.PHONY: check-game-scene-models

GAME_TEST_LIBS := $(addprefix $(BUILD)/game/,game.a model-instances.a resources.a renderer.a graphics.a heap.a math.a psyz.a)
GAME_FIXTURE_LIBS := $(addprefix $(BUILD)/game/,sound-game.a sound-state.a effect-construction.a spu-voice.a)
GAME_SANITIZE_SRCS := src/game/text.c $(TEXT_EXTENDED_CORE) $(MATH_CORE) $(MATH_TABLE) $(GAME_RUNTIME_SRCS) $(GAME_RESOURCE_SRCS) $(RENDERER_CORE) \
    $(GAME_SKY_SRCS) src/game/grid_primitives.c src/game/backdrop_setup.c src/game/model_shade_pulse.c src/game/model_texture_stamp.c $(GAME_NATIVE_TRIG_SRCS) src/gte.c src/game/graphics_state.c $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT)
# Sanitizer tests compile all component sources directly (rather than archive
# members). A source shared by two component groups must be linked just once.
GAME_SANITIZE_SRCS := $(sort $(GAME_SANITIZE_SRCS))
$(BUILD)/game/check-racer-construction: tests/game_racer_construction.c $(GAME_TEST_LIBS) Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< -Wl,--start-group $(GAME_TEST_LIBS) -Wl,--end-group $(TEST_ASSETS_LINK)
RACER_SANITIZE_LIBS := $(GAME_FIXTURE_LIBS) $(BUILD)/game/model-instances.a $(BUILD)/game/psyz.a
$(BUILD)/game/check-racer-construction-sanitize: tests/game_racer_construction.c $(GAME_SANITIZE_SRCS) $(RACER_SANITIZE_LIBS) src/spu.c Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -o $@ $< $(GAME_SANITIZE_SRCS) src/spu.c $(call GROUP_LIBS,$(RACER_SANITIZE_LIBS)) $(TEST_ASSETS_LINK) -lm
check-game-racer-construction: $(BUILD)/game/check-racer-construction $(BUILD)/game/check-racer-construction-sanitize
	$(call RUN_CAPTURE,$(BUILD)/game/check-racer-construction,$(BUILD)/game/racer-construction-native.bin,racer-construction.bin)
	$(call RUN_CAPTURE,$(BUILD)/game/check-racer-construction-sanitize,$(BUILD)/game/racer-construction-sanitize.bin,racer-construction.bin)
game-checks: check-game-racer-construction
.PHONY: check-game-racer-construction

$(BUILD)/game/check-ship-construction: tests/game_ship_construction.c src/game/ship_construction.h src/game/recording_restart.h $(GAME_TEST_LIBS) Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< -Wl,--start-group $(GAME_TEST_LIBS) -Wl,--end-group $(TEST_ASSETS_LINK)
$(BUILD)/game/check-ship-construction-sanitize: tests/game_ship_construction.c src/game/ship_construction.h src/game/recording_restart.h $(GAME_SANITIZE_SRCS) $(RACER_SANITIZE_LIBS) src/spu.c Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -o $@ $< $(GAME_SANITIZE_SRCS) src/spu.c $(call GROUP_LIBS,$(RACER_SANITIZE_LIBS)) $(TEST_ASSETS_LINK) -lm
check-game-ship-construction: $(BUILD)/game/check-ship-construction $(BUILD)/game/check-ship-construction-sanitize
	$(call RUN_CAPTURE,$(BUILD)/game/check-ship-construction,$(BUILD)/game/ship-construction-native.bin,ship-construction.bin)
	$(call RUN_CAPTURE,$(BUILD)/game/check-ship-construction-sanitize,$(BUILD)/game/ship-construction-sanitize.bin,ship-construction.bin)
game-checks: check-game-ship-construction
.PHONY: check-game-ship-construction

SHIP_PHYSICS_LIBS := $(GAME_TEST_LIBS) $(GAME_FIXTURE_LIBS) $(BUILD)/game/sound-reverb.a $(BUILD)/game/camera.a
$(BUILD)/game/check-ship-physics: tests/game_ship_physics.c $(SHIP_PHYSICS_LIBS) src/spu.c Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< src/spu.c $(call GROUP_LIBS,$(SHIP_PHYSICS_LIBS)) -lm

.PHONY: check-ship-collisions
check-ship-collisions: $(BUILD)/game/check-ship-physics $(BUILD)/game/check-ship-collisions
	$(BUILD)/game/check-ship-physics
	$(BUILD)/game/check-ship-collisions
game-checks: check-ship-collisions

RACE_RESOURCE_LIBS := $(GAME_TEST_LIBS) $(BUILD)/game/billboards.a
$(BUILD)/game/check-race-resources: tests/game_race_resources.c $(RACE_RESOURCE_LIBS) Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -Wl,--wrap=gpu_gp0 -o $@ $< -Wl,--start-group $(RACE_RESOURCE_LIBS) -Wl,--end-group $(TEST_ASSETS_LINK) -lm
RACE_RESOURCE_SANITIZE_SRCS := $(GAME_SANITIZE_SRCS) $(GAME_BILLBOARD_SRCS)
RACE_RESOURCE_SANITIZE_LIBS := $(GAME_FIXTURE_LIBS) $(BUILD)/game/model-instances.a $(BUILD)/game/psyz.a
$(BUILD)/game/check-race-resources-sanitize: tests/game_race_resources.c $(RACE_RESOURCE_SANITIZE_SRCS) $(RACE_RESOURCE_SANITIZE_LIBS) src/spu.c Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -Wl,--wrap=gpu_gp0 -o $@ $< $(RACE_RESOURCE_SANITIZE_SRCS) src/spu.c $(call GROUP_LIBS,$(RACE_RESOURCE_SANITIZE_LIBS)) $(TEST_ASSETS_LINK) -lm
check-game-race-resources: $(BUILD)/game/check-race-resources $(BUILD)/game/check-race-resources-sanitize
	$(call RUN_ASSET_CHECK,$(BUILD)/game/check-race-resources $(BUILD)/game/race-resources.bin)
	$(call RUN_ASSET_CHECK,$(BUILD)/game/check-race-resources-sanitize $(BUILD)/game/race-resources-sanitize.bin,cmp $(BUILD)/game/race-resources.bin $(BUILD)/game/race-resources-sanitize.bin)
game-checks: check-game-race-resources
.PHONY: check-game-race-resources

$(BUILD)/game/check-effects: tests/game_effects.c $(GAME_TEST_LIBS) Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -Wl,--wrap=gpu_gp0_list -o $@ $< -Wl,--start-group $(GAME_TEST_LIBS) -Wl,--end-group -lm
$(BUILD)/game/check-effects-sanitize: tests/game_effects.c $(GAME_SANITIZE_SRCS) $(RACER_SANITIZE_LIBS) src/spu.c Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -Wl,--wrap=gpu_gp0_list -o $@ $< $(GAME_SANITIZE_SRCS) src/spu.c $(call GROUP_LIBS,$(RACER_SANITIZE_LIBS)) -lm
check-game-effects: $(BUILD)/game/check-effects-sanitize $(BUILD)/game/check-effects
	$(BUILD)/game/check-effects $(BUILD)/game/effects-native.bin
	tools/check_capture.sh $(BUILD)/game/effects-native.bin effects.bin
	$(BUILD)/game/check-effects-sanitize $(BUILD)/game/effects-sanitize.bin
	tools/check_capture.sh $(BUILD)/game/effects-sanitize.bin effects.bin
game-checks: check-game-effects
.PHONY: check-game-effects

$(BUILD)/game/check-effect-lifecycle: tests/game_effect_lifecycle.c src/game/effects.h src/game/race_rules.h src/game/types/particle_pool.h $(GAME_TEST_LIBS) Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< -Wl,--start-group $(GAME_TEST_LIBS) -Wl,--end-group
$(BUILD)/game/check-effect-lifecycle-sanitize: tests/game_effect_lifecycle.c src/game/effects.h src/game/race_rules.h src/game/types/particle_pool.h $(GAME_SANITIZE_SRCS) $(RACER_SANITIZE_LIBS) src/spu.c Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -o $@ $< $(GAME_SANITIZE_SRCS) src/spu.c $(call GROUP_LIBS,$(RACER_SANITIZE_LIBS)) -lm
check-game-effect-lifecycle: $(BUILD)/game/check-effect-lifecycle $(BUILD)/game/check-effect-lifecycle-sanitize
	$(BUILD)/game/check-effect-lifecycle $(BUILD)/game/effect-lifecycle-native.bin
	$(BUILD)/game/check-effect-lifecycle-sanitize $(BUILD)/game/effect-lifecycle-sanitize.bin
	cmp $(BUILD)/game/effect-lifecycle-native.bin $(BUILD)/game/effect-lifecycle-sanitize.bin
game-checks: check-game-effect-lifecycle
.PHONY: check-game-effect-lifecycle


# Checks find retail disc files through tests/test_assets.h. Exit 77 means the
# executable lacked a disc asset: it warned and ran what it could, its capture
# is never compared, and check-game names the skipped checks last.
# RUN_ASSET_CHECK: $(1) command, $(2) run after a complete run.
# RUN_CAPTURE: $(1) executable, $(2) capture, $(3) recorded name, $(4) mode.
SKIPPED_CHECKS := $(BUILD)/skipped-checks
TEST_ASSETS_LINK := $(BUILD)/config.o $(SDL_LIBS)
RUN_ASSET_CHECK = status=0; SHIP_TEST_CAPTURE=1 $(1) || status=$$?; case $$status in \
    0) rm -f $(SKIPPED_CHECKS)/$@; $(or $(2),:);; \
    77) mkdir -p $(SKIPPED_CHECKS); touch $(SKIPPED_CHECKS)/$@;; *) exit $$status;; esac
RUN_CAPTURE = $(call RUN_ASSET_CHECK,$(1) $(2) $(4),tools/check_capture.sh $(2) $(3))
$(addprefix $(BUILD)/game/check-,$(foreach t,archive circuit models text-resources race-assets race-resources \
    racer-construction scene-models ship-construction texture-store mdec vlc nfe-state game loading-screen,$(t) $(t)-sanitize) game-boot): \
    $(BUILD)/config.o tests/test_assets.h
$(BUILD)/game/check-game: tests/game_runtime.c $(GAME_TEST_LIBS) $(GAME_FIXTURE_LIBS) $(BUILD)/config.o src/spu.c Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -Wl,--wrap=gpu_gp0,--wrap=gpu_gp0_list -o $@ $< $(BUILD)/config.o src/spu.c $(call GROUP_LIBS,$(GAME_TEST_LIBS) $(GAME_FIXTURE_LIBS)) $(SDL_LIBS) -lm
$(BUILD)/game/check-game-sanitize: tests/game_runtime.c $(GAME_SANITIZE_SRCS) $(GAME_FIXTURE_LIBS) $(BUILD)/game/model-instances.a $(BUILD)/game/psyz.a $(BUILD)/config.o src/spu.c Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -fno-omit-frame-pointer -Wl,--wrap=gpu_gp0,--wrap=gpu_gp0_list -o $@ $< $(GAME_SANITIZE_SRCS) $(BUILD)/config.o src/spu.c $(call GROUP_LIBS,$(GAME_FIXTURE_LIBS) $(BUILD)/game/model-instances.a $(BUILD)/game/psyz.a) $(SDL_LIBS) -lm
check-game-runtime: $(BUILD)/game/check-game-sanitize $(BUILD)/game/check-game
	$(call RUN_CAPTURE,$(BUILD)/game/check-game,$(BUILD)/game/game-native.bin,game.bin)
	$(call RUN_CAPTURE,$(BUILD)/game/check-game-sanitize,$(BUILD)/game/game-sanitize.bin,game.bin)
game-checks: check-game-runtime
.PHONY: check-game-runtime

$(BUILD)/game/check-game-sanitize $(BUILD)/game/check-game: tests/game_race_awards.inc tests/weapon_records.h
$(BUILD)/game/check-game-sanitize $(BUILD)/game/check-game: tests/roster_capture.h $(SEMANTIC_HEADERS)
check-game-race-awards: $(BUILD)/game/check-game-sanitize $(BUILD)/game/check-game
	$(BUILD)/game/check-game $(BUILD)/game/race-awards-native.bin awards
	tools/check_capture.sh $(BUILD)/game/race-awards-native.bin race-awards.bin
	$(BUILD)/game/check-game-sanitize $(BUILD)/game/race-awards-sanitize.bin awards
	tools/check_capture.sh $(BUILD)/game/race-awards-sanitize.bin race-awards.bin
game-checks: check-game-race-awards
.PHONY: check-game-race-awards

$(BUILD)/game/check-game-sanitize $(BUILD)/game/check-game: tests/game_markers.inc tests/game_prepare.inc src/game/route_markers.h src/game/ship_appearance.h src/game/track_path.h
check-race-prepare: $(BUILD)/game/check-game-sanitize $(BUILD)/game/check-game
	$(call RUN_CAPTURE,$(BUILD)/game/check-game,$(BUILD)/game/prepare-native.bin,prepare.bin,prepare)
	$(call RUN_CAPTURE,ASAN_OPTIONS=detect_leaks=0 $(BUILD)/game/check-game-sanitize,$(BUILD)/game/prepare-sanitize.bin,prepare.bin,prepare)
game-checks: check-race-prepare
.PHONY: check-race-prepare
check-route-markers: $(BUILD)/game/check-game-sanitize $(BUILD)/game/check-game
	$(call RUN_CAPTURE,$(BUILD)/game/check-game,$(BUILD)/game/markers-native.bin,markers.bin,markers)
	$(call RUN_CAPTURE,$(BUILD)/game/check-game-sanitize,$(BUILD)/game/markers-sanitize.bin,markers.bin,markers)
game-checks: check-route-markers
.PHONY: check-route-markers


$(BUILD)/game/check-circuit: tests/game_circuit.c $(BUILD)/game/resources.a $(BUILD)/game/renderer.a $(BUILD)/game/graphics.a $(BUILD)/game/heap.a $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -Wl,--wrap=gpu_gp0 -o $@ $< $(BUILD)/game/resources.a $(BUILD)/game/renderer.a $(BUILD)/game/graphics.a $(BUILD)/game/heap.a $(BUILD)/game/psyz.a $(TEST_ASSETS_LINK)

$(BUILD)/game/check-circuit-sanitize: tests/game_circuit.c $(GAME_CIRCUIT_SRCS) $(RENDERER_CORE) $(GAME_SCENE_LOAD_SRCS) $(GAME_RECORD_SRCS) $(GAME_TEXTURE_SRCS) src/game/texture_upload.c src/game/graphics_state.c $(GAME_LOADER_SRCS) $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -Wl,--wrap=gpu_gp0 -o $@ $< $(GAME_CIRCUIT_SRCS) $(RENDERER_CORE) $(GAME_SCENE_LOAD_SRCS) $(GAME_RECORD_SRCS) $(GAME_TEXTURE_SRCS) src/game/texture_upload.c src/game/graphics_state.c $(GAME_LOADER_SRCS) $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(BUILD)/game/psyz.a $(TEST_ASSETS_LINK)

check-game-circuit: $(BUILD)/game/check-circuit-sanitize $(BUILD)/game/check-circuit
	$(call RUN_CAPTURE,$(BUILD)/game/check-circuit,$(BUILD)/game/circuit-native.bin,circuit.bin)
	$(call RUN_CAPTURE,$(BUILD)/game/check-circuit-sanitize,$(BUILD)/game/circuit-sanitize.bin,circuit.bin)

game-checks: check-game-circuit
.PHONY: check-game-circuit


$(BUILD)/game/check-text-resources: tests/game_text_resources.c $(BUILD)/game/resources.a $(BUILD)/game/graphics.a $(BUILD)/game/heap.a $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(BUILD)/game/resources.a $(BUILD)/game/graphics.a $(BUILD)/game/heap.a $(BUILD)/game/psyz.a $(TEST_ASSETS_LINK)

$(BUILD)/game/check-text-resources-sanitize: tests/game_text_resources.c $(GAME_SCENE_LOAD_SRCS) $(GAME_RECORD_SRCS) $(GAME_TEXTURE_SRCS) src/game/texture_upload.c src/game/graphics_state.c $(GAME_LOADER_SRCS) $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -o $@ $< $(GAME_SCENE_LOAD_SRCS) $(GAME_RECORD_SRCS) $(GAME_TEXTURE_SRCS) src/game/texture_upload.c src/game/graphics_state.c $(GAME_LOADER_SRCS) $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(BUILD)/game/psyz.a $(TEST_ASSETS_LINK)

check-game-text-resources: $(BUILD)/game/check-text-resources-sanitize $(BUILD)/game/check-text-resources
	$(call RUN_CAPTURE,$(BUILD)/game/check-text-resources,$(BUILD)/game/text-resources-native.bin,text-resources.bin)
	$(call RUN_CAPTURE,$(BUILD)/game/check-text-resources-sanitize,$(BUILD)/game/text-resources-sanitize.bin,text-resources.bin)

game-checks: check-game-text-resources
.PHONY: check-game-text-resources


$(BUILD)/game/check-texture-store: tests/game_texture_store.c $(BUILD)/game/resources.a $(BUILD)/game/graphics.a $(BUILD)/game/heap.a $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -Wl,--wrap=gpu_gp0 -o $@ $< $(BUILD)/game/resources.a $(BUILD)/game/graphics.a $(BUILD)/game/heap.a $(BUILD)/game/psyz.a $(TEST_ASSETS_LINK)

$(BUILD)/game/check-texture-store-sanitize: tests/game_texture_store.c $(GAME_TEXTURE_SRCS) src/game/texture_upload.c src/game/graphics_state.c $(GAME_LOADER_SRCS) $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -Wl,--wrap=gpu_gp0 -o $@ $< $(GAME_TEXTURE_SRCS) src/game/texture_upload.c src/game/graphics_state.c $(GAME_LOADER_SRCS) $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(BUILD)/game/psyz.a $(TEST_ASSETS_LINK)

check-game-texture-store: $(BUILD)/game/check-texture-store-sanitize $(BUILD)/game/check-texture-store
	$(call RUN_CAPTURE,$(BUILD)/game/check-texture-store,$(BUILD)/game/texture-store-native.bin,texture-store.bin)
	$(call RUN_CAPTURE,$(BUILD)/game/check-texture-store-sanitize,$(BUILD)/game/texture-store-sanitize.bin,texture-store.bin)

game-checks: check-game-texture-store
.PHONY: check-game-texture-store


$(BUILD)/game/check-resource-runtime: tests/game_resource_runtime.c src/game/display_dither.c $(BUILD)/game/resources.a $(BUILD)/game/heap.a $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< src/game/display_dither.c $(BUILD)/game/resources.a $(BUILD)/game/heap.a $(BUILD)/game/psyz.a

$(BUILD)/game/check-resource-runtime-sanitize: tests/game_resource_runtime.c $(GAME_LOADER_SRCS) $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -o $@ $< $(GAME_LOADER_SRCS) $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(BUILD)/game/psyz.a

check-game-resource-runtime: $(BUILD)/game/check-resource-runtime-sanitize $(BUILD)/game/check-resource-runtime
	$(BUILD)/game/check-resource-runtime $(BUILD)/game/resource-runtime-native.bin
	tools/check_capture.sh $(BUILD)/game/resource-runtime-native.bin resource-runtime.bin
	$(BUILD)/game/check-resource-runtime-sanitize $(BUILD)/game/resource-runtime-sanitize.bin
	tools/check_capture.sh $(BUILD)/game/resource-runtime-sanitize.bin resource-runtime.bin

game-checks: check-game-resource-runtime
.PHONY: check-game-resource-runtime


$(BUILD)/game/check-archive: tests/game_archive.c src/game/file_io.h src/game/files.h $(BUILD)/game/resources.a $(BUILD)/game/heap.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(BUILD)/game/resources.a $(BUILD)/game/heap.a $(TEST_ASSETS_LINK)

$(BUILD)/game/check-archive-sanitize: tests/game_archive.c src/game/file_io.h src/game/files.h $(GAME_LOADER_SRCS) $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -o $@ $< $(GAME_LOADER_SRCS) $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(BUILD)/game/psyz.a $(TEST_ASSETS_LINK)

check-game-archive: $(BUILD)/game/check-archive-sanitize $(BUILD)/game/check-archive
	$(call RUN_CAPTURE,$(BUILD)/game/check-archive,$(BUILD)/game/archive-native.bin,archive.bin)
	$(call RUN_CAPTURE,$(BUILD)/game/check-archive-sanitize,$(BUILD)/game/archive-sanitize.bin,archive.bin)


$(BUILD)/game/check-models: tests/game_models.c src/game/file_io.h src/game/files.h $(MODEL_INSTANCE_HEADERS) $(GAME_LOADER_SRCS) $(MODEL_INSTANCE_LIBS) $(BUILD)/game/resources.a $(BUILD)/game/heap.a $(BUILD)/game/graphics.a $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(call GROUP_LIBS,$(filter %.a,$^)) $(TEST_ASSETS_LINK)

$(BUILD)/game/check-models-sanitize: tests/game_models.c src/game/file_io.h src/game/files.h $(MODEL_INSTANCE_HEADERS) $(MODEL_INSTANCE_SANITIZE) $(GAME_LOADER_SRCS) $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT) $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -o $@ $(filter %.c %.a,$^) $(TEST_ASSETS_LINK)

check-game-models: $(BUILD)/game/check-models-sanitize $(BUILD)/game/check-models
	$(call RUN_CAPTURE,$(BUILD)/game/check-models,$(BUILD)/game/models-native.bin,models.bin)
	$(call RUN_CAPTURE,$(BUILD)/game/check-models-sanitize,$(BUILD)/game/models-sanitize.bin,models.bin)


RACE_ASSET_LIBS := $(MODEL_INSTANCE_LIBS) $(BUILD)/game/resources.a $(BUILD)/game/graphics.a $(BUILD)/game/heap.a $(BUILD)/game/psyz.a
RACE_ASSET_SANITIZE := $(sort $(GAME_LOADER_SRCS) $(MODEL_INSTANCE_SANITIZE) $(GAME_HEAP_SRCS) $(GAME_HEAP_SUPPORT))
$(BUILD)/game/check-race-assets: tests/game_race_assets.c $(MODEL_INSTANCE_HEADERS) $(RACE_ASSET_LIBS) Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -Wl,--wrap=gpu_gp0 -o $@ $< -Wl,--start-group $(RACE_ASSET_LIBS) -Wl,--end-group $(TEST_ASSETS_LINK)

$(BUILD)/game/check-race-assets-sanitize: tests/game_race_assets.c $(MODEL_INSTANCE_HEADERS) $(RACE_ASSET_SANITIZE) $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -Wl,--wrap=gpu_gp0 -o $@ $< $(RACE_ASSET_SANITIZE) $(BUILD)/game/psyz.a $(TEST_ASSETS_LINK)

check-game-race-assets: $(BUILD)/game/check-race-assets-sanitize $(BUILD)/game/check-race-assets
	$(call RUN_CAPTURE,$(BUILD)/game/check-race-assets,$(BUILD)/game/race-assets-native.bin,race-assets.bin)
	$(call RUN_CAPTURE,$(BUILD)/game/check-race-assets-sanitize,$(BUILD)/game/race-assets-sanitize.bin,race-assets.bin)

.PHONY: check-game-race-assets
game-checks: check-game-scene-submit check-game-billboards check-game-files check-game-archive check-game-models check-game-race-assets
.PHONY: check-game-models
.PHONY: check-game-archive
.PHONY: check-game-files
.PHONY: check-game-scene-submit

$(BUILD)/game/check-counters: tests/counters.c $(BUILD)/game/psyz.a Makefile
	$(CC) $(PSYZ_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(BUILD)/game/psyz.a

$(BUILD)/game/check-counters-sanitize: tests/counters.c $(PSYZ_SOURCES) $(PSYZ_HOST_SOURCES) Makefile
	$(CC) $(PSYZ_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -o $@ $(filter-out Makefile %.mk %.h,$^)

check-counters: $(BUILD)/game/check-counters $(BUILD)/game/check-counters-sanitize
	$(BUILD)/game/check-counters $(BUILD)/game/counters-native.bin
	tools/check_capture.sh $(BUILD)/game/counters-native.bin counters.bin
	$(BUILD)/game/check-counters-sanitize $(BUILD)/game/counters-sanitize.bin
	tools/check_capture.sh $(BUILD)/game/counters-sanitize.bin counters.bin
game-checks: check-counters check-counter-sdk
.PHONY: check-counters check-counter-sdk

$(BUILD)/game/check-counter-sdk: tests/counter_sdk.c $(BUILD)/game/psyz.a Makefile
	$(CC) $(PSYZ_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(BUILD)/game/psyz.a

$(BUILD)/game/check-counter-sdk-sanitize: tests/counter_sdk.c $(PSYZ_SOURCES) $(PSYZ_HOST_SOURCES) Makefile
	$(CC) $(PSYZ_CFLAGS) $(CFLAGS) $(LDFLAGS) -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -o $@ $(filter-out Makefile %.mk %.h,$^)

check-counter-sdk: $(BUILD)/game/check-counter-sdk $(BUILD)/game/check-counter-sdk-sanitize
	$(BUILD)/game/check-counter-sdk $(BUILD)/game/counter-sdk-native.bin
	tools/check_capture.sh $(BUILD)/game/counter-sdk-native.bin counter-sdk.bin
	$(BUILD)/game/check-counter-sdk-sanitize $(BUILD)/game/counter-sdk-sanitize.bin
	tools/check_capture.sh $(BUILD)/game/counter-sdk-sanitize.bin counter-sdk.bin

AUTO_UPDATE ?= 0
ifeq ($(AUTO_UPDATE),1)
ifeq ($(strip $(findstring emcc,$(CC))$(findstring aarch64-none-elf,$(CC))),)
ifeq ($(shell printf '%s\n' '$(RELEASE)' | grep -Ex '[1-9][0-9]{0,9}' | awk '$$1 <= 2147483647'),)
$(error AUTO_UPDATE=1 requires a positive numeric RELEASE)
endif
include src/update/deps.mk
UPDATE_OBJ := $(BUILD)/release-update.o $(BUILD)/release-http.o
$(BUILD)/release-public.h: src/update/public.pem | $(BUILD)
	xxd -i -n ship_public_key $< > $@.tmp && mv $@.tmp $@
$(BUILD)/main.o $(BUILD)/cli.o $(BUILD)/video-cli.o: CPPFLAGS += -DSHIP_RELEASE=$(RELEASE)
$(BUILD)/release-update.o: src/update/release.c src/update/install.h src/update/transport.h $(UPDATE_READY) $(BUILD)/release-public.h $(CHDR_SRC)/unity.c | $(BUILD)
	$(CC) $(WARN) $(CPPFLAGS) $(CFLAGS) $(SDL_CFLAGS) $(UPDATE_CFLAGS) -I$(BUILD) -I$(CHDR_SRC)/deps/miniz-3.1.1 -c -o $@ $<
$(BUILD)/release-http.o: $(UPDATE_HTTP) src/update/transport.h $(UPDATE_READY) | $(BUILD)
	$(CC) $(WARN) $(CPPFLAGS) $(CFLAGS) $(SDL_CFLAGS) $(UPDATE_CFLAGS) $(UPDATE_HTTP_FLAGS) -c -o $@ $<
ifeq ($(findstring linux-android,$(CC))$(filter Darwin,$(shell uname -s)),)
$(BUILD)/deps/chdr.o: CPPFLAGS += -DMINIZ_STDIO
$(BUILD)/check-release-update: tests/release_update.c src/update/release.c src/update/install.h $(BUILD)/release-http.o $(BUILD)/release-public.h $(BUILD)/deps/chdr.o
	$(CC) $(WARN) $(CFLAGS) $(SDL_CFLAGS) $(UPDATE_CFLAGS) -I$(BUILD) -I$(CHDR_SRC)/deps/miniz-3.1.1 -Wl,--wrap=curl_easy_perform -o $@ $< $(filter %.o,$^) $(UPDATE_LIBS) $(SDL_LIBS)
.PHONY: check-release-update
check-release-update: $(BUILD)/check-release-update
	python3 tests/release_update.py $<
endif
endif
else ifneq ($(AUTO_UPDATE),0)
$(error AUTO_UPDATE must be 0 or 1)
endif
.PHONY: force-update-build sign-release
$(BUILD)/.update-release: force-update-build | $(BUILD)
	@printf '%s\n' '$(AUTO_UPDATE):$(RELEASE)' > $@.tmp; cmp -s $@.tmp $@ && rm $@.tmp || mv $@.tmp $@
$(BUILD)/main.o $(BUILD)/cli.o $(BUILD)/video-cli.o $(BUILD)/deps/chdr.o: $(BUILD)/.update-release
UPDATE_SIGN_KEY ?= $(HOME)/.android/ship3out-update-slh-dsa-sha2-256s.pem
sign-release:
	@set -eu; test "$$(basename "$(MANIFEST)")" = SHA512SUMS; tmp=$$(mktemp "$(MANIFEST).sig.XXXXXX"); trap 'rm -f "$$tmp"' EXIT; \
	    openssl pkeyutl -sign -rawin -inkey "$(UPDATE_SIGN_KEY)" -in "$(MANIFEST)" -out "$$tmp"; \
	    openssl pkeyutl -verify -rawin -pubin -inkey src/update/public.pem -in "$(MANIFEST)" -sigfile "$$tmp"; \
	    chmod 644 "$$tmp"; mv "$$tmp" "$(MANIFEST).sig"

$(BUILD)/ship3out: $(UPDATE_OBJ)
$(BUILD)/ship3out: $(WINDOW_OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ $(filter %.o,$^) $(call GROUP_LIBS,$(filter %.a,$^)) $(SDL_LIBS) $(UPDATE_LIBS) $(ACTIVATION_LIBS) $(DISC_FLAC_LIBS) $(MUSIC_DECODER_LIBS) -lm

# SDL exposes no GPU timestamps. The optional Vulkan loader adapter uses only
# public Vulkan entry points; keep it beside the executable for runtime lookup.
# Every desktop build with Vulkan headers gets it; the runtime gate is SDL's
# active GPU backend.
ifeq ($(strip $(findstring emcc,$(CC))$(findstring aarch64-none-elf,$(CC))$(findstring linux-android,$(CC))),)
VULKAN_CFLAGS ?= $(shell pkg-config --cflags vulkan 2>/dev/null) $(if $(VULKAN_SDK),-I"$(VULKAN_SDK)/include")
ifneq ($(shell printf '\043include <vulkan/vulkan.h>\n' | $(CC) $(filter-out -MMD -MP,$(CPPFLAGS)) $(VULKAN_CFLAGS) -E -x c - >/dev/null 2>&1 && echo yes),)
ifneq ($(findstring mingw,$(CC)),)
R_PROFILE_LIBRARY := $(BUILD)/r_vulkan_profile.dll
R_PROFILE_SHARED := -shared
R_PROFILE_DL :=
else ifeq ($(shell uname -s),Darwin)
R_PROFILE_LIBRARY := $(BUILD)/r_vulkan_profile.dylib
R_PROFILE_SHARED := -dynamiclib
R_PROFILE_DL :=
else
R_PROFILE_LIBRARY := $(BUILD)/r_vulkan_profile.so
R_PROFILE_SHARED := -fPIC -shared
R_PROFILE_DL := -ldl
endif
$(BUILD)/ship3out: $(R_PROFILE_LIBRARY)
$(R_PROFILE_LIBRARY): src/r/r_vulkan_profile.c src/r/r_profile_vk.h Makefile | $(BUILD)
	$(CC) $(WARN) $(CPPFLAGS) $(VULKAN_CFLAGS) $(CFLAGS) $(R_PROFILE_SHARED) $(LDFLAGS) -o $@ $< $(R_PROFILE_DL)
# OPAQUE DIAGNOSTIC BEGIN
$(R_PROFILE_LIBRARY): src/r/r_opaque_profile.h
# OPAQUE DIAGNOSTIC END

ifeq ($(findstring mingw,$(CC)),)
.PHONY: check-r-profile
check-r-profile: $(BUILD)/check-r-profile $(R_PROFILE_LIBRARY)
	$(BUILD)/check-r-profile $(R_PROFILE_LIBRARY)

$(BUILD)/check-r-profile: tests/r_vulkan_profile.c src/r/r_profile_vk.h $(BUILD)/r/r_profile.o Makefile | $(BUILD)
	$(CC) $(WARN) $(CPPFLAGS) $(SDL_CFLAGS) $(VULKAN_CFLAGS) -Isrc $(CFLAGS) $(LDFLAGS) -o $@ $< $(BUILD)/r/r_profile.o $(SDL_LIBS) $(R_PROFILE_DL)
endif
endif
endif

.PHONY: check-cli
check-cli: $(BUILD)/ship3out tests/cli.py
	python3 tests/cli.py $(BUILD)/ship3out
game-checks: check-cli

.PHONY: check-controller-input
check-controller-input: $(BUILD)/check-controller-input
	$(BUILD)/check-controller-input

$(BUILD)/check-controller-input: tests/controller_input.c $(BUILD)/host_input.o $(BUILD)/config.o $(BUILD)/demo.o Makefile
	$(CC) $(WARN) $(CPPFLAGS) $(SDL_CFLAGS) -Isrc $(CFLAGS) $(LDFLAGS) -o $@ $(filter-out Makefile,$^) $(SDL_LIBS)

.PHONY: check-touch-pad
check-touch-pad: $(BUILD)/check-touch-pad
	$(BUILD)/check-touch-pad

$(BUILD)/check-touch-pad: tests/touch_pad.c $(BUILD)/touch_pad.o $(BUILD)/menu_touch.o Makefile
	$(CC) $(WARN) $(CPPFLAGS) $(SDL_CFLAGS) -Isrc $(CFLAGS) $(LDFLAGS) -o $@ $(filter-out Makefile,$^) $(SDL_LIBS)

.PHONY: check-demo-actions
check-demo-actions: $(BUILD)/check-demo-actions
	$(BUILD)/check-demo-actions

$(BUILD)/check-demo-actions: tests/demo_actions.c $(BUILD)/demo.o Makefile
	$(CC) $(WARN) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter-out Makefile,$^)

# Full native replay comparisons require an installed game.
.PHONY: check-demo-roundtrip
check-demo-roundtrip: $(BUILD)/ship3out tests/demo_roundtrip.py
	python3 tests/demo_roundtrip.py $(BUILD)/ship3out

.PHONY: check-osd
check-osd: $(BUILD)/check-osd
	$(BUILD)/check-osd

$(BUILD)/check-osd: tests/osd.c $(BUILD)/osd.o Makefile
	$(CC) $(WARN) $(CPPFLAGS) $(SDL_CFLAGS) -Isrc $(CFLAGS) $(LDFLAGS) -o $@ $(filter-out Makefile,$^) $(SDL_LIBS)

.PHONY: check-cpu-profile
check-cpu-profile: $(BUILD)/check-cpu-profile
	$(BUILD)/check-cpu-profile

$(BUILD)/check-cpu-profile: tests/cpu_profile.c src/game/cpu_profile.h include/wipe/link.h Makefile | $(BUILD)
	$(CC) $(WARN) $(CPPFLAGS) -D_POSIX_C_SOURCE=200809L -Isrc $(CFLAGS) $(LDFLAGS) -o $@ $<
game-checks: check-controller-input check-touch-pad check-demo-actions check-osd check-cpu-profile

.PHONY: check-link-pipe
check-link-pipe: $(BUILD)/check-link-pipe
	$(BUILD)/check-link-pipe

$(BUILD)/check-link-pipe: tests/link_pipe.c $(BUILD)/link_pipe.o Makefile
	$(CC) $(WARN) $(CPPFLAGS) -D_POSIX_C_SOURCE=200809L $(SDL_CFLAGS) -Isrc $(CFLAGS) $(LDFLAGS) -o $@ $(filter-out Makefile,$^) $(SDL_LIBS)
game-checks: check-link-pipe

.PHONY: check-classic-camera
check-classic-camera: $(BUILD)/game/check-classic-camera
	$<
game-checks: check-classic-camera

$(BUILD)/classic/classic_raster.o: src/gpu.c src/classic/classic_raster.h include/wipe/gpu.h Makefile | $(BUILD)/classic
	$(CC) $(WARN) $(CPPFLAGS) $(CFLAGS) -DSHIP_CLASSIC_RASTER -fwrapv -fno-strict-aliasing -c -o $@ $<

$(BUILD)/classic/classic_%.o: src/classic/classic_%.c Makefile | $(BUILD)/classic
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(SDL_CFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

$(BUILD)/game/check-classic-camera: tests/classic_camera.c src/classic/classic_camera.h src/classic/classic_track.h src/classic/classic_ot.h src/game/camera_projection.h src/scene/scene_camera.h $(CLASSIC_DRAW_OBJS) $(RENDERER_TABLES) $(BUILD)/game/game.a $(BUILD)/game/graphics.a $(BUILD)/game/renderer.a $(BUILD)/scene/scene.o $(BUILD)/game/psyz.a Makefile
	$(CC) $(GAME_GRAPHICS_CFLAGS) -Isrc/classic $(SDL_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(RENDERER_TABLES) $(filter %.o %.a,$^) $(SDL_LIBS)
$(BUILD)/game/check-classic-camera: $(wildcard tests/classic_*.inc)

.PHONY: check-r-scene
check-r-scene: $(BUILD)/check-r-scene
	$(BUILD)/check-r-scene
game-checks: check-r-scene

$(BUILD)/check-r-scene: tests/r_scene.c $(BUILD)/scene/scene.o Makefile
	$(CC) $(WARN) $(CPPFLAGS) -Isrc $(CFLAGS) $(LDFLAGS) -o $@ $(filter-out Makefile,$^)

# E: the GooseStation libretro core, loaded at run time. It links the same
# semantic extractor and SPU renderer as the window.
E_MACHINE := $(BUILD)/ship3out-machine-e
E_MACHINE_SRCS := src/emulator/e_machine.c src/emulator/e_card.c src/semantic_guest.c src/semantic_registry.c src/spu.c src/log.c
$(E_MACHINE): $(E_MACHINE_SRCS) src/emulator/libretro_min.h src/emulator/e_card.h include/wipe/card_image.h include/wipe/file_replace.h include/wipe/link.h include/wipe/log.h include/wipe/spu.h include/wipe/dev.h $(SEMANTIC_HEADERS) | $(BUILD)
	$(CC) $(WARN) $(CPPFLAGS) $(CFLAGS) -o $@ $(filter %.c,$^) -ldl -lm
all: $(E_MACHINE)

.PHONY: machines
machines: $(E_MACHINE) machine-g

$(BUILD)/main.o $(BUILD)/config.o $(BUILD)/host_input.o $(BUILD)/link_pipe.o $(BUILD)/menu_ink.o $(BUILD)/osd.o $(BUILD)/r/r_gpu.o $(BUILD)/r/r_profile.o $(BUILD)/r/r_world.o $(BUILD)/r/r_track.o $(BUILD)/r/r_models.o $(BUILD)/r/r_trace.o: WARN += $(SDL_CFLAGS)
$(BUILD)/touch_pad.o $(BUILD)/menu_touch.o: WARN += $(SDL_CFLAGS)
$(BUILD)/scene/scene.o: | $(BUILD)/scene
$(BUILD)/r/r_gpu.o $(BUILD)/r/r_profile.o $(BUILD)/r/r_world.o $(BUILD)/r/r_track.o $(BUILD)/r/r_models.o $(BUILD)/r/r_trace.o: | $(BUILD)/r
$(BUILD)/r/r_world.o $(BUILD)/r/r_track.o $(BUILD)/r/r_gpu.o: CPPFLAGS += -I$(BUILD)/r
$(BUILD)/r/r_world.o: $(BUILD)/r/r_world_vert.h $(BUILD)/r/r_world_frag.h $(BUILD)/r/r_track_vert.h \
    $(BUILD)/r/r_track_frag.h $(BUILD)/r/r_model_vert.h $(BUILD)/r/r_model_frag.h
$(BUILD)/r/r_world.o: $(BUILD)/r/r_sky_vert.h $(BUILD)/r/r_sky_frag.h $(BUILD)/r/r_add_vert.h $(BUILD)/r/r_glow.h
$(BUILD)/r/r_track.o: $(BUILD)/r/r_track_indices.h
$(BUILD)/r/r_gpu.o: $(BUILD)/r/r_box_vert.h $(BUILD)/r/r_box_frag.h $(BUILD)/r/r_box_compute.h
R_SHADER_HEADERS := $(addprefix $(BUILD)/r/,r_box_vert.h r_box_frag.h r_box_compute.h r_world_vert.h r_world_frag.h \
    r_track_vert.h r_track_frag.h r_model_vert.h r_model_frag.h r_sky_vert.h r_sky_frag.h r_track_indices.h \
    r_add_vert.h r_glow.h)
# The Switch's late sky takes its depth from the vertex shader (r_world.c).
ifneq ($(findstring aarch64-none-elf,$(CC)),)
R_SHADER_HEADERS += $(addprefix $(BUILD)/r/,r_sky_early_vert.h r_sky_early_frag.h)
$(BUILD)/r/r_world.o: $(BUILD)/r/r_sky_early_vert.h $(BUILD)/r/r_sky_early_frag.h
endif
include src/r/shadercross.mk
include src/r/uam.mk
# Each shader header holds SPIR-V (WGSL on the web) and the SDL_shadercross
# translations named here: msl for macOS's Metal, dxil for Direct3D 12.
ifneq ($(findstring emcc,$(CC)),)
R_SHADER_CROSS ?=
else ifneq ($(findstring aarch64-none-elf,$(CC)),)
R_SHADER_CROSS ?=
else ifneq ($(findstring mingw32,$(CC)),)
R_SHADER_CROSS ?= $(if $(filter ON,$(SHADERCROSS_DXC)),dxil)
else ifeq ($(shell uname -s),Darwin)
R_SHADER_CROSS ?= msl
else
R_SHADER_CROSS ?=
endif
R_SHADER_TOOLS += $(if $(strip $(R_SHADER_CROSS)),$(SHADERCROSS))
R_SHADER_DEFS := $(if $(filter msl,$(R_SHADER_CROSS)),-DR_SHADER_MSL) $(if $(filter dxil,$(R_SHADER_CROSS)),-DR_SHADER_DXIL)
# The objects that select a format rebuild with the headers when the set changes.
R_SHADER_STAMP := $(BUILD)/r/shader-formats
$(BUILD)/main.o $(BUILD)/r/r_gpu.o $(BUILD)/r/r_world.o $(BUILD)/r/r_track.o: CPPFLAGS += $(R_SHADER_DEFS)
$(BUILD)/main.o $(BUILD)/r/r_gpu.o $(BUILD)/r/r_world.o $(BUILD)/r/r_track.o $(R_SHADER_HEADERS): $(R_SHADER_STAMP)
.PHONY: r-shader-formats
$(R_SHADER_STAMP): r-shader-formats | $(BUILD)/r
	@printf '%s\n' '$(strip $(R_SHADER_CROSS))' | cmp -s - $@ || printf '%s\n' '$(strip $(R_SHADER_CROSS))' > $@
$(filter %_vert.h,$(R_SHADER_HEADERS)): R_SHADER_STAGE := vertex
$(filter %_frag.h,$(R_SHADER_HEADERS)): R_SHADER_STAGE := fragment
$(BUILD)/r/r_track_indices.h $(BUILD)/r/r_box_compute.h $(BUILD)/r/r_glow.h: R_SHADER_STAGE := compute
# format (msl or dxil): translate $@.spv, or $@.<format>.spv compiled with
# R_SHADER_FLAGS_<format>, and append it as <name>_<format>.
# DXC's warnings on SPIRV-Cross's HLSL show only when translation fails.
R_SHADER_FLAGS_dxil := -DD3D12
R_SHADER_TRANSLATE = $(if $(R_SHADER_FLAGS_$1),$(GLSLC) -O $(R_SHADER_FLAGS) $(R_SHADER_FLAGS_$1) \
    $(filter %.vert %.frag %.comp,$^) -o $@.$1.spv && ) \
    $(SHADERCROSS) $@$(if $(R_SHADER_FLAGS_$1),.$1).spv -s SPIRV -d $(if $(filter msl,$1),MSL,DXIL) -t $(R_SHADER_STAGE) -o $@.$1 \
    2> $@.log || { cat $@.log; exit 1; }; \
    { printf '_Alignas(4) static const unsigned char %s_$1[] = {\n' '$(basename $(@F))'; xxd -i < $@.$1; printf '};\n'; } >> $@.tmp;
ifneq ($(findstring emcc,$(CC)),)
R_SHADER_FLAGS := -DWEBGPU
R_NAGA := $(BUILD)/deps/naga/dist/node.js
R_SHADER_TOOLS := src/web/shader-header.mjs $(R_NAGA)
R_SHADER_EMBED = node src/web/shader-header.mjs $(R_NAGA) $(basename $(@F)) $@.spv
# Naga's SPIR-V reader negates vertex Y. SDL GPU and WGSL use the same convention.
$(filter %_vert.h,$(R_SHADER_HEADERS)): R_SHADER_FLAGS += -finvert-y
$(R_NAGA):
	mkdir -p $(BUILD)/deps/naga
	npm pack --silent --pack-destination $(BUILD)/deps naga-wasm@30.2.0
	tar -xzf $(BUILD)/deps/naga-wasm-30.2.0.tgz --strip-components=1 -C $(BUILD)/deps/naga
else ifneq ($(findstring aarch64-none-elf,$(CC)),)
# The Switch: DKSH from UAM, the base format, as SDL_GPU_SHADERFORMAT_PRIVATE.
# UAM predefines DEKO3D. Vulkan's gl_VertexIndex is OpenGL's gl_VertexID:
# both count from the draw's first or base vertex.
R_SHADER_TOOLS := $(UAM)
R_SHADER_COMPILE = $(call UAM_COMPILE,$(filter %.vert %.frag %.comp,$^),$(UAM_STAGE_$(R_SHADER_STAGE)),\
    gl_VertexIndex=gl_VertexID $(patsubst -D%,%,$(R_SHADER_FLAGS)),$@.dksh)
R_SHADER_EMBED = { printf '_Alignas(4) static const unsigned char %s[] = {\n' '$(basename $(@F))'; xxd -i < $@.dksh; printf '};\n'; }
else
R_SHADER_EMBED = { printf '_Alignas(4) static const unsigned char %s[] = {\n' '$(basename $(@F))'; xxd -i < $@.spv; printf '};\n'; }
endif
R_SHADER_COMPILE ?= $(GLSLC) -O $(R_SHADER_FLAGS) $(filter %.vert %.frag %.comp,$^) -o $@.spv
$(BUILD)/r/r_box_vert.h: src/r/r_box.vert
$(BUILD)/r/r_box_frag.h: src/r/r_box.frag
$(BUILD)/r/r_box_compute.h: src/r/r_box_compute.comp
$(BUILD)/r/r_glow.h: src/r/r_glow.comp
$(BUILD)/r/r_add_vert.h: src/r/r_world.vert
$(BUILD)/r/r_add_vert.h: R_SHADER_FLAGS += -DADDITIVE_DRAW
$(BUILD)/r/r_world_vert.h: src/r/r_world.vert
$(BUILD)/r/r_world_frag.h: src/r/r_world.frag
$(BUILD)/r/r_track_vert.h: src/r/r_track.vert
$(BUILD)/r/r_track_frag.h: src/r/r_world.frag
$(BUILD)/r/r_track_frag.h: R_SHADER_FLAGS += -DTRACK_SHADOWS
$(BUILD)/r/r_model_vert.h: src/r/r_model.vert
$(BUILD)/r/r_model_frag.h: src/r/r_world.frag
$(BUILD)/r/r_model_frag.h: R_SHADER_FLAGS += -DMODEL_BLEND
$(BUILD)/r/r_sky_vert.h: src/r/r_world.vert
$(BUILD)/r/r_sky_vert.h: R_SHADER_FLAGS += -DSKY_DRAW
$(BUILD)/r/r_sky_frag.h: src/r/r_world.frag
$(BUILD)/r/r_sky_frag.h: R_SHADER_FLAGS += -DSKY_DRAW
$(BUILD)/r/r_sky_early_vert.h: src/r/r_world.vert
$(BUILD)/r/r_sky_early_vert.h: R_SHADER_FLAGS += -DSKY_DRAW -DSKY_EARLY_Z
$(BUILD)/r/r_sky_early_frag.h: src/r/r_world.frag
$(BUILD)/r/r_sky_early_frag.h: R_SHADER_FLAGS += -DSKY_DRAW -DSKY_EARLY_Z
$(BUILD)/r/r_track_indices.h: src/r/r_track_indices.comp
$(R_SHADER_HEADERS): $(R_SHADER_TOOLS) Makefile | $(BUILD)/r
	$(R_SHADER_COMPILE)
	$(R_SHADER_EMBED) > $@.tmp
	$(foreach f,$(R_SHADER_CROSS),$(call R_SHADER_TRANSLATE,$f))
	mv $@.tmp $@

$(BUILD)/%.o: src/%.c | $(BUILD)
	$(CC) $(WARN) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

$(BUILD) $(BUILD)/r $(BUILD)/scene $(BUILD)/classic $(BUILD)/game $(BUILD)/game/graphics $(BUILD)/game/renderer $(BUILD)/game/math:
	mkdir -p $@

# Explicit codec dependencies also cover one-shot sanitizer builds, which do
# not emit the SDK object rules' automatic dependency files.
$(GAME_RESOURCE_OBJS) $(BUILD)/game/renderer/model_renderer.o $(BUILD)/game/renderer/renderer.o \
$(addprefix $(BUILD)/game/,check-heap-sanitize check-heap-lifecycle-sanitize \
check-scene-resources-sanitize check-renderer-sanitize check-billboards-sanitize \
check-archive-sanitize check-models-sanitize): src/game/asset.h

GAME_LOADER_HEADERS := src/game/circuit_resources.h src/game/circuit_ops.h src/game/text_resources.h src/game/scene_models.h src/game/animation_assets.h src/game/model_winding.h src/game/asset.h src/game/types/track_object.h src/game/texture_store.h src/game/hud_resources.h src/game/resource_runtime.h src/psyz/pal.h src/game/model_loader.h src/game/file_io.h src/game/files.h \
    src/game/types/object_header.h src/game/types/variable_records.h src/game/types/transform_object.h src/game/types/quad_texture.h
$(addprefix $(BUILD)/game/,check-circuit check-circuit-sanitize check-text-resources check-text-resources-sanitize check-scene-models check-scene-models-sanitize) \
$(addprefix $(BUILD)/game/graphics/,$(addsuffix .o,$(GAME_CIRCUIT_UNITS))) \
$(addprefix $(BUILD)/game/graphics/,$(addsuffix .o,$(GAME_SCENE_LOAD_UNITS))) \
$(addprefix $(BUILD)/game/graphics/,$(addsuffix .o,$(GAME_RECORD_UNITS))) \
$(addprefix $(BUILD)/game/graphics/,$(addsuffix .o,$(GAME_TEXTURE_UNITS))) \
$(addprefix $(BUILD)/game/,check-texture-store check-texture-store-sanitize) \
$(BUILD)/game/graphics/texture_upload.o \
$(BUILD)/game/graphics/resource_complete.o $(BUILD)/game/graphics/archive.o \
$(addprefix $(BUILD)/game/,check-resource-runtime check-resource-runtime-sanitize) \
$(BUILD)/game/graphics/model_loader.o \
$(addprefix $(BUILD)/game/,check-models check-models-sanitize check-archive-sanitize \
check-scene-resources-sanitize): $(GAME_LOADER_HEADERS)

clean:
	rm -rf $(BUILD)

include src/game/event_core.mk
include src/game/event_translate.mk
include src/game/event_retarget.mk
include src/game/event_reroute.mk
include src/psyz/spu_common.mk
include src/psyz/spu_voice.mk
include src/psyz/cd_stream.mk
include src/psyz/vlc.mk
include src/game/mdec.mk

# The SDK's clock and register access cross spu_platform.c's seams; its
# events, DMA4 completion and critical sections are the G kernel's.
include src/game/sound_init.mk
include src/game/sound_game.mk
include src/game/event_orient.mk
include src/game/backdrop.mk
include src/game/event_lifecycle.mk
include src/game/effect_construction.mk
include src/game/camera_simulation.mk
include src/game/loading_screen.mk
include src/game/game_main.mk
include src/web/build.mk
include src/release_deps.mk
include src/linux/build.mk
include src/linux/armhf.mk
include src/macos/build.mk
include src/windows/build.mk
include src/switch/build.mk
include src/android/build.mk

# Optional Linux recorder. Only this executable wraps SDL and links FFmpeg.
VIDEO_LIBS := libavcodec libavformat libavutil libswscale
$(BUILD)/video-cli.o: src/cli.c | $(BUILD)
	$(CC) $(WARN) $(CPPFLAGS) $(CFLAGS) -DSHIP_VIDEO -c -o $@ src/cli.c
-include $(BUILD)/video-cli.d
$(BUILD)/ship3out-video: src/video.c Makefile $(WINDOW_G_OBJS) $(GAME_MAIN_LIBS) $(filter-out $(BUILD)/cli.o,$(WINDOW_OBJS)) $(BUILD)/video-cli.o $(UPDATE_OBJ) | $(R_PROFILE_LIBRARY)
	$(CC) $(WARN) $(CFLAGS) $(LDFLAGS) -DSHIP_VIDEO -Iinclude $(SDL_CFLAGS) $(shell pkg-config --cflags $(VIDEO_LIBS)) -pthread -o $@ $< \
	    -Wl,--wrap=SDL_GetRenderOutputSize,--wrap=SDL_RenderPresent,--wrap=SDL_OpenAudioDevice,--wrap=SDL_Quit \
	    $(filter %.o,$^) $(call GROUP_LIBS,$(filter %.a,$^)) $(SDL_LIBS) $(UPDATE_LIBS) $(ACTIVATION_LIBS) $(DISC_FLAC_LIBS) $(MUSIC_DECODER_LIBS) $(shell pkg-config --libs $(VIDEO_LIBS)) -lm

.PHONY: all clean check-game game-checks check-game-graphics check-game-renderer check-game-math check-game-text
-include $(WINDOW_OBJS:.o=.d) $(BUILD)/game/events.d

# Synthetic native-width smoke for converted resident helpers.
$(BUILD)/game/check-resident-native: tests/game_resident.c \
    src/game/resident_basics.c src/game/resident_game.c \
    src/game/resident_basics.h src/game/resident_game.h Makefile | $(BUILD)/game
	$(CC) $(GAME_GRAPHICS_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ \
	    tests/game_resident.c src/game/resident_basics.c src/game/resident_game.c
check-game-resident: $(BUILD)/game/check-resident-native
	$(BUILD)/game/check-resident-native
game-checks: check-game-resident
.PHONY: check-game-resident
