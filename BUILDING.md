# Building Ship3out

Run builds from the repository root. Outputs go under `build/`.

## Requirements

**Desktop (Linux, macOS)**

- `make`, a C compiler (`CC`, default `cc`), `pkg-config`, `git`, which fetches libchdr on the first build.
- SDL3 development files (`pkg-config sdl3`) and, by default, FLAC (`pkg-config flac`).
- Optional: libsndfile development files (`pkg-config sndfile`) for extra music formats.
- `glslc` (`GLSLC`) and `xxd`, for shader embedding.
- Vulkan headers, optional. When found, the build adds `r_vulkan_profile`. This is used for better performance metrics in OSD.
- Python 3, for `tests/log.py` and `tools/serve_web.py`.

**Linux AppImage**

Build natively on x86_64 or aarch64. The first build uses `curl` and `sha256sum`
to fetch and verify linuxdeploy, the AppImage runtime and the SDL release.
Packaging does not require FUSE. For distribution, build on the oldest Linux
system you support: the AppImage uses the host's glibc and graphics drivers.

The AppImage bundles that SDL release with `src/sdl3-release.patch`, not the
host's SDL, and builds its programs against it in `build/appimage`. Building it
needs `cmake` and the development packages that SDL's `docs/README-linux.md`
lists, so that its X11, Wayland, PipeWire, PulseAudio and ALSA backends are
included; the build stops and names any that would be missing.

**32-bit ARM Linux (armhf)**

Run `make armhf` on Linux with GNU Make 4.2+, Clang with ARM support, LLD,
`llvm-ar`, CMake, `pkg-config`, `wayland-scanner`, `glslc`, `xxd`, Git, curl,
`sha256sum`, `ar`, `tar`, xz and `patch`. The first build downloads a pinned
Debian Bookworm armhf sysroot under `build/armhf` and builds the patched SDL.
No container, target emulator or system-wide cross toolchain is needed.

The binaries target Debian's armhf baseline: ARMv7-A with VFPv3-D16, no NEON
required. On Debian Bookworm or newer (including 32-bit Raspberry Pi OS on a
Pi 3B) with `libatomic1`, unpack the archive and run
`ship3out-armhf/ship3out --view classic`. Classic and Legacy don't require
Vulkan. The archive includes both workers but no game data.

**Icons**

`src/icon/ship3out.svg` is the source. After changing it, run
`python3 tools/make_icons.py` (needs `rsvg-convert` and Pillow) to regenerate
the committed `.ico`, `.icns`, hicolor PNGs, Android launcher icon, embedded
window icon and favicon.

**Shadercross**

This is required to produce Windows and MacOS builds.
`src/r/shadercross.mk` will fetch SDL_shadercross, SPIRV-Cross, and DXC. 
It needs `curl`, `shasum`, `tar`, `cmake`, a C++ compiler, and host SDL3. 

**Windows (cross-build from Linux)**

I only ever built this in Linux. This should be possible to build using WSL as well, but not tested.
You will need:

- `x86_64-w64-mingw32-gcc` and `x86_64-w64-mingw32-gcc-ar` (`WIN_CC`, `WIN_AR`).
- CMake, which builds SDL3 and FLAC for the target.
- `curl`, `tar`, and `git`: the first build fetches the SDL3 and FLAC release tarballs and libchdr.


**Switch**

- [devkitPro](https://devkitpro.org/) at `$DEVKITPRO` (default `/opt/devkitpro`), with devkitA64
  (`aarch64-none-elf-gcc`), libnx, `nacptool`, `elf2nro`, and portlibs FLAC.
- [`sdl3-nx`](https://github.com/nx-mod/sdl3-nx) at revision `07ea26a3ca7b60bac414823f0f45e8738c61c217`, patched
  with `src/switch/sdl3-nx.patch`.
- CMake, Ninja, Meson (builds `uam`), `git` (fetches `sdl3-nx` and `uam`), `xxd`, `pkg-config`.

**Android**

- Android SDK at `ANDROID_SDK`: `$ANDROID_HOME`, else `$ANDROID_SDK_ROOT`,
  else `/opt/android-sdk`. The SDK provides `apksigner` through its build-tools.
- NDK at `ANDROID_NDK`: `$ANDROID_NDK_HOME`, else the last NDK by name under
  `$ANDROID_SDK/ndk`. The toolchain path is `toolchains/llvm/prebuilt/linux-x86_64`.
- CMake, Ninja, `zip`, and `keytool` from a JDK.
- `curl`, `tar`, and `git`: the first build fetches the SDL3 and FLAC release tarballs and libchdr.

**Browser**

- If `emcmake` isn't on `PATH`, the first web build downloads and activates
  Emscripten 7.0.5 in `build/web/deps/emsdk-7.0.5`. No shell setup is needed.
  To use an existing SDK instead, run `make wasm EMSDK=/path/to/emsdk`.
  `EMCC`, `EMXX`, `EMAR`, and `EMCMAKE` override `emcc`, `em++`, `emar`, and `emcmake`.
- CMake, Node.js, npm, `git`, and `tar`. The build runs `npm pack` for libflacjs 5.6.0 and naga-wasm 30.2.0, then `tar -xzf` on each. `git` fetches SDL and libchdr.
- With music codecs enabled, `curl`, `xz`, and `sha256sum` fetch and verify the pinned FFmpeg source.
- Python 3, for `tools/package_web.py` and `tools/serve_web.py`.
- `openssl`, for `make wasm-serve`: `tools/serve_web.py --self-signed` runs `openssl req`.
- Network access on the first build for dependencies and, if needed, the SDK.

## Targets

| Target | Output | Notes |
|---|---|---|
| `make` | `build/ship3out`, `build/ship3out-machine-e` | Default goal. Builds E on desktop. |
| `make machines` | both machine binaries | Adds the game worker (`build/ship3out-machine-g`). |
| `make appImage` (or `make appimage`) | `build/ship3out-<arch>.AppImage` | Includes both workers, the patched SDL and the Vulkan profiler when built. Game data, emulator core and BIOS are not bundled. |
| `make armhf` | `build/ship3out-linux-armhf.tar.gz` | ARMv7-A, 32-bit hard-float, LTO, static SDL and FLAC. |
| `make app` | `build/Ship3out.app` | macOS only. Bundles both workers, the Vulkan profiler when built, and every non-system dylib, signed ad hoc. Game data, emulator core and BIOS are not bundled. |
| `make windows` | `build/windows/ship3out.exe` | Static, console subsystem. |
| `make switch` | `build/switch/ship3out.nro` | Needs devkitPro. |
| `make android` | `build/android/ship3out.apk` | arm64-v8a only. |
| `make wasm` | `build/web/` | Emscripten build. |
| `make wasm-serve` | serves `build/web` | Runs `wasm` first. |
| `make compdb` | compilation database | Via `tools/compile_commands.py`. |

Variables are overridable on the command line, for example
`make CC=clang GLSLC=/path/to/glslc`. Other useful ones: `VULKAN_SDK`,
`ANDROID_SDK`, `ANDROID_NDK`, `ANDROID_BUILD` (default `build/android`), `ANDROID_KEYSTORE`,
`WIN_BUILD`, `SWITCH_BUILD`, `R_SHADER_CROSS`, `WEB_BIND`, `WEB_TLS`,
`WEB_SERVE_ARGS`.

`LTO=1` adds link-time optimisation. `make windows` and `make switch` always
use it. For a release AppImage or app, build in a clean build directory, for
example `make BUILD=build/release LTO=1 appImage`, so no object built without
it is reused. Run the checks without it: tests that replace functions with
`-Wl,--wrap` can't intercept calls that LTO has inlined.

Startup update checks are compiled out by default. Enable them for a native
build with `AUTO_UPDATE=1 RELEASE=N` (positive numeric version). Linux needs
libcurl and OpenSSL libcrypto 3.5+ with SLH-DSA; the AppImage bundles these.
Windows, macOS and Android use system HTTPS and build pinned static libcrypto
with Perl. Default builds do not need these updater dependencies.

Music extraction defaults to FLAC. Set `MUSIC_CODECS=0` to build without the
optional music codecs and extract to 16-bit PCM WAV instead. WAV playback and
playing directly from CUE/BIN or CHD still work in that build.
Default desktop builds use libsndfile when present for MP3, Ogg Vorbis/Opus and
AIFF; set `MUSIC_SNDFILE=0` to keep only FLAC and WAV without libsndfile.
The browser build enables decoding for MP3, Ogg Vorbis/Opus, AIFF, AAC, ALAC,
WMA, and WebM audio through a trimmed, LGPL-only FFmpeg build. The same
`MUSIC_CODECS=0` switch omits FFmpeg and leaves WAV playback and extraction.
The FFmpeg release and relink recipe are pinned in `src/web/music_av.mk`.

## Process model: emulator (E) and game (G)

`make` builds E as `build/ship3out-machine-e`. E loads a GooseStation
libretro core at run time. This repository does not build that core. Pass it
with `--core FILE` and its BIOS with `--bios`. The BIOS defaults to
`~/.config/goosestation/bios`.

G runs in-process unless `--g-process` is given or E is in the view. E always
runs as a separate process. Run `make machines` to build both workers.
Windows, Android, Switch and web builds run G as a thread without E.

## Comparisons and captures

`--view` selects pictures, not workers. Use `emulator` (`e`) for E. G provides
`legacy` (`l`) framebuffer scanout, `classic` (`c`) and `remastered` (`r`).
List each view once in any order. `--compare auto` checks compatible views:

- `--view l,c` compares each new Classic race picture with Legacy before
  interpolation. A mismatch returns a nonzero status and saves the first pair
  and a difference mask under `screenshots/desync` (override with `--desync-dir`).
- `--view e,l,c` also compares game state between E and G. E sets the clock
  whenever E and Classic are both present, regardless of pane order.
- `--view c,r` shows both renderers. Their scene formats differ, so this
  combination requires desktop process support and a second G worker.

Use `--compare off` to show multiple panes without comparing them. F7 cycles
focus. Replay verification is separate: `--no-verify` skips picture checks
against the recording, not comparisons between panes.

In live comparisons, all views start with the same two memory cards. Only
the first view saves changes to disk: `--view e,c` keeps Emulator saves,
while `--view c,e` keeps Classic saves. Changing focus does not switch writers.
After a successful memory card load, E defaults to Wipeout 3 in Single Race,
just as it does after language selection.

For emulator vs game comparisons, `screenshots/desync` holds the first
frame of each disagreement (`e001-E.ppm`, `e001-G.ppm`, etc.). `index.txt`
lists each episode's race frame and both machine frame numbers. The next
emulator comparison replaces these files. `--compare off` leaves them alone.

```sh
build/ship3out --isolated --headless --view legacy,classic --frames 1100 \
  --screenshot-at 900,1000-1010 --screenshot-dir captures --profile-csv timings.csv
```

`--screenshot-at` takes PAL field numbers and inclusive ranges, saving each
view separately. `--screenshot-dir` also redirects F12. `--screenshot FILE.png`
saves the final frame of the focused view (first view when split).
`--profile-csv` logs timings independently of the overlay. `--headless` hides
the window and silences audio; Remastered still needs graphics support.
Use explicit output paths to keep captures after an isolated session.

Run `make check-game` after changes to the game code. Run `make check-log`
after changes to logging.

## Web build

- `make wasm` writes `build/web`. `make wasm-serve` serves it with
  `tools/serve_web.py --bind 0.0.0.0 --self-signed $(WEB_TLS)`.
- `WEB_TLS` defaults to `~/.config/ship3out/tls`. The self-signed certificate
  is kept there and created if missing.
- Ports: HTTP 8176, HTTPS 8177 (`--port`, `--https-port`).
- The browser needs cross-origin isolation. `tools/serve_web.py` sends
  `Cross-Origin-Opener-Policy: same-origin` and
  `Cross-Origin-Embedder-Policy: require-corp`. `python3 -m http.server` sends
  neither, so it cannot serve the build.
- From another machine, use HTTPS, for example `https://192.168.1.20:8177/`
  (placeholder address). Plain HTTP off the host is not a secure context.

`tools/serve_web.py` options:

- `--bind ADDR` (default `127.0.0.1`), `--port`, `--https-port`.
- `--cert` with `--key`: PEM certificate and key.
- `--self-signed DIR`: HTTPS with a self-signed certificate kept in `DIR`.
- `--web DIR`: the build to serve (default `build/web`).
- `--assets DIR`: a native import directory or an extracted tree.
- `--disc FILE`: a CHD, or a CUE with its BIN files. `--assets` and `--disc`
  are mutually exclusive. `--disc` runs `build/ship3out <dir> --import <disc>`,
  so run `make` first.
