#!/usr/bin/env bash
# Builds the Android APK and copies it to android/dist/.
# Needs ANDROID_HOME pointing at an SDK with: platforms;android-35,
# build-tools;35.0.0, ndk;27.2.12479018 and cmake;3.31.6 (sdkmanager).
# If the machine can't download imgui/stb from GitHub archives, pass local
# copies: IDISP_CMAKE_ARGS="-DFETCHCONTENT_SOURCE_DIR_IMGUI=... -DFETCHCONTENT_SOURCE_DIR_STB=..."
set -euo pipefail
cd "$(dirname "$0")"
: "${ANDROID_HOME:?set ANDROID_HOME to your Android SDK}"
echo "sdk.dir=$ANDROID_HOME" > local.properties
# The signing key is kept out of git. Keep a copy: an APK signed with a
# different key can't install over the old one (uninstall first, which resets
# the app's settings).
if [ ! -f keystore/gens-input-display.jks ]; then
    echo "No signing key in android/keystore/: creating a new one"
    mkdir -p keystore
    keytool -genkeypair -keystore keystore/gens-input-display.jks -alias gens-input-display -keyalg RSA \
        -keysize 2048 -validity 36500 -storepass "${IDISP_KEYSTORE_PASSWORD:-gensinputdisplay}" \
        -keypass "${IDISP_KEYSTORE_PASSWORD:-gensinputdisplay}" -dname "CN=Gens Input Display"
fi
./gradlew --no-daemon assembleRelease
mkdir -p dist
cp app/build/outputs/apk/release/app-release.apk dist/GensInputDisplay.apk
echo "Built dist/GensInputDisplay.apk"
