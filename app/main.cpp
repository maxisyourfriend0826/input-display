// Input Display v5: entry point, input loop and frame pacing.
//
// Input is read about 1000 times a second and drawn once per display refresh.
// Every complete controller report is checked against the rules, so a hit
// that lasts a single report still shows on the next frame (see RuleMonitor).
#include "game_memory.hpp"
#include "idisp/game.hpp"
#include "idisp/layout.hpp"
#include "idisp/rules.hpp"
#include "idisp/settings.hpp"
#include "idisp/stick.hpp"
#include "image.hpp"
#include "layout_editor.hpp"
#include "overlay.hpp"
#include "settings_window.hpp"
#ifdef __ANDROID__
#include "android_assets.hpp"
#endif

// One window for everything (Android): a tap shows the gear and the settings
// take over the overlay's window. Can be forced on a PC build for testing.
#if defined(__ANDROID__) && !defined(IDISP_SINGLE_WINDOW)
#define IDISP_SINGLE_WINDOW 1
#endif

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace fs = std::filesystem;
using namespace idisp;

namespace {

enum ButtonIndex { kA, kB, kX, kY, kL, kR, kLT, kRT, kS, kUp, kDown, kLeft, kRight, kSelect, kL3, kR3 };

int buttonIndexFor(Uint8 b) {
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return kA;   // positions, not labels, as in v4.43
    case SDL_GAMEPAD_BUTTON_EAST: return kB;
    case SDL_GAMEPAD_BUTTON_WEST: return kX;
    case SDL_GAMEPAD_BUTTON_NORTH: return kY;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return kL;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return kR;
    case SDL_GAMEPAD_BUTTON_START: return kS;
    case SDL_GAMEPAD_BUTTON_BACK: return kSelect;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return kL3;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return kR3;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return kUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return kDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return kLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return kRight;
    default: return -1;
    }
}

// Profile names come from settings.ini; keep them to plain file names.
bool safeName(const std::string& n) {
    return !n.empty() && n.find_first_of("/\\:") == std::string::npos && n.find("..") == std::string::npos;
}

struct App {
    std::string base, assets, settingsPath;
    Settings settings;
    Profile profile;
    RuleMonitor monitor;
    StickAssembler stick;
    StickAssembler stickR;            // the right stick (drawn only; its own M-speed light)
    RuleMonitor monitorR;
    StickUnits unitsR;
    float smoothXR = 0, smoothYR = 0;
    Overlay overlay;
    SettingsWindow settingsWindow;
    LayoutEditor editor;
    LayoutFile presets;                 // assets/layouts.json (read-only)
    std::vector<Layout> userLayouts;    // layouts.user.json, listed after the presets
    std::string userLayoutsPath;
    int editIndex = -1;                 // layout open in the editor (index in the full list)
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    SDL_Texture* settingsGear = nullptr;
    SDL_Gamepad* pad = nullptr;
    SDL_JoystickID padId = 0;

    StickUnits units;                 // latest pad stick position (rules are checked on this)
    RawStick padRaw;                  // latest pad report, SDL values
    GameMemory game;

    // Probe CSV log: one row whenever the pad or the game values change.
    std::ofstream probeLog;
    std::string probeLogPath;
    uint64_t probeRows = 0, probeStartNs = 0, loggedGameChange = 0;
    bool padChanged = false;
    bool ruleLitNow = false;          // last frame's M-speed light, for the settings tile
    std::array<bool, idisp::kButtonCount> held{}, latched{};
    float smoothX = 0, smoothY = 0;
    std::string status;
    bool running = true;

    // ---- layouts ----
    const std::vector<Layout>& allLayouts() const { return overlay.layouts().layouts; }

    void publishLayouts() {
        LayoutFile f = presets;
        for (auto& l : f.layouts) l.preset = true;
        f.layouts.insert(f.layouts.end(), userLayouts.begin(), userLayouts.end());
        overlay.setLayouts(f);
        settings.buttonLayoutIndex = std::clamp(settings.buttonLayoutIndex, 0, (int)f.layouts.size() - 1);
        overlay.markDirty();
    }

    bool backupBeforeWrite = false;  // the user file had entries we couldn't read: keep a copy before overwriting it

    void loadUserLayouts() {
        userLayouts.clear();
        std::string text;
        if (!readFile(userLayoutsPath, text)) return;  // none yet
        std::vector<std::string> skipped;
        try {
            userLayouts = parseLayouts(text, true, &skipped).layouts;
            for (auto& l : userLayouts) l.preset = false;
        } catch (const std::exception& e) {
            skipped.push_back(e.what());
        }
        if (!skipped.empty()) {
            backupBeforeWrite = true;
            status = "layouts.user.json: " + std::to_string(skipped.size()) + " layout(s) couldn't be read and were left out (" +
                     skipped.front() + "). The file is backed up before it's next saved.";
            SDL_Log("%s", status.c_str());
        }
    }

    // Writes the user file (through a temp file, so a failed write leaves the
    // old one intact). Callers change their in-memory state only on success.
    bool saveUserLayouts(const std::vector<Layout>& next) {
        std::error_code ec;
        if (backupBeforeWrite) {
            fs::copy_file(userLayoutsPath, userLayoutsPath + ".bak", fs::copy_options::overwrite_existing, ec);
            if (ec) {
                status = "Not saved: couldn't back up layouts.user.json first (" + ec.message() + ")";
                SDL_Log("%s", status.c_str());
                return false;
            }
            backupBeforeWrite = false;
        }
        const std::string tmp = userLayoutsPath + ".tmp";
        if (writeFile(tmp, serializeLayouts(next))) {
            fs::rename(tmp, userLayoutsPath, ec);
            if (!ec) return true;
            fs::remove(tmp, ec);
        }
        status = "Could not save " + userLayoutsPath + "; nothing was changed";
        SDL_Log("%s", status.c_str());
        return false;
    }

    std::string imagesDir() const { return base + "images/"; }

    std::vector<std::string> layoutNames(int except = -1) const {
        std::vector<std::string> out;
        for (int i = 0; i < (int)allLayouts().size(); ++i)
            if (i != except) out.push_back(allLayouts()[i].name);
        return out;
    }

    void openEditor(int index) {
        if (index < 0 || index >= (int)allLayouts().size() || allLayouts()[index].preset) return;
#ifdef __ANDROID__
        // The editor is a second window, which Android doesn't have.
        status = "The layout editor is only in the PC version for now.";
        return;
#endif
        if (!editor.open(assets, allLayouts()[index])) return;
        editIndex = index;
        overlay.setEditing(&editor.working());
    }

    void closeEditor() {
        overlay.setEditing(nullptr);
        editor.close();
        editIndex = -1;
    }

    // A preset or custom layout copied into a new custom layout, then opened.
    void duplicateLayout(int index) {
        if (index < 0 || index >= (int)allLayouts().size() || editor.isOpen()) return;
        Layout copy = allLayouts()[index];
        copy.preset = false;
        const std::vector<std::string> names = layoutNames();
        std::string n = copy.name + " (copy)";
        for (int i = 2; std::find(names.begin(), names.end(), n) != names.end(); ++i)
            n = copy.name + " (copy " + std::to_string(i) + ")";
        copy.name = n;
        std::vector<Layout> next = userLayouts;
        next.push_back(copy);
        if (!saveUserLayouts(next)) return;
        userLayouts = std::move(next);
        publishLayouts();
        settings.buttonLayoutIndex = (int)allLayouts().size() - 1;
        openEditor(settings.buttonLayoutIndex);
    }

    void deleteLayout(int index) {
        const int u = index - (int)presets.layouts.size();
        if (u < 0 || u >= (int)userLayouts.size() || editor.isOpen()) return;
        std::vector<Layout> next = userLayouts;
        next.erase(next.begin() + u);
        if (!saveUserLayouts(next)) return;
        userLayouts = std::move(next);
        if (settings.buttonLayoutIndex >= index) settings.buttonLayoutIndex = std::max(0, settings.buttonLayoutIndex - 1);
        publishLayouts();
    }

    void drawEditor(const FrameInput& in) {
        LayoutEditorInput ei;
        ei.settings = &settings;
        ei.drawX = in.drawX;
        ei.drawY = in.drawY;
        ei.buttons = in.buttons;
        ei.lit = in.ruleLit && settings.showRuleIndicator;
        ei.drawXR = in.drawXR;
        ei.drawYR = in.drawYR;
        ei.litR = in.ruleLitR && settings.showRuleIndicator;
        ei.imagesDir = imagesDir();
        ei.otherNames = layoutNames(editIndex);
        if (!overlay.buttonSets().empty())
            ei.buttonSetDir = assets + "sets/" +
                              overlay.buttonSets()[std::clamp(settings.buttonSetIndex, 0, (int)overlay.buttonSets().size() - 1)] + "/";
        const LayoutEditorResult r = editor.frame(ei);
        if (r.save) {
            const int u = editIndex - (int)presets.layouts.size();
            if (u >= 0 && u < (int)userLayouts.size()) {
                std::vector<Layout> next = userLayouts;
                next[u] = editor.working();
                next[u].preset = false;
                if (!saveUserLayouts(next)) return;  // keep the editor open so nothing is lost
                userLayouts = std::move(next);
                status = "Saved layout \"" + userLayouts[u].name + "\"" + (r.renamed ? " (that name was taken, so a number was added)" : "");
            }
            closeEditor();
            publishLayouts();
        } else if (r.cancel) {
            closeEditor();
        }
    }

    std::vector<std::string> listProfiles() const {
        std::vector<std::string> out;
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(assets + "profiles", ec))
            if (e.path().extension() == ".json") out.push_back(e.path().stem().string());
        std::sort(out.begin(), out.end());
        return out;
    }

    void loadProfile() {
        profile = Profile{};
        std::string text;
        const std::string path = assets + "profiles/" + settings.profile + ".json";
        if (!safeName(settings.profile) || !readFile(path, text)) {
            status = "Rule profile not found: " + settings.profile;
        } else {
            try {
                profile = parseProfile(text);
                status.clear();
            } catch (const std::exception& e) {
                status = "Rule profile " + settings.profile + " has an error: " + e.what();
            }
        }
        if (!status.empty()) SDL_Log("%s", status.c_str());
    }

    void loadGames() {
        std::vector<GameDef> defs;
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(assets + "games", ec)) {
            if (e.path().extension() != ".json") continue;
            std::string text;
            if (!readFile(e.path().string(), text)) continue;
            try {
                defs.push_back(parseGameDef(text));
            } catch (const std::exception& ex) {
                status = "Game definition " + e.path().filename().string() + " has an error: " + ex.what();
                SDL_Log("%s", status.c_str());
            }
        }
        game.setDefinitions(std::move(defs));
    }

    // What the overlay draws: the game's value when asked for and readable.
    bool gameStickReadable() const { return game.value("gameStickX") && game.value("gameStickY"); }
    bool showingGame() const { return settings.showGameStick && gameStickReadable(); }
    // The game's stick as stored, in stick units (-128..128). 0,0 if unreadable.
    StickUnits gameUnits() const {
        if (!gameStickReadable()) return {};
        return { (float)*game.value("gameStickX"), (float)*game.value("gameStickY") };
    }
    StickUnits shownUnits() const {
        if (!showingGame()) return units;
        StickUnits g = gameUnits();
        if (settings.gameApplyDeadzone) {
            const double d = settings.gameDeadzone;
            g.x = (float)(padLikeFromGame(g.x / 128.0, d) * 128.0);
            g.y = (float)(padLikeFromGame(g.y / 128.0, d) * 128.0);
        }
        return g;
    }

    // M-speed: one ring on the game's stick value. The game value is checked
    // as stored (deadzone already applied by the game); the pad is sent
    // through the same per-axis deadzone first (padInGame), so both sources
    // use one rule. Two monitors so each keeps its own latch.
    StickUnits padInGame(StickUnits u) const {
        const double d = settings.gameDeadzone;
        return { (float)(gameFromPad(u.x / 128.0, d) * 128.0), (float)(gameFromPad(u.y / 128.0, d) * 128.0) };
    }
    RuleMonitor gameMonitor;
    uint64_t gameSampledChange = ~0ull;
    void rebuildGameRule() {
        Region ring;
        ring.name = "ring";
        ring.ring = true;
        // min above max (sliders or settings.ini) would never match: use the pair in order
        ring.rMin = std::min(settings.gameRingMin, settings.gameRingMax) * 128.0f;
        ring.rMax = std::max(settings.gameRingMin, settings.gameRingMax) * 128.0f;
        Profile p;
        p.name = "Game value ring";
        p.rules.push_back({ "M-speed", profile.rules.empty() ? "M" : profile.rules[0].label, { ring } });
        gameMonitor.setProfile(p);
        monitor.setProfile(p);
        monitorR.setProfile(p);
        monitor.onSample(SDL_GetTicksNS(), padInGame(units));  // re-check the current pad value
        monitorR.onSample(SDL_GetTicksNS(), padInGame(unitsR));
        gameSampledChange = ~0ull;  // re-check the current game value
    }
    void sampleGame(uint64_t nowNs) {
        if (game.changeCount() == gameSampledChange) return;
        gameSampledChange = game.changeCount();
        gameMonitor.onSample(nowNs, gameUnits());
    }

    void toggleProbeLog() {
        if (probeLog.is_open()) {
            probeLog.close();
            status = "Saved " + probeLogPath;
            return;
        }
        char stamp[32];
        const std::time_t t = std::time(nullptr);
        std::tm tm{};
#ifdef _WIN32
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
        probeLogPath = base + "probe-" + stamp + ".csv";
        probeLog.open(probeLogPath);
        if (!probeLog) {
            status = "Could not create " + probeLogPath;
            return;
        }
        probeRows = 0;
        probeStartNs = SDL_GetTicksNS();
        probeLog << "ms,padRawX,padRawY,padX,padY,padRingHit,gameRingHit,attached";
        // Every value from the bundled definitions, so new ones (e.g. a speed
        // value added to the JSON) are logged without code changes.
        probeColumns.clear();
        if (const GameDef* g = game.game())
            for (const auto& v : g->versions)
                for (const auto& [name, _] : v.values)
                    if (std::find(probeColumns.begin(), probeColumns.end(), name) == probeColumns.end()) probeColumns.push_back(name);
        if (probeColumns.empty()) probeColumns = { "gameStickX", "gameStickY" };
        for (const auto& c : probeColumns) probeLog << ',' << c;
        probeLog << '\n';
        padChanged = true;
    }
    std::vector<std::string> probeColumns;

    void logProbe(uint64_t nowNs) {
        if (!probeLog.is_open()) return;
        if (!padChanged && game.changeCount() == loggedGameChange) return;
        padChanged = false;
        loggedGameChange = game.changeCount();
        char buf[160];
        std::snprintf(buf, sizeof buf, "%.3f,%d,%d,%.4f,%.4f,%d,%d,%d", (nowNs - probeStartNs) / 1e6, padRaw.x, padRaw.y,
                      units.x, units.y, monitor.activeNow(0) ? 1 : 0, gameMonitor.activeNow(0) ? 1 : 0,
                      game.attached() ? 1 : 0);
        probeLog << buf;
        for (const auto& c : probeColumns) {
            probeLog << ',';
            if (auto v = game.value(c)) {
                std::snprintf(buf, sizeof buf, "%.9g", *v);
                probeLog << buf;
            }
        }
        probeLog << '\n';
        ++probeRows;
    }

    void saveSettings() {
#ifndef __ANDROID__  // the phone app is always full screen
        SDL_GetWindowSize(window, &settings.overlayWidth, &settings.overlayHeight);
#endif
        if (!writeFile(settingsPath, serializeSettings(settings))) SDL_Log("Could not save %s", settingsPath.c_str());
    }

    void openFirstPad() {
        int count = 0;
        SDL_JoystickID* ids = SDL_GetGamepads(&count);
        for (int i = 0; i < count && !pad; ++i) openPad(ids[i]);
        SDL_free(ids);
    }

    void openPad(SDL_JoystickID id) {
        if (pad) return;
        pad = SDL_OpenGamepad(id);
        if (!pad) return;
        padId = id;
        stick.reset({ SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX), SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY) });
        onReport(SDL_GetTicksNS(), stick.current());
        stickR.reset({ SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX), SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY) });
        onReportR(SDL_GetTicksNS(), stickR.current());
        SDL_Log("Controller connected: %s", SDL_GetGamepadName(pad));
    }

    void closePad() {
        if (pad) SDL_CloseGamepad(pad);
        pad = nullptr;
        padId = 0;
        held.fill(false);
        stick.reset({});
        onReport(SDL_GetTicksNS(), {});
        stickR.reset({});
        onReportR(SDL_GetTicksNS(), {});
    }

    // One complete controller report (or a d-pad change in d-pad mode).
    // PC: v4.43's arithmetic on XInput-style values. Android: the pad's own
    // bytes, centred on 128 (see toUnitsFromBytes).
    static StickUnits padUnits(RawStick raw) {
#ifdef __ANDROID__
        return toUnitsFromBytes(raw);
#else
        return toUnitsLegacy(raw);
#endif
    }

    void onReport(uint64_t t, RawStick raw) {
        StickUnits u = padUnits(raw);
        if (settings.dpadMovesStick) u = applyDpad(u, held[kUp], held[kDown], held[kLeft], held[kRight]);
        units = u;
        padRaw = raw;
        padChanged = true;
        monitor.onSample(t, padInGame(u));
    }

    // The right stick: the same ring rule on its pad value (the game only
    // checks the left stick; this light is for custom layouts).
    void onReportR(uint64_t t, RawStick raw) {
        unitsR = padUnits(raw);
        monitorR.onSample(t, padInGame(unitsR));
    }

    void flushStick() {
        if (auto r = stick.flush()) onReport(r->timestampNs, r->stick);
        if (auto r = stickR.flush()) onReportR(r->timestampNs, r->stick);
    }

    void setButton(int i, bool down) {
        if (i < 0) return;
        held[i] = down;
        if (down) latched[i] = true;  // a press shorter than a frame still shows for one frame
    }

#ifdef IDISP_SINGLE_WINDOW
    // No hover on a touch screen: a tap shows the gear for a few seconds and a
    // tap on the gear opens the settings.
    uint64_t gearUntilNs = 0;
    bool hoverSettings() const { return window && SDL_GetTicksNS() < gearUntilNs && !settingsWindow.isOpen(); }
#else
    bool hoverSettings() const {
        return window && SDL_GetMouseFocus() == window && (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS);
    }
#endif

    void drawSettingsAffordance() {
        if (!hoverSettings()) return;
        // Overlay::render uses an off-screen canvas.  Explicitly restore the
        // window target and its native coordinate system before adding chrome;
        // otherwise the control is drawn into the canvas and enlarged with it.
        SDL_SetRenderTarget(renderer, nullptr);
        SDL_SetRenderScale(renderer, 1.0f, 1.0f);
        SDL_SetRenderViewport(renderer, nullptr);
        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(window, &w, &h);
        SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 120);
        SDL_FRect veil{ 0, 0, (float)w, (float)h };
        SDL_RenderFillRect(renderer, &veil);
        if (!settingsGear) return;
        float imageW = 0, imageH = 0;
        SDL_GetTextureSize(settingsGear, &imageW, &imageH);
        if (imageW <= 0 || imageH <= 0) return;
        const float maxSide = std::min(w, h) * .68f;
        const float scale = maxSide / std::max(imageW, imageH);
        const SDL_FRect destination{ w * .5f - imageW * scale * .5f, h * .5f - imageH * scale * .5f,
                                     imageW * scale, imageH * scale };
        // The supplied artwork is the source of truth; only its transform is animated.
        SDL_RenderTextureRotated(renderer, settingsGear, nullptr, &destination,
                                 (SDL_GetTicks() % 12000) * 360.0 / 12000.0, nullptr, SDL_FLIP_NONE);
    }

    // Large live numbers for measuring where the game reacts. "byte" is the
    // controller's own 0-255 value (what a PS4/PS5 pad sends; 128 is centre);
    // "u" is stick units, as M-speed is checked. The last line is where the
    // light comes on pushing straight along one axis, in bytes from centre.
    void drawMeasureReadout(bool lit) {
        SDL_SetRenderTarget(renderer, nullptr);
        SDL_SetRenderViewport(renderer, nullptr);
        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(window, &w, &h);
        const StickUnits g = padInGame(units);
        // Bytes from centre, along one axis, that the current settings light.
        int first = -1, last = -1;
        const double d = settings.gameDeadzone, rmin = std::min(settings.gameRingMin, settings.gameRingMax),
                     rmax = std::max(settings.gameRingMin, settings.gameRingMax);
        for (int k = 1; k <= 127; ++k) {
            const double gv = gameFromPad(k / 128.0, d);
            if (gv >= rmin && gv <= rmax) {
                if (first < 0) first = k;
                last = k;
            }
        }
        char lines[6][64];
        std::snprintf(lines[0], sizeof lines[0], "X  byte %3d   u %+6.1f", sdlAxisToByte(padRaw.x), units.x);
        std::snprintf(lines[1], sizeof lines[1], "Y  byte %3d   u %+6.1f", sdlAxisToByte(padRaw.y), units.y);
        std::snprintf(lines[2], sizeof lines[2], "game distance %.3f", std::hypot(g.x, g.y) / 128.0);
        std::snprintf(lines[3], sizeof lines[3], "M (predicted): %s", lit ? "LIT" : "off");
        std::snprintf(lines[4], sizeof lines[4], "dz %.3f  ring %.3f-%.3f", d, rmin, rmax);
        if (first < 0) std::snprintf(lines[5], sizeof lines[5], "lights on axis: never");
        else std::snprintf(lines[5], sizeof lines[5], "lights on axis: %d-%d from 128", first, last);
        const int cols = 28, rows = 6;
        const float scale = std::max(1.0f, std::floor(std::min(w * 0.5f / (cols * 8), h * 0.5f / (rows * 12))));
        SDL_SetRenderScale(renderer, 1, 1);
        SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 190);
        const SDL_FRect box{ 0, 0, (cols * 8 + 8) * scale, (rows * 12 + 6) * scale };
        SDL_RenderFillRect(renderer, &box);
        SDL_SetRenderScale(renderer, scale, scale);
        for (int i = 0; i < rows; ++i) {
            if (i == 3 && lit) SDL_SetRenderDrawColor(renderer, 255, 80, 60, 255);
            else if (i >= 4) SDL_SetRenderDrawColor(renderer, 160, 170, 185, 255);
            else SDL_SetRenderDrawColor(renderer, 255, 255, 255, 255);
            SDL_RenderDebugText(renderer, 4, 4 + i * 12.0f, lines[i]);
        }
        SDL_SetRenderScale(renderer, 1, 1);
    }

    bool clickedSettingsAffordance(const SDL_Event& e) const {
        if (e.type != SDL_EVENT_MOUSE_BUTTON_DOWN || e.button.button != SDL_BUTTON_LEFT || SDL_GetWindowFromEvent(&e) != window || !hoverSettings()) return false;
        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(window, &w, &h);
        const float dx = e.button.x - w * .5f, dy = e.button.y - h * .5f;
        const float outer = std::min(w, h) * .35f;
        return dx * dx + dy * dy <= outer * outer;
    }

    void openSettingsWindow() {
#ifdef IDISP_SINGLE_WINDOW
        settingsWindow.openIn(assets, window, renderer);
#else
        settingsWindow.open(assets);
#endif
    }

    void closeSettingsWindow() {
        settingsWindow.close();
        overlay.markDirty();
    }

    void onEvent(const SDL_Event& e) {
#ifdef __ANDROID__
        switch (e.type) {
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
        case SDL_EVENT_TERMINATING:
            // Android may stop the app at any time once it's in the background.
            saveSettings();
            break;
        case SDL_EVENT_KEY_DOWN:
            if (e.key.key == SDLK_AC_BACK) {
                if (settingsWindow.isOpen()) closeSettingsWindow();
                else SDL_SendAndroidBackButton();  // leave the app as usual
                return;
            }
            break;
        default:
            break;
        }
#endif
#ifdef IDISP_SINGLE_WINDOW
        switch (e.type) {
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            if (!settingsWindow.isOpen() && e.button.button == SDL_BUTTON_LEFT) {
                if (hoverSettings() && clickedSettingsAffordance(e)) {
                    gearUntilNs = 0;
                    openSettingsWindow();
                } else {
                    gearUntilNs = SDL_GetTicksNS() + 4'000'000'000ull;
                }
                return;
            }
            break;
        default:
            break;
        }
#endif
        if (editor.processEvent(e)) return;
        if (settingsWindow.processEvent(e)) return;
        switch (e.type) {
        case SDL_EVENT_QUIT:
            running = false;
            break;
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            if (SDL_GetWindowFromEvent(&e) == window) running = false;
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            if (clickedSettingsAffordance(e)) openSettingsWindow();
            break;
        case SDL_EVENT_GAMEPAD_ADDED:
            openPad(e.gdevice.which);
            break;
        case SDL_EVENT_GAMEPAD_REMOVED:
            if (e.gdevice.which == padId) {
                closePad();
                openFirstPad();
            }
            break;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            if (e.gaxis.which != padId) break;
            if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX || e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
                if (auto r = stick.push(e.gaxis.timestamp, e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY, e.gaxis.value))
                    onReport(r->timestampNs, r->stick);
            } else if (e.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHTX || e.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHTY) {
                if (auto r = stickR.push(e.gaxis.timestamp, e.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHTY, e.gaxis.value))
                    onReportR(r->timestampNs, r->stick);
            } else if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER) {
                setButton(kLT, e.gaxis.value >= 16384);  // v4.43: (v + 1) / 32768 > 0.5
            } else if (e.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) {
                setButton(kRT, e.gaxis.value >= 16384);
            }
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP: {
            if (e.gbutton.which != padId) break;
            const int i = buttonIndexFor(e.gbutton.button);
            setButton(i, e.gbutton.down);
            if (settings.dpadMovesStick && i >= kUp && i <= kRight) {
                flushStick();
                onReport(e.gbutton.timestamp, stick.current());
            }
            break;
        }
        default:
            break;
        }
    }

    void drawFrame(uint64_t nowNs) {
        FrameInput in;
        const StickUnits shown = shownUnits();
        in.unitsX = shown.x;
        in.unitsY = shown.y;
        if (settings.showSourceNote && settings.showGameStick && !gameStickReadable()) in.sourceNote = "no supported games detected";
        // Both monitors are asked every frame so neither keeps a stale latch;
        // the light follows whichever stick is drawn.
        const bool padLit = monitor.activeForFrame(0, nowNs, settings.hitHoldMs);
        const bool gameLit = gameMonitor.activeForFrame(0, nowNs, settings.hitHoldMs);
        in.ruleLit = showingGame() ? gameLit : padLit;
        in.ruleLitR = monitorR.activeForFrame(0, nowNs, settings.hitHoldMs);
        ruleLitNow = in.ruleLit;
        if (!profile.rules.empty()) in.ruleLabel = profile.rules[0].label;
        const int rawX = (int)shown.x, rawY = (int)shown.y;
        if (settings.stickSmoothing) {  // v4.43 behavior: 70% of the way each frame
            smoothX += (rawX - smoothX) * 0.7f;
            smoothY += (rawY - smoothY) * 0.7f;
            in.drawX = (int)smoothX;
            in.drawY = (int)smoothY;
        } else {
            smoothX = (float)rawX;
            smoothY = (float)rawY;
            in.drawX = rawX;
            in.drawY = rawY;
        }
        if (settings.stickSmoothing) {
            smoothXR += ((int)unitsR.x - smoothXR) * 0.7f;
            smoothYR += ((int)unitsR.y - smoothYR) * 0.7f;
        } else {
            smoothXR = (float)(int)unitsR.x;
            smoothYR = (float)(int)unitsR.y;
        }
        in.drawXR = (int)smoothXR;
        in.drawYR = (int)smoothYR;
        for (size_t i = 0; i < held.size(); ++i) in.buttons[i] = held[i] || latched[i];
        latched.fill(false);

        if (settingsWindow.isOpen() && settingsWindow.embedded()) {
            drawSettings();  // the settings take over the one window while open
            return;
        }
        overlay.render(settings, in);
        if (settings.showMeasureReadout) drawMeasureReadout(in.ruleLit);
        drawSettingsAffordance();
        SDL_RenderPresent(renderer);

        if (editor.isOpen()) drawEditor(in);
        if (settingsWindow.isOpen()) drawSettings();
    }

    void drawSettings() {
        SettingsUiInput ui;
        ui.profiles = listProfiles();
        ui.buttonSets = &overlay.buttonSets();
        ui.layouts = &overlay.layouts();
        SDL_GetWindowSize(window, &ui.overlayW, &ui.overlayH);
        {
            const Layout& cur = overlay.current(settings);
            ui.overlayZoom = std::min((float)ui.overlayW / cur.width, (float)ui.overlayH / cur.height);
        }
        ui.editorOpen = editor.isOpen();
        ui.showingGame = showingGame();
        ui.gameMissing = settings.showGameStick && !gameStickReadable();
        ui.ruleLit = ruleLitNow;
        {
            const double d = settings.gameDeadzone;
            StickUnits g = ui.showingGame ? gameUnits() : padInGame(units);
            ui.gameDistance = std::hypot(g.x / 128.0, g.y / 128.0);
            if (ui.showingGame) {
                ui.lcdX = (float)padLikeFromGame(g.x / 128.0, d);
                ui.lcdY = (float)padLikeFromGame(g.y / 128.0, d);
            } else {
                ui.lcdX = units.x / 128.0f;
                ui.lcdY = units.y / 128.0f;
            }
        }
        ui.unitsX = units.x;
        ui.unitsY = units.y;
        ui.controllerConnected = pad != nullptr;
        if (pad) ui.controllerName = SDL_GetGamepadName(pad) ? SDL_GetGamepadName(pad) : "Unknown";
        ui.status = status;
        GameProbeInput& g = ui.probe;
        g.attached = game.attached();
        g.message = game.message();
        const GameMemory::Info& gi = game.info();
        g.game = gi.gameName;
        g.process = gi.process;
        g.version = gi.versionLabel;
        g.pid = gi.pid;
        g.timeDateStamp = gi.timeDateStamp;
        g.sizeOfImage = gi.sizeOfImage;
        g.exactBuild = gi.exactBuild;
        for (const auto& [name, v] : game.values()) g.values.emplace_back(name, v);
        g.padRawX = padRaw.x;
        g.padRawY = padRaw.y;
        g.padX = units.x;
        g.padY = units.y;
        g.logging = probeLog.is_open();
        g.logPath = probeLogPath;
        g.logRows = probeRows;

        SettingsUiResult r = settingsWindow.frame(settings, profile, ui);
        if (r.settingsChanged) {
            overlay.markDirty();
            rebuildGameRule();
        }
        if (r.resetOverlaySize) {
            const Layout& cur = overlay.current(settings);
            SDL_SetWindowSize(window, cur.width, cur.height);
        }
        if (r.duplicateLayout >= 0) duplicateLayout(r.duplicateLayout);
        if (r.editLayout >= 0) openEditor(r.editLayout);
        if (r.deleteLayout >= 0) deleteLayout(r.deleteLayout);
        if (r.assetsChanged) {
            overlay.loadButtonSet(settings.buttonSetIndex);
        }
        if (r.profileSelected) {
            loadProfile();
            rebuildGameRule();
        }
        if (r.toggleLogging) toggleProbeLog();
        if (r.reloadGames) loadGames();
        if (r.saveSettings) {
            saveSettings();
            status = "Saved " + settingsPath;
        }
        if (r.closeRequested) {
            saveSettings();  // on a phone, leaving the settings keeps the changes
            closeSettingsWindow();
        }
    }
};

// --demo: a virtual controller that walks the stick around the M-speed
// band, so the whole pipeline can be checked (and skins previewed) without a
// physical controller. Input goes through the same SDL events as a real pad.
struct Demo {
    SDL_Joystick* joy = nullptr;

    void start() {
        SDL_VirtualJoystickDesc d;
        SDL_INIT_INTERFACE(&d);
        d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        d.naxes = SDL_GAMEPAD_AXIS_COUNT;
        d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        d.name = "Demo controller";
        SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
        joy = id ? SDL_OpenJoystick(id) : nullptr;
        if (!joy) SDL_Log("Demo controller failed: %s", SDL_GetError());
    }

    void tick(uint64_t nowNs) {
        if (!joy) return;
        const double t = nowNs / 1e9;
        // First 3 s: hold straight up at 39 units (inside the "north" region).
        // Then circle at radius 39 units, about one turn every 8 seconds.
        const double a = t < 3 ? 1.5707963 : 1.5707963 + (t - 3) * 0.785398;
        const double radiusRaw = 39.0 * 256;
        SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTX, (Sint16)(radiusRaw * std::cos(a)));
        SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTY, (Sint16)(-radiusRaw * std::sin(a)));
        SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, ((int)(t * 2) % 2) == 0);
    }

    void stop() {
        if (joy) SDL_CloseJoystick(joy);
        joy = nullptr;
    }
};

void setInputHints(const Settings& s) {
    // The game has focus while we run, so we must keep receiving input.
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
#ifdef __ANDROID__
    // Read controllers through Android's own input system only. SDL's direct
    // HID driver would ask for USB permission and can send the controller
    // commands (lights, rumble modes); this app should only ever listen, since
    // the controller is also driving a console.
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, "0");
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");  // Back closes the settings
#endif
#ifdef _WIN32
    // OBS Game Capture hooks Direct3D 11 reliably (v4.43 also forced it).
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "direct3d11");
    if (s.windowsXInputOnly) {
        // Read Xbox-style pads through XInput, the API most PC games (including
        // Sonic Generations) use, so we see the same values the game sees.
        SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "0");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_XBOX, "0");
        SDL_SetHint(SDL_HINT_JOYSTICK_WGI, "0");
#ifdef SDL_HINT_JOYSTICK_GAMEINPUT
        SDL_SetHint(SDL_HINT_JOYSTICK_GAMEINPUT, "0");
#endif
    }
#else
    (void)s;
#endif
}

uint64_t frameIntervalNs(SDL_Window* w) {
    const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(w));
    float hz = (mode && mode->refresh_rate > 0) ? mode->refresh_rate : 60.0f;
    return (uint64_t)(1e9 / hz);
}

} // namespace

int main(int argc, char** argv) {
    App app;
    bool demoMode = false, openSettings = false;
    int editLayoutAtStart = -1;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--demo") == 0) demoMode = true;
        if (std::strcmp(argv[i], "--settings") == 0) openSettings = true;  // open the settings window at start
        if (std::strcmp(argv[i], "--edit-layout") == 0 && i + 1 < argc) editLayoutAtStart = std::atoi(argv[++i]);  // open a custom layout in the editor
    }
#ifdef __ANDROID__
    // Files live in the app's private storage; the bundled assets are copied
    // there from the APK (see android_assets.cpp) so the code above can read
    // them as ordinary files.
    const char* internal = SDL_GetAndroidInternalStoragePath();
    app.base = std::string(internal ? internal : ".") + "/";
    if (!extractAndroidAssets(app.base + "assets/")) SDL_Log("Some bundled assets could not be unpacked");
#else
    const char* basePath = SDL_GetBasePath();
    app.base = basePath ? basePath : "./";
#endif
    app.assets = app.base + "assets/";
    app.settingsPath = app.base + "settings.ini";
    app.userLayoutsPath = app.base + "layouts.user.json";

    std::string text;
    if (readFile(app.settingsPath, text)) app.settings = parseSettings(text);
#ifdef __ANDROID__
    app.settings.transparentWindow = false;  // nothing behind the app to show through
#endif

    setInputHints(app.settings);
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        SDL_Log("SDL_Init failed: %s", SDL_GetError());
        return 1;
    }

    LayoutFile layouts;
    try {
        if (!readFile(app.assets + "layouts.json", text)) throw std::runtime_error("assets/layouts.json not found");
        layouts = parseLayouts(text);
    } catch (const std::exception& e) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Input Display", e.what(), nullptr);
        SDL_Quit();
        return 1;
    }

    // Same title as v4.43 so existing OBS sources can find the window by name.
#ifdef __ANDROID__
    // Full screen; resizable so it follows the phone when it's turned.
    const SDL_WindowFlags flags = SDL_WINDOW_FULLSCREEN | SDL_WINDOW_RESIZABLE;
    const bool savedSize = false;
#else
    const SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | (app.settings.transparentWindow ? SDL_WINDOW_TRANSPARENT : 0);
    const bool savedSize = app.settings.overlayWidth > 0 && app.settings.overlayHeight > 0;
#endif
    app.window = SDL_CreateWindow("Controller Input", savedSize ? app.settings.overlayWidth : layouts.width,
                                  savedSize ? app.settings.overlayHeight : layouts.height, flags);
    if (app.window) SDL_SetWindowMinimumSize(app.window, layouts.width / 4, layouts.height / 4);
    app.renderer = app.window ? SDL_CreateRenderer(app.window, nullptr) : nullptr;
    if (!app.renderer) {
        SDL_Log("Window/renderer creation failed: %s", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    SDL_Log("Renderer: %s", SDL_GetRendererName(app.renderer));

    app.settingsGear = loadTexture(app.renderer, app.assets + "gear.png");
    if (app.settingsGear) SDL_SetTextureScaleMode(app.settingsGear, SDL_SCALEMODE_LINEAR);
    else SDL_Log("Could not load settings gear: %sgear.png", app.assets.c_str());
    app.overlay.init(app.renderer, app.assets);
    app.overlay.setImagesDir(app.imagesDir());
    app.presets = layouts;
    app.loadUserLayouts();
    app.publishLayouts();
    app.overlay.loadButtonSet(app.settings.buttonSetIndex);
    app.loadProfile();
    app.loadGames();
    app.rebuildGameRule();
    Demo demo;
    if (demoMode) demo.start();
    if (openSettings) app.openSettingsWindow();
    if (editLayoutAtStart >= 0) app.openEditor(editLayoutAtStart);
    app.openFirstPad();

    const uint64_t interval = frameIntervalNs(app.window);
    uint64_t nextFrame = SDL_GetTicksNS();
    while (app.running) {
        if (demoMode) demo.tick(SDL_GetTicksNS());
        SDL_Event e;
        while (SDL_PollEvent(&e)) app.onEvent(e);  // polling also reads the controller
        app.flushStick();
        app.game.poll(SDL_GetTicksNS());
        app.sampleGame(SDL_GetTicksNS());
        app.logProbe(SDL_GetTicksNS());

        const uint64_t now = SDL_GetTicksNS();
        if (now >= nextFrame) {
            app.drawFrame(now);
            nextFrame += interval;
            if (now > nextFrame + interval) nextFrame = now + interval;  // fell behind; don't spiral
        } else {
            SDL_DelayPrecise(std::min<uint64_t>(nextFrame - now, 1'000'000));  // <= 1 ms between input reads
        }
    }

    app.saveSettings();
    app.closeEditor();
    app.settingsWindow.close();
    app.closePad();
    demo.stop();
    app.overlay.shutdown();
    if (app.settingsGear) SDL_DestroyTexture(app.settingsGear);
    SDL_DestroyRenderer(app.renderer);
    SDL_DestroyWindow(app.window);
    SDL_Quit();
    return 0;
}
