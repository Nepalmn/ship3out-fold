# Ship3out – Galaxy Z Fold edition

An unofficial build of **Ship3out** with extra touch controls for Samsung Galaxy Z Fold phones (tested on a Z Fold 7, SM-F966B, One UI / Android 16).

## Where it comes from

- **Ship3out** is an unofficial reconstruction (decomp) of *WipEout 3 Special Edition* (PS1) for modern platforms, made by hueponik and contributors:
  - Official source and releases: https://codeberg.org/hueponik/ship3out
  - GitHub mirror: https://github.com/KClough/ship3out
- **Source of this build: https://github.com/Nepalmn/ship3out-fold** (branch `fold`).
- This build is based on upstream **v3 + 10 commits** (`defb482`, 16 Dec 2026). All changes are in `ship3out-fold.patch`. Apply it with `git am ship3out-fold.patch` on top of `defb482`.
- It is released under the **ship3out License** (`LICENSE.txt`): non-commercial use only, and the modified source has to be published together with any binary you share.
- **No game data is included.** You need your own disc image of *WipEout 3 Special Edition* (CUE+BIN, CHD or a ZIP with them). The app asks for it on first launch.

## What was changed

All changes only apply to the Android touch controls. Everything else is upstream.

1. **Cover screen as L2 / R2 (air brakes).** With the Fold open, the game starts a *dual-screen* session, the same Android mode the camera's dual preview uses (`androidx.window.extensions` / WindowAreaComponent, rear display presentation). The cover screen stays black but its touch panel keeps working. While racing:
   - touching the half under your left fingers = **L2**, the half under your right fingers = **R2**; both at once works;
   - touches near the edges are ignored (12 % margin), so holding the phone by its frame doesn't brake;
   - a short, soft vibration when a brake starts.
   - If `files/rear_swap.txt` exists in the app's data folder, the two halves are swapped.
2. **Toggle throttle.** Tap the throttle button once to keep accelerating, tap again to stop. It switches off by itself in menus, when pausing, or when leaving the app. This frees your thumb for the other buttons.
3. **Controls moved for the open Fold.** On the nearly square inner screen, the touch controls sit 10 % closer to the centre and 8 % higher, away from where you grip the phone.
4. **Flex mode.** Fold the phone halfway with the hinge horizontal (like a small laptop): the game moves to the top half and the touch controls to the bottom half. Unfold fully and it goes back to full screen.
5. **Fallback brakes on the inner screen.** If the dual-screen session is not available, touching an empty spot on the left/right half of the inner screen gives L2/R2 instead.
6. Built with `AUTO_UPDATE=0`, so the in-app updater won't replace this build with the official one.

The analog stick, buttons and everything else come from upstream Ship3out.

## Install

1. Allow installing from unknown sources and open `ship3out-fold.apk`. If you already have the official Ship3out, uninstall it first. This build has a different signature.
2. Open the app with the Fold open and choose your WipEout 3 disc image.
3. Start a race and use the cover screen behind the phone as L2/R2.

## Build it yourself

```sh
git clone -b fold https://github.com/Nepalmn/ship3out-fold.git
cd ship3out-fold
make android AUTO_UPDATE=0   # needs the Android SDK + NDK, see BUILDING.md
```

Or apply `ship3out-fold.patch` with `git am` on top of upstream commit `defb482`.

Prebuilt APK: see the Releases page.
