# Gens Input Display for Android

The same overlay as the PC version, running full screen on an Android phone.
It's built from the same code: the M-speed light, layouts, button sets and
settings all behave the same.

The idea: your PS5 controller stays paired to the PS5 over Bluetooth, and a
USB-C cable from the controller to the phone lets the phone read the same
inputs at the same time. Nothing is sent back to the controller: the app only
listens.

## Install

1. On the phone, open `android/dist/GensInputDisplay.apk` from this branch on
   GitHub in Chrome and download it.
2. Open the download. The first time, Android asks to allow installs from
   Chrome: allow it, go back, and install.
3. To update later, install the new APK the same way. It goes over the old one
   and keeps your settings.

## Use

- Plug the controller into the phone with a USB-C cable. The overlay shows
  your inputs right away.
- Tap the screen to show the gear, then tap the gear for the settings.
- In the settings, drag up and down to scroll. **Done** (or Back) saves and
  goes back to the overlay.
- Turn the phone either way; the overlay fits the screen.
- The screen stays on while the app is open.

## Not in this version yet

- **Layout editor.** It's a second window on the PC, which Android doesn't
  have. Layouts can still be picked, duplicated and deleted.
- **Game memory reading** (the game's own stick value). That reads Sonic
  Generations' memory on a PC and can't work against a console.
- **Transparent background** for OBS: not needed on a phone.

## Building

`./build-apk.sh` builds `dist/GensInputDisplay.apk`. It needs the Android SDK
(`ANDROID_HOME`) with `platforms;android-35`, `build-tools;35.0.0`,
`ndk;27.2.12479018` and `cmake;3.31.6`, plus JDK 17 or newer.

How it fits together:

- `android/app/build.gradle` builds the repo's own `CMakeLists.txt`. On
  Android that produces `libmain.so` (the app) and `libSDL3.so`.
- SDL's Java glue comes from the same pinned SDL release the PC build uses,
  downloaded and hash-checked at build time; nothing is vendored.
- The repo's `assets/` folder is packed into the APK and copied into the app's
  private storage on first start (`app/android_assets.cpp`), so the rest of
  the code reads it as ordinary files.
- Code differences are behind `__ANDROID__` / `IDISP_SINGLE_WINDOW` in
  `app/main.cpp` and the embedded mode of `app/settings_window.cpp`. A PC
  build with `-DIDISP_SINGLE_WINDOW` runs the phone's one-window behaviour on
  the desktop for testing.

The signing key (`android/keystore/`) is kept out of git. Keep a copy of it:
an APK signed with a different key won't install over the old one, and the
fix (uninstalling first) resets the app's settings. If there's no key,
`build-apk.sh` makes a new one.
