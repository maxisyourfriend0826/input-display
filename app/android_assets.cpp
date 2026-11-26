#include "android_assets.hpp"

#include <SDL3/SDL.h>

#include <sstream>

namespace {

std::string loadApkFile(const std::string& path) {
    size_t size = 0;
    void* data = SDL_LoadFile(path.c_str(), &size);  // relative paths read from the APK's assets on Android
    if (!data) return {};
    std::string out(static_cast<const char*>(data), size);
    SDL_free(data);
    return out;
}

bool writeWhole(const std::string& path, const std::string& bytes) {
    return SDL_SaveFile(path.c_str(), bytes.data(), bytes.size());
}

} // namespace

bool extractAndroidAssets(const std::string& destDir) {
    // APK paths live under bundle/: SDL tries the app's storage before the APK
    // for relative paths, and nothing is ever unpacked to a bundle/ folder.
    const std::string manifest = loadApkFile("bundle/manifest.txt");
    if (manifest.empty()) {
        SDL_Log("bundle/manifest.txt missing from the APK");
        return false;
    }
    // Same manifest as last time: the files are already in place.
    size_t oldSize = 0;
    if (void* old = SDL_LoadFile((destDir + "asset-manifest.txt").c_str(), &oldSize)) {
        const bool same = std::string(static_cast<const char*>(old), oldSize) == manifest;
        SDL_free(old);
        if (same) return true;
    }

    bool ok = true;
    std::istringstream lines(manifest);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (line == "manifest.txt") continue;
        const std::string bytes = loadApkFile("bundle/" + line);
        const std::string dest = destDir + line;
        const size_t slash = dest.rfind('/');
        if (slash != std::string::npos) SDL_CreateDirectory(dest.substr(0, slash).c_str());
        if (bytes.empty() || !writeWhole(dest, bytes)) {
            SDL_Log("Could not unpack %s: %s", line.c_str(), SDL_GetError());
            ok = false;
        }
    }
    // Written last, so an interrupted copy is retried on the next start.
    if (ok) ok = writeWhole(destDir + "asset-manifest.txt", manifest);
    return ok;
}
