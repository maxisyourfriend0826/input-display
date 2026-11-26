// Android: the bundled assets folder ships inside the APK, where only SDL's
// IO functions can read it. On start it's copied to the app's private storage
// so the rest of the app reads it as ordinary files, as on the PC.
#pragma once
#include <string>

// Copies every file listed in the APK's bundle/manifest.txt (written by the
// Gradle build) into destDir. Skipped when destDir already holds this build's
// manifest. Returns false if any file could not be copied.
bool extractAndroidAssets(const std::string& destDir);
