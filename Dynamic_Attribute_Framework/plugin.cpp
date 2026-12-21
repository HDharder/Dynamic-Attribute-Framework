// Dynamic Attribute Framework - Editor (SKSE Menu Framework, optional)
// Full attribute authoring, schema v2: inheritable fields (displayName,
// value.base, regen.*, levelUp.gain) are nullable, null = inherited from
// the game/mods. The editor shows the live effective value from the
// Writer's DynamicAttributes/effective.json with a herdado / definido por
// voce seal per field; only an explicit edit turns a field into an
// override, and "voltar ao herdado" writes null again. Saving other fields
// never converts an untouched inherited field into an override.
// Health/Magicka/Stamina are listed like AVG attributes (synthesized in
// memory with all-null inheritable fields if their file does not exist
// yet, created on first save) and cannot be deleted. HUD visibility and
// placement are per surface: hud.surfaces.main and hud.surfaces.skills,
// each visible + auto|manual; legacy hud.* is read as fallback and kept
// mirrored on save. Auto surfaces show the measured position/size/color
// from the HUD's DynamicAttributes/hud-effective.json read-only. Both
// effective files are optional and tolerated missing/stale.
// Identity (id / avgName / vanilla index) is read-only: it is the stable
// binding to the save and must never change after creation. Creating a new
// attribute on a free DAFSpareNN slot and removing an AVG one (JSON
// deleted, AVG declaration kept on purpose) are supported.
// Saves are atomic (tmp + rename) with revision+1 and preserve nulls and
// any unknown fields already in the file. The Writer/HUD pick changes up
// through their existing mtime/signature hot-reload. Flat Values tab (type=flat, fixed value, no bars, hidden
// from level-up by default, e.g. Constitution; still a real AVG ActorValue
// other frameworks such as DPF can attach a skill tree to by avgName),
// derived-source targets are dropdowns of existing AVs.
// value.derived {sources: [{var, source}, ...], formula} (base target
// computed from other attributes' permanent values; legacy {source,
// formula} in x migrates on load and is rewritten in the new shape) is
// authored in Value and regen; the same formula parser as the Writer
// validates it here. levelUp.sideEffects was removed from the schema (the
// derived formula replaces it): old files load, the field is dropped on
// save and never rewritten. Appears in
// level-up choice=false hides only the level-up option, the skills bar
// toggle below is separate. Runtime works
// without this DLL. F7 saves the selected attribute through the exact
// same path as the Save button (documented test/automation path).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include <cctype>
#include <nlohmann/json.hpp>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include "external/SKSEMenuFramework/SKSEMenuFramework.h"

namespace {
using Json = nlohmann::ordered_json;
constexpr const char* kAttrDir = "Data/SKSE/Plugins/DynamicAttributes/Attributes";
constexpr const char* kAvgTomlPath = "Data/SKSE/Plugins/ActorValueData/DynamicAttributes_AVG.toml";
constexpr const char* kLogPath = "Data/SKSE/Plugins/DynamicAttributes/DynamicAttributeFramework.log";
constexpr const char* kIniPath = "Data/SKSE/Plugins/DynamicAttributes/DynamicAttributes.ini";
void Log(const std::string& msg);  // defined below
// ---- UI strings (i18n, DPF model improved) -------------------------------
// Data/SKSE/Plugins/DynamicAttributes/Config/UIStrings.json is the EN
// base (flat PascalCase key -> text, {} placeholders). Every other
// UIStrings*.json in the same folder is an override merged AFTER the
// base in sorted filename order (deterministic, unlike the DPF Editor),
// so UIStrings_pt-BR.json wins over the base and a later-sorted file
// wins over an earlier one. A broken file is logged and skipped, never
// fatal. Missing key: embedded minimal EN fallback, then the key
// itself. Placeholders are {} only and are substituted as plain text
// (never through printf/std::format on the translated string), so a
// translation cannot crash the UI with a bad format specifier, and user
// text containing % or {} is inserted literally. Candidate folders are
// the virtual Config dir plus the real MO2 dirs behind it (same
// anchors as the attribute files), highest MO2 priority copy of each
// filename wins; signature-checked while a panel renders so editing a
// translation with the game open applies without a restart.
constexpr const char* kUIStringsDir = "Data/SKSE/Plugins/DynamicAttributes/Config";
std::map<std::string, std::pair<std::filesystem::path, int>> RealIniDirs();
std::map<std::string, std::string> g_uiStrings;
bool g_uiStringsLoaded = false;
std::string g_uiStringsSig;
std::chrono::steady_clock::time_point g_uiStringsLastCheck{};
std::string LowerAsciiUi(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
std::map<std::string, std::pair<std::filesystem::path, int>> UIStringCandidates() {
    std::map<std::string, std::pair<std::filesystem::path, int>> best;
    auto scan = [&](const std::filesystem::path& dir, int prio) {
        std::error_code ec;
        for (auto& e : std::filesystem::directory_iterator(dir, ec)) {
            if (!e.is_regular_file(ec)) continue;
            std::string name = e.path().filename().string();
            std::string low = LowerAsciiUi(name);
            if (!low.starts_with("uistrings") || !low.ends_with(".json")) continue;
            auto it = best.find(low);
            if (it == best.end() || prio > it->second.second)
                best[low] = {e.path(), prio};
        }
    };
    scan(kUIStringsDir, 10);
    for (auto& [key, dirPrio] : RealIniDirs()) scan(dirPrio.first / "Config", dirPrio.second);
    return best;
}
std::string UIStringsSignature(
    const std::map<std::string, std::pair<std::filesystem::path, int>>& cand) {
    std::string sig;
    for (auto& [low, pathPrio] : cand) {
        std::error_code ec;
        sig += low + "|" + LowerAsciiUi(pathPrio.first.string()) + "|" +
               std::to_string(std::filesystem::file_size(pathPrio.first, ec)) + "|" +
               std::to_string(std::filesystem::last_write_time(pathPrio.first, ec)
                                  .time_since_epoch()
                                  .count()) +
               ";";
    }
    return sig;
}
void LoadUIStrings() {
    auto cand = UIStringCandidates();
    g_uiStringsSig = UIStringsSignature(cand);
    g_uiStringsLastCheck = std::chrono::steady_clock::now();
    std::map<std::string, std::string> merged;
    std::vector<std::string> order;
    if (cand.count("uistrings.json")) order.push_back("uistrings.json");
    for (auto& [low, pathPrio] : cand)
        if (low != "uistrings.json") order.push_back(low);  // map order = sorted
    for (auto& low : order) {
        const auto& path = cand[low].first;
        try {
            std::ifstream f(path);
            if (!f.is_open()) throw std::runtime_error("cannot open");
            Json j = Json::parse(f);
            if (!j.is_object()) throw std::runtime_error("root is not an object");
            int applied = 0;
            for (auto it = j.begin(); it != j.end(); ++it) {
                if (!it.value().is_string()) continue;
                std::string v = it.value().get<std::string>();
                if (v.empty()) continue;
                merged[it.key()] = v;
                ++applied;
            }
            Log(std::format("[DAF Editor] UIStrings {} applied {} keys from {}",
                            low == "uistrings.json" ? "base" : "override", applied,
                            path.string()));
        } catch (const std::exception& ex) {
            Log(std::format("[DAF Editor] WARNING: UIStrings file {} skipped: {}",
                            path.string(), ex.what()));
        } catch (...) {
            Log(std::format("[DAF Editor] WARNING: UIStrings file {} skipped: unknown error",
                            path.string()));
        }
    }
    g_uiStrings = std::move(merged);
    g_uiStringsLoaded = true;
    Log(std::format("[DAF Editor] UIStrings loaded {} keys", g_uiStrings.size()));
}
void EnsureUIStrings() {
    if (g_uiStringsLoaded && !g_uiStrings.empty()) return;
    auto now = std::chrono::steady_clock::now();
    if (g_uiStringsLoaded &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now - g_uiStringsLastCheck)
                .count() < 2000)
        return;
    LoadUIStrings();
}
// Panel-paced reload: at most one signature check per 2s while rendering.
void CheckUIStringsReload() {
    auto now = std::chrono::steady_clock::now();
    if (g_uiStringsLoaded &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now - g_uiStringsLastCheck)
                .count() < 2000)
        return;
    if (!g_uiStringsLoaded || g_uiStrings.empty()) { EnsureUIStrings(); return; }
    g_uiStringsLastCheck = now;
    if (UIStringsSignature(UIStringCandidates()) != g_uiStringsSig) LoadUIStrings();
}
const char* EmbeddedUIString(const std::string& key) {
    // Minimal EN fallback so the panel stays usable with no JSON at all.
    static const std::map<std::string, const char*> kEmbedded = {
        {"AttributesTitle", "Dynamic Attribute Framework - Attributes"},
        {"CancelButton", "Cancel"},
        {"CloseButton", "Close"},
        {"DeleteButton", "Delete"},
        {"DiscardChangesButton", "Discard changes"},
        {"FlatValuesTitle", "Dynamic Attribute Framework - Flat Values"},
        {"IncreaseConfirm", "Increase {}?"},
        {"ReloadListButton", "Reload list"},
        {"RemoveAttributeTitle", "Remove attribute?"},
        {"SaveButton", "Save"},
        {"SectionAttributes", "Attributes"},
        {"EffectsTitle", "Dynamic Attribute Framework - Effects"},
        {"SectionEffects", "Effects"},
        {"SectionFlatValues", "Flat Values"},
        {"SectionSettings", "Settings"},
        {"EffectConditionParamLabel", "Parameter"},
        {"EffectConditionParam2Label", "Parameter 2"},
        {"EffectConditionFilterLabel", "Filter"},
        {"EffectConditionNoneOption", "(none)"},
        {"EffectConditionMoreResults", "{} more, keep typing"},
        {"EffectConditionOpLabel", "Comparison"},
        {"CurrentOption", "{} (current)"},
    };
    auto it = kEmbedded.find(key);
    return it == kEmbedded.end() ? nullptr : it->second;
}
std::string GetUIString(const char* key) {
    EnsureUIStrings();
    auto it = g_uiStrings.find(key);
    if (it != g_uiStrings.end()) return it->second;
    if (const char* fb = EmbeddedUIString(key)) return fb;
    return key;
}
template <typename T>
std::string UIArgToString(T&& v) {
    using D = std::decay_t<T>;
    if constexpr (std::is_same_v<D, std::string>) return v;
    else if constexpr (std::is_same_v<D, const char*> || std::is_same_v<D, char*>)
        return v ? v : "";
    else if constexpr (std::is_same_v<D, char>) return std::string(1, v);
    else if constexpr (std::is_same_v<D, bool>) return v ? "true" : "false";
    else return std::format("{}", v);
}
template <typename... Args>
std::string FormatUIString(const char* key, Args&&... args) {
    std::string text = GetUIString(key);
    std::vector<std::string> values{UIArgToString(std::forward<Args>(args))...};
    std::string out;
    std::size_t pos = 0, idx = 0;
    while (true) {
        std::size_t at = text.find("{}", pos);
        if (at == std::string::npos) { out += text.substr(pos); break; }
        out += text.substr(pos, at - pos);
        if (idx < values.size()) out += values[idx++];
        else out += "{}";  // missing argument stays visible, never crashes
        pos = at + 2;
    }
    return out;
}
// Hot-reload settings, same model as Dynamic Perk Framework Settings
// : Writer/HUD reapply config only on menu open
// and/or a configurable hotkey. The first load of the game is always
// mandatory, after all mods applied, whatever these switches say. The
// Editor only edits the shared ini; Writer/HUD read it on each trigger.
bool g_hotReloadOnMenuOpen = true;
bool g_hotReloadOnHotkey = true;
bool g_hotReloadRequireShift = true;
std::uint32_t g_hotReloadKeyCode = 0x0D;  // DIK equals, DPF default
std::map<std::string, std::string> g_iniOther;
// a NEW ini created externally in the MO2 overwrite while
// the game runs is not in the USVFS tree built at launch, so the virtual
// path keeps reading/writing the mod-folder ini and HUD/Writer (which
// now resolve the real overwrite ini) would ignore Editor saves. The
// Editor resolves the same real candidates (overwrite p30 over mod p20)
// for both reading and writing; defined after RealPathOfVirtual below.
std::filesystem::path ResolveIniPath();
std::string IniCandidatesSignature();
std::string g_iniSignature;
void LoadSettings() {
    // Defaults first: the winning ini replaces the whole file (MO2
    // priority), it does not merge with the shadowed copy.
    g_hotReloadOnMenuOpen = true;
    g_hotReloadOnHotkey = true;
    g_hotReloadRequireShift = true;
    g_hotReloadKeyCode = 0x0D;
    g_iniOther.clear();
    auto iniPath = ResolveIniPath();
    g_iniSignature = IniCandidatesSignature();
    {
        static std::string loggedIni;
        if (iniPath.string() != loggedIni) {
            loggedIni = iniPath.string();
            Log("[DAF Editor] ini source: " + loggedIni);
        }
    }
    std::ifstream f(iniPath);
    if (!f.is_open()) return;
    bool explicitKeyCode = false;
    bool explicitRequireShift = false;
    std::string line;
    while (std::getline(f, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos || line.starts_with(";") || line.starts_with("["))
            continue;
        auto trim = [](std::string x) {
            std::size_t b = x.find_first_not_of(" \t\r\n");
            std::size_t e = x.find_last_not_of(" \t\r\n");
            return b == std::string::npos ? std::string() : x.substr(b, e - b + 1);
        };
        std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
        if (k == "HotReloadOnMenuOpen") g_hotReloadOnMenuOpen = v == "1";
        else if (k == "HotReloadOnHotkey") g_hotReloadOnHotkey = v == "1";
        else if (k == "HotReloadRequireShift") {
            g_hotReloadRequireShift = v == "1";
            explicitRequireShift = true;
        } else if (k == "HotReloadKeyCode") {
            explicitKeyCode = true;
            try { g_hotReloadKeyCode = static_cast<std::uint32_t>(std::stoul(v, nullptr, 0)); }
            catch (...) {}
        } else if (k == "HotkeyReload") {
            g_iniOther[k] = v;
            // Legacy key only fills what the new keys did not set,
            // whatever order the file lists them in.
            try {
                if (!explicitKeyCode)
                    g_hotReloadKeyCode =
                        static_cast<std::uint32_t>(std::stoul(v, nullptr, 0));
                if (!explicitRequireShift) g_hotReloadRequireShift = false;
            } catch (...) {}
        } else g_iniOther[k] = v;
    }
}
void SaveSettings() {
    std::error_code ec;
    // Write the winning real ini (overwrite if one exists there, else
    // the mod ini as before); virtual only when no ini exists anywhere,
    // which lands in the overwrite through USVFS.
    auto iniPath = ResolveIniPath();
    if (iniPath.has_parent_path())
        std::filesystem::create_directories(iniPath.parent_path(), ec);
    std::ofstream out(iniPath, std::ios::trunc);
    if (!out.is_open()) {
        Log("[DAF Editor] WARNING: cannot write DynamicAttributes.ini");
        return;
    }
    out << "; Dynamic Attribute Framework settings\n";
    out << "; First load of the game always applies, after all mods.\n";
    out << "; After that, config reapplies only on the triggers below.\n";
    out << "[General]\n";
    for (auto& [k, v] : g_iniOther) out << k << "=" << v << "\n";
    out << "\n[HotReload]\n";
    out << "HotReloadOnMenuOpen=" << (g_hotReloadOnMenuOpen ? "1" : "0") << "\n";
    out << "HotReloadOnHotkey=" << (g_hotReloadOnHotkey ? "1" : "0") << "\n";
    out << "HotReloadRequireShift=" << (g_hotReloadRequireShift ? "1" : "0") << "\n";
    out << "HotReloadKeyCode=" << g_hotReloadKeyCode << "\n";
    g_iniSignature = IniCandidatesSignature();
    Log(std::format("[DAF Editor] settings saved menuOpen={} hotkey={} requireShift={} key=0x{:X} ini={}",
                    g_hotReloadOnMenuOpen, g_hotReloadOnHotkey,
                    g_hotReloadRequireShift, g_hotReloadKeyCode, iniPath.string()));
}
struct KeyCodeOption { const char* label; const char* nameKey; std::uint32_t code; };
std::string KeyCodeLabel(const KeyCodeOption& o) {
    return o.nameKey ? std::format("{} ({})", o.label, GetUIString(o.nameKey))
                     : std::string(o.label);
}
static constexpr KeyCodeOption kKeyCodeOptions[] = {
    {"F1", nullptr, 0x3B}, {"F2", nullptr, 0x3C}, {"F3", nullptr, 0x3D}, {"F4", nullptr, 0x3E},
    {"F5", nullptr, 0x3F}, {"F6", nullptr, 0x40}, {"F7", nullptr, 0x41}, {"F8", nullptr, 0x42},
    {"F9", nullptr, 0x43}, {"F10", nullptr, 0x44}, {"F11", nullptr, 0x57}, {"F12", nullptr, 0x58},
    {"0", nullptr, 0x0B}, {"1", nullptr, 0x02}, {"2", nullptr, 0x03}, {"3", nullptr, 0x04}, {"4", nullptr, 0x05},
    {"5", nullptr, 0x06}, {"6", nullptr, 0x07}, {"7", nullptr, 0x08}, {"8", nullptr, 0x09}, {"9", nullptr, 0x0A},
    {"-", "KeyMinus", 0x0C}, {"=", "KeyEquals", 0x0D}, {",", "KeyComma", 0x33},
    {".", "KeyPeriod", 0x34}, {";", "KeySemicolon", 0x27}, {"'", "KeyApostrophe", 0x28},
    {"[", "KeyBracketOpen", 0x1A}, {"]", "KeyBracketClose", 0x1B}, {"\\", "KeyBackslash", 0x2B},
    {"`", "KeyGrave", 0x29},
};
void __stdcall RenderSettings() {
    CheckUIStringsReload();
    static bool loaded = false;
    if (!loaded) { LoadSettings(); loaded = true; }
    // Pick up an ini created/edited/deleted externally (e.g. new file in
    // the overwrite) while the panel is open: signature check at most
    // every 2s, only while this section renders, never a frame poll.
    {
        static auto lastCheck = std::chrono::steady_clock::now();
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - lastCheck).count() >= 2000) {
            lastCheck = now;
            if (IniCandidatesSignature() != g_iniSignature) LoadSettings();
        }
    }
    bool changed = false;
    ImGuiMCP::SeparatorText(GetUIString("HotReloadHeader").c_str());
    if (ImGuiMCP::Checkbox((GetUIString("HotReloadOnMenuOpen") + "##HotReloadOnMenuOpen").c_str(),
                           &g_hotReloadOnMenuOpen))
        changed = true;
    if (ImGuiMCP::Checkbox((GetUIString("HotReloadOnHotkey") + "##HotReloadOnHotkey").c_str(),
                           &g_hotReloadOnHotkey))
        changed = true;
    std::string currentLabel;
    for (auto& option : kKeyCodeOptions)
        if (option.code == g_hotReloadKeyCode) currentLabel = KeyCodeLabel(option);
    std::string preview = !currentLabel.empty()
                              ? currentLabel
                              : std::format("0x{:X}", g_hotReloadKeyCode);
    ImGuiMCP::BeginDisabled(!g_hotReloadOnHotkey);
    ImGuiMCP::Text("%s", GetUIString("HotReloadKeyLabel").c_str());
    ImGuiMCP::SameLine();
    ImGuiMCP::SetNextItemWidth(160.0f);
    if (ImGuiMCP::BeginCombo("##HotReloadKeyCombo", preview.c_str())) {
        for (auto& option : kKeyCodeOptions) {
            if (ImGuiMCP::Selectable(KeyCodeLabel(option).c_str(), option.code == g_hotReloadKeyCode)) {
                g_hotReloadKeyCode = option.code;
                changed = true;
            }
        }
        ImGuiMCP::EndCombo();
    }
    if (ImGuiMCP::Checkbox((GetUIString("HotReloadRequireShift") + "##HotReloadRequireShift").c_str(),
                           &g_hotReloadRequireShift))
        changed = true;
    ImGuiMCP::EndDisabled();
    if (changed) SaveSettings();
}
constexpr const char* kEffectivePath = "Data/SKSE/Plugins/DynamicAttributes/effective.json";
constexpr const char* kHudEffectivePath =
    "Data/SKSE/Plugins/DynamicAttributes/hud-effective.json";
// Shown instead of any invented number when the Writer has not published
// live effective values for this session (no save loaded yet, or the file
// predates this game start).
std::string EffectiveUnavailable() { return GetUIString("EffectiveUnavailable"); }
// DLL load time in file-clock terms. An effective file older than this
// (minus a small grace for plugin load order) belongs to a previous game
// session and is treated as stale, however recent it looks on the clock.
const std::filesystem::file_time_type g_sessionFileTime =
    std::filesystem::file_time_type::clock::now();

std::ofstream g_log;
std::string Timestamp() {
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%H:%M:%S", &tm);
    return buf;
}
void Log(const std::string& msg) {
    if (!g_log.is_open()) {
        std::error_code ec;
        std::filesystem::create_directories("Data/SKSE/Plugins/DynamicAttributes", ec);
        g_log.open(kLogPath, std::ios::app);
    }
    if (g_log.is_open()) {
        g_log << "[" << Timestamp() << "] " << msg << "\n";
        g_log.flush();
    }
    if (auto* console = RE::ConsoleLog::GetSingleton()) console->Print(msg.c_str());
}

std::string Trim(const std::string& s) {
    auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}
template <std::size_t N>
void CopyBuf(char (&buf)[N], const std::string& s) {
    std::snprintf(buf, N, "%s", s.c_str());
}
std::string GetStr(const Json& j, const char* key, const std::string& fallback = "") {
    if (j.is_object() && j.contains(key) && j[key].is_string()) return j[key].get<std::string>();
    return fallback;
}
double GetNum(const Json& j, const char* key, double fallback = 0.0) {
    if (j.is_object() && j.contains(key) && j[key].is_number()) return j[key].get<double>();
    return fallback;
}
bool GetBool(const Json& j, const char* key, bool fallback = false) {
    if (j.is_object() && j.contains(key) && j[key].is_boolean()) return j[key].get<bool>();
    return fallback;
}
Json GetObj(const Json& j, const char* key) {
    if (j.is_object() && j.contains(key) && j[key].is_object()) return j[key];
    return Json::object();
}
bool ParseHexColor(const std::string& s, float rgb[3]) {
    if (s.size() != 7 || s[0] != '#') return false;
    for (int i = 1; i < 7; ++i)
        if (!std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
    auto ch = [&](int i) { return std::stoi(s.substr(i, 2), nullptr, 16) / 255.0f; };
    rgb[0] = ch(1);
    rgb[1] = ch(3);
    rgb[2] = ch(5);
    return true;
}
std::string FormatHexColor(const float rgb[3]) {
    auto ch = [](float v) {
        return static_cast<int>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
    };
    return std::format("#{:02X}{:02X}{:02X}", ch(rgb[0]), ch(rgb[1]), ch(rgb[2]));
}

// ---- Attribute files, real paths under MO2/USVFS () ----------
// Measured 16 Dec 2026, game open: a NEW attribute JSON created externally
// in the mod folder is invisible to directory_iterator on the virtual
// Data/.../Attributes path (the USVFS tree is built at launch), and a new
// file created externally in the MO2 overwrite IS enumerated there but
// opens EMPTY through the virtual path (Writer/HUD WARNING bad JSON
// "attempting to parse an empty input", real file intact at 2085 bytes).
// Editing an already-mapped file works, which is why this only bites
// creation. Fix: resolve the REAL directories behind the virtual path with
// GetFinalPathNameByHandle (not one of the USVFS hooks) on files that are
// already mapped (our log/effective snapshot in the overwrite, the ini and
// the enumerated attribute files in the mod folder), then scan those real
// directories directly and merge by filename. Priority mirrors MO2:
// overwrite (30) over mod folder (20) over the virtual listing (10), so an
// Editor save (virtual write, lands in the overwrite) still wins over the
// shipped preset, and a file created by the Editor, in the mod folder or
// in the overwrite all enter on the next reload without restarting.
// Without MO2 the real path is the game's own Data folder and the merge is
// a no-op duplicate of the virtual listing.
struct AttrFileRef {
    std::string name;                 // e.g. vigor.json
    std::filesystem::path path;       // path to open (real when known)
    int priority = 0;
    std::string source;               // virtual | real-mod | real-overwrite
};
std::filesystem::path RealPathOfVirtual(const std::filesystem::path& vp) {
    HANDLE h = ::CreateFileW(vp.wstring().c_str(), GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    wchar_t buf[4096];
    DWORD n = ::GetFinalPathNameByHandleW(h, buf, 4096,
                                          FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    ::CloseHandle(h);
    if (n == 0 || n >= 4096) return {};
    std::wstring w(buf, n);
    if (w.rfind(L"\\\\?\\UNC\\", 0) == 0) w = L"\\\\" + w.substr(8);
    else if (w.rfind(L"\\\\?\\", 0) == 0) w = w.substr(4);
    return std::filesystem::path(w);
}
std::string LowerAscii(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// a NEW mod folder created while the game runs is not in
// the USVFS tree built at launch and has no mapped anchor file, so the
// anchor-only discovery above could never see its ini/Attributes.
// Discover it from MO2 itself: derive the MO2 base directory from a
// real anchor path (.../overwrite/... or .../mods/<name>/...), find
// the instance whose ModOrganizer.ini base_directory matches it to get
// selected_profile, then read profiles/<profile>/modlist.txt on every
// collect/refresh and scan each ENABLED mod for
// SKSE/Plugins/DynamicAttributes. modlist.txt lists highest priority
// first, so priority = 90000 - line index; overwrite stays above all
// mods, the launch-mapped known mod and the virtual listing below.
// Only mods that actually have a DynamicAttributes folder are added,
// so creating that folder (or the whole mod folder + a modlist entry)
// with the game open is picked up on the next menu-open/hotkey
// trigger, and removing/disabling it drops it again.
constexpr int kPrioOverwrite = 100000;
constexpr int kPrioModlistBase = 90000;
constexpr int kPrioKnownMod = 20;
std::string TrimMo2(std::string s) {
    auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}
std::string NormPathKey(std::string s) {
    for (auto& c : s) if (c == '/') c = '\\';
    while (s.size() > 3 && s.back() == '\\') s.pop_back();
    return LowerAscii(s);
}
std::filesystem::path Mo2BaseFromAnchor(const std::filesystem::path& anchorDir) {
    std::vector<std::filesystem::path> parts;
    for (auto& p : anchorDir) parts.push_back(p);
    for (std::size_t i = 1; i < parts.size(); ++i) {
        std::string comp = LowerAscii(parts[i].string());
        if (comp != "overwrite" && comp != "mods") continue;
        std::filesystem::path base;
        for (std::size_t j = 0; j < i; ++j) base /= parts[j];
        std::error_code ec;
        if (std::filesystem::is_directory(base / "profiles", ec) &&
            std::filesystem::is_directory(base / "mods", ec))
            return base;
    }
    return {};
}
std::string g_mo2ModlistSig;
std::filesystem::path g_mo2BaseCache;
std::filesystem::path g_mo2ModlistCache;
std::string g_mo2ProfileCache;
bool ResolveMo2Modlist(const std::map<std::string, std::pair<std::filesystem::path, int>>& anchors) {
    if (!g_mo2ModlistCache.empty()) return true;
    std::filesystem::path base;
    for (auto& [key, dirPrio] : anchors) {
        base = Mo2BaseFromAnchor(dirPrio.first);
        if (!base.empty()) break;
    }
    if (base.empty()) return false;
    // %LOCALAPPDATA%/ModOrganizer/<instance>/ModOrganizer.ini carries
    // base_directory + selected_profile for each MO2 instance.
    const char* local = std::getenv("LOCALAPPDATA");
    if (!local) return false;
    std::error_code ec;
    std::filesystem::path instances = std::filesystem::path(local) / "ModOrganizer";
    for (auto& e : std::filesystem::directory_iterator(instances, ec)) {
        if (!e.is_directory(ec)) continue;
        std::ifstream f(e.path() / "ModOrganizer.ini");
        if (!f.is_open()) continue;
        std::string instBase, profile, line;
        while (std::getline(f, line)) {
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = TrimMo2(line.substr(0, eq));
            std::string v = TrimMo2(line.substr(eq + 1));
            if (k == "base_directory") instBase = v;
            else if (k == "selected_profile") {
                // Qt writes @ByteArray(My Mod Teste) or a plain value.
                const std::string pre = "@ByteArray(";
                if (v.rfind(pre, 0) == 0 && !v.empty() && v.back() == ')')
                    v = v.substr(pre.size(), v.size() - pre.size() - 1);
                profile = v;
            }
        }
        if (!instBase.empty() && !profile.empty() &&
            NormPathKey(instBase) == NormPathKey(base.string())) {
            g_mo2BaseCache = base;
            g_mo2ProfileCache = profile;
            g_mo2ModlistCache = base / "profiles" / profile / "modlist.txt";
            Log(std::format("[DAF Editor] MO2 discovery: base={} profile='{}' modlist={}",
                            base.string(), profile, g_mo2ModlistCache.string()));
            return true;
        }
    }
    static bool denounced = false;
    if (!denounced) {
        denounced = true;
        Log(std::format("[DAF Editor] WARNING: MO2 base {} found from anchor but no "
                        "ModOrganizer.ini instance matches it; new-mod discovery off",
                        base.string()));
    }
    return false;
}
// Enabled mods with a DynamicAttributes folder, as Attributes dirs with
// MO2-order priorities. Re-reads modlist.txt every call (trigger-paced,
// never per frame): a mod folder/entry created with the game open
// enters on the next trigger, a removed/disabled one leaves.
std::map<std::string, std::pair<std::filesystem::path, int>> ScanModlistAttrDirs(
    const std::map<std::string, std::pair<std::filesystem::path, int>>& anchors) {
    std::map<std::string, std::pair<std::filesystem::path, int>> out;
    g_mo2ModlistSig.clear();
    if (!ResolveMo2Modlist(anchors)) return out;
    std::error_code ec;
    auto ml = g_mo2ModlistCache;
    g_mo2ModlistSig = "modlist|" + LowerAscii(ml.string()) + "|" +
        (std::filesystem::is_regular_file(ml, ec)
             ? std::to_string(std::filesystem::file_size(ml, ec)) + "|" +
                   std::to_string(std::filesystem::last_write_time(ml, ec)
                                      .time_since_epoch().count())
             : std::string("missing")) + ";";
    std::ifstream f(ml);
    if (!f.is_open()) return out;
    std::string line;
    int index = 0;
    int enabled = 0;
    while (std::getline(f, line)) {
        ++index;
        line = TrimMo2(line);
        if (line.size() < 2 || line[0] != '+') continue;  // enabled only
        std::string name = TrimMo2(line.substr(1));
        if (name.empty() || name.find('/') != std::string::npos ||
            name.find('\\') != std::string::npos || name == ".." || name == ".")
            continue;
        if (name.size() > 10 &&
            LowerAscii(name.substr(name.size() - 10)) == "_separator")
            continue;
        ++enabled;
        auto dyn = g_mo2BaseCache / "mods" / name / "SKSE" / "Plugins" /
                   "DynamicAttributes";
        std::error_code dec;
        if (!std::filesystem::is_directory(dyn, dec)) continue;
        auto attrs = dyn / "Attributes";
        out[LowerAscii(attrs.string())] = {attrs, kPrioModlistBase - index};
    }
    static std::string loggedScan;
    std::string scan = std::format("enabled={} withDynamicAttributes={}", enabled, out.size());
    if (scan != loggedScan) {
        loggedScan = scan;
        Log(std::format("[DAF Editor] MO2 modlist scan profile='{}' {}", g_mo2ProfileCache, scan));
    }
    return out;
}
// Real DynamicAttributes directories behind the virtual path, best
// priority kept: overwrite anchors (log/effective snapshots) p30, the
// mapped ini p20. Editor calls are user-paced, so probe each time
// instead of caching; a directory created later is then seen.
std::map<std::string, std::pair<std::filesystem::path, int>> RealIniDirs() {
    std::map<std::string, std::pair<std::filesystem::path, int>> dirs;
    auto add = [&](std::filesystem::path dir, int prio) {
        if (dir.empty()) return;
        std::string key = LowerAscii(dir.string());
        auto it = dirs.find(key);
        if (it == dirs.end() || prio > it->second.second) dirs[key] = {dir, prio};
    };
    auto probeParent = [&](const char* virtualPath, int prio) {
        auto real = RealPathOfVirtual(virtualPath);
        if (!real.empty()) add(real.parent_path(), prio);
    };
    probeParent(kLogPath, kPrioOverwrite);
    probeParent(kEffectivePath, kPrioOverwrite);
    probeParent(kHudEffectivePath, kPrioOverwrite);
    probeParent(kIniPath, kPrioKnownMod);
    // enabled mods from the active profile modlist.txt,
    // so a mod folder created with the game open is seen here too.
    // Scan returns Attributes dirs; ini dirs are their parents.
    for (auto& [key, dirPrio] : ScanModlistAttrDirs(dirs))
        add(dirPrio.first.parent_path(), dirPrio.second);
    return dirs;
}
std::filesystem::path ResolveIniPath() {
    std::filesystem::path best;
    int bestPrio = -1;
    for (auto& [key, dirPrio] : RealIniDirs()) {
        auto cand = dirPrio.first / "DynamicAttributes.ini";
        std::error_code ec;
        if (std::filesystem::is_regular_file(cand, ec) && dirPrio.second > bestPrio) {
            best = cand;
            bestPrio = dirPrio.second;
        }
    }
    return best.empty() ? std::filesystem::path(kIniPath) : best;
}
std::string IniCandidatesSignature() {
    auto dirs = RealIniDirs();
    std::vector<std::string> parts;
    if (dirs.empty()) {
        std::error_code ec;
        std::filesystem::path ini(kIniPath);
        parts.push_back(std::string("ini|virtual|") +
                        (std::filesystem::exists(ini, ec)
                             ? std::to_string(std::filesystem::file_size(ini, ec)) + "|" +
                                   std::to_string(std::filesystem::last_write_time(ini, ec)
                                                      .time_since_epoch()
                                                      .count())
                             : std::string("missing")));
    }
    for (auto& [key, dirPrio] : dirs) {
        auto cand = dirPrio.first / "DynamicAttributes.ini";
        std::error_code ec;
        parts.push_back("ini|" + LowerAscii(cand.string()) + "|" +
                        (std::filesystem::is_regular_file(cand, ec)
                             ? std::to_string(std::filesystem::file_size(cand, ec)) + "|" +
                                   std::to_string(std::filesystem::last_write_time(cand, ec)
                                                      .time_since_epoch()
                                                      .count())
                             : std::string("missing")));
    }
    std::sort(parts.begin(), parts.end());
    std::string sig;
    for (auto& s : parts) sig += s + ";";
    return sig;
}
std::string g_attrCandidateSig;
std::vector<AttrFileRef> CollectAttributeFiles(bool allCandidates = false) {
    std::error_code ec;
    std::vector<AttrFileRef> candidates;
    auto consider = [&](const std::filesystem::path& p, int prio, const char* source) {
        if (LowerAscii(p.extension().string()) != ".json") return;
        candidates.push_back({p.filename().string(), p, prio, source});
    };
    std::vector<std::filesystem::path> virtualFiles;
    for (auto& e : std::filesystem::directory_iterator(kAttrDir, ec)) {
        virtualFiles.push_back(e.path());
        consider(e.path(), 10, "virtual");
    }
    // Real directories behind the virtual path, deduped, best priority kept.
    std::map<std::string, std::pair<std::filesystem::path, int>> realDirs;
    auto addRealDir = [&](std::filesystem::path dir, int prio) {
        if (dir.empty()) return;
        std::string key = LowerAscii(dir.string());
        auto it = realDirs.find(key);
        if (it == realDirs.end() || prio > it->second.second)
            realDirs[key] = {dir, prio};
    };
    auto probeParentAttrs = [&](const char* virtualPath, int prio) {
        auto real = RealPathOfVirtual(virtualPath);
        if (!real.empty()) addRealDir(real.parent_path() / "Attributes", prio);
    };
        probeParentAttrs(kLogPath, kPrioOverwrite);
    probeParentAttrs(kEffectivePath, kPrioOverwrite);
    probeParentAttrs(kHudEffectivePath, kPrioOverwrite);
    probeParentAttrs("Data/SKSE/Plugins/DynamicAttributes/DynamicAttributes.ini", kPrioKnownMod);
    for (auto& vp : virtualFiles) {
        auto real = RealPathOfVirtual(vp);
        if (!real.empty()) addRealDir(real.parent_path(), kPrioKnownMod);
    }
    for (auto& [key, dirPrio] : ScanModlistAttrDirs(realDirs))
        addRealDir(dirPrio.first, dirPrio.second);
    for (auto& [key, dirPrio] : realDirs) {
        const char* source = dirPrio.second >= kPrioOverwrite ? "real-overwrite"
                             : dirPrio.second >= 80000 ? "real-modlist" : "real-mod";
        std::error_code dec;
        for (auto& e : std::filesystem::directory_iterator(dirPrio.first, dec))
            if (e.is_regular_file(dec)) consider(e.path(), dirPrio.second, source);
    }
    // Signature over EVERY candidate, so creating/editing/deleting a file
    // in any of the real directories triggers the existing hot-reload even
    // when a higher-priority copy shadows it.
    {
        std::vector<std::string> parts;
        for (auto& c : candidates) {
            std::error_code sec;
            parts.push_back(c.name + "|" + LowerAscii(c.path.string()) + "|" +
                            std::to_string(std::filesystem::file_size(c.path, sec)) + "|" +
                            std::to_string(std::filesystem::last_write_time(c.path, sec)
                                               .time_since_epoch()
                                               .count()));
        }
        std::sort(parts.begin(), parts.end());
        g_attrCandidateSig = g_mo2ModlistSig;
        for (auto& s : parts) g_attrCandidateSig += s + ";";
    }
    static std::string loggedDirs;
    {
        std::string dirs;
        for (auto& [key, dirPrio] : realDirs)
            dirs += " " + dirPrio.first.string() + "(p" + std::to_string(dirPrio.second) + ")";
        if (dirs != loggedDirs) {
            loggedDirs = dirs;
            Log(std::format("[DAF Editor] attribute real dirs (USVFS new-file bypass):{}",
                            dirs.empty() ? " none, virtual only" : dirs));
        }
    }
    if (allCandidates) return candidates;
    std::map<std::string, AttrFileRef> best;
    for (auto& c : candidates) {
        std::string key = LowerAscii(c.name);
        auto it = best.find(key);
        if (it == best.end() || c.priority > it->second.priority) best[key] = c;
    }
    std::vector<AttrFileRef> out;
    for (auto& [key, ref] : best) out.push_back(ref);
    std::sort(out.begin(), out.end(),
              [](const AttrFileRef& x, const AttrFileRef& y) { return x.name < y.name; });
    return out;
}
std::string AttributeFilesSignature() {
    CollectAttributeFiles();
    return g_attrCandidateSig;
}

// ---- Live effective values (Writer effective.json / HUD hud-effective.json)
// Both files are written by the other DLLs; the exact container shape is
// theirs, so parsing is deliberately tolerant: attributes may live under
// the root, attributes/attrs/items/effective/data, as an id-keyed object
// or as an array of {id, ...}. Values may sit directly on the attribute
// node or under effective/values. Anything unrecognized is simply absent,
// never guessed.
// ---- Derived attribute formula () ---------------------
// value.derived = {sources: [{var, source}, ...], formula}; each var is the
// permanent value of its source attribute. Legacy {source, formula} with
// the single variable x migrates to sources=[{var:"x", source}] on read.
// Grammar: numbers, variables, + - * /, parentheses, unary minus, and
// min(a,b) max(a,b) clamp(v,lo,hi) floor ceil round sqrt pow(a,b).
// Same parser copied in Writer and Editor so validation matches runtime.
namespace DerivedExpr {
using Vars = std::map<std::string, double>;
bool IsFunctionName(const std::string& n) {
    return n == "min" || n == "max" || n == "clamp" || n == "floor" ||
           n == "ceil" || n == "round" || n == "sqrt" || n == "pow";
}
bool IsValidVarName(const std::string& n) {
    if (n.empty() || n.size() > 32 || IsFunctionName(n)) return false;
    if (!std::isalpha(static_cast<unsigned char>(n[0])) && n[0] != '_') return false;
    for (char c : n)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') return false;
    return true;
}
std::string NormalizeVar(std::string n) {
    std::string out;
    for (char c : n)
        if (c != ' ' && c != '\t')
            out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}
struct Parser {
    const char* p;
    const Vars* vars;
    std::string error;
    int depth = 0;
    void Skip() { while (*p == ' ' || *p == '\t') ++p; }
    bool Eat(char c) {
        Skip();
        if (*p == c) { ++p; return true; }
        return false;
    }
    bool Fail(const std::string& msg) {
        if (error.empty()) error = msg;
        return false;
    }
    bool Expr(double& out) {
        if (!Term(out)) return false;
        while (true) {
            if (Eat('+')) { double r; if (!Term(r)) return false; out += r; }
            else if (Eat('-')) { double r; if (!Term(r)) return false; out -= r; }
            else return true;
        }
    }
    bool Term(double& out) {
        if (!Unary(out)) return false;
        while (true) {
            if (Eat('*')) { double r; if (!Unary(r)) return false; out *= r; }
            else if (Eat('/')) {
                double r; if (!Unary(r)) return false;
                if (r == 0.0) return Fail(GetUIString("FormulaDivisionByZero"));
                out /= r;
            } else return true;
        }
    }
    bool Unary(double& out) {
        if (++depth > 64) { --depth; return Fail(GetUIString("FormulaTooDeep")); }
        bool ok;
        if (Eat('-')) { ok = Unary(out); out = -out; }
        else if (Eat('+')) ok = Unary(out);
        else ok = Primary(out);
        --depth;
        return ok;
    }
    bool Args(std::vector<double>& args) {
        if (!Eat('(')) return Fail(GetUIString("FormulaExpectedParenAfterFunction"));
        if (Eat(')')) return true;
        while (true) {
            double v;
            if (!Expr(v)) return false;
            args.push_back(v);
            if (Eat(',')) continue;
            if (Eat(')')) return true;
            return Fail(GetUIString("FormulaExpectedCommaOrParen"));
        }
    }
    bool Primary(double& out) {
        Skip();
        if (Eat('(')) {
            if (!Expr(out)) return false;
            if (!Eat(')')) return Fail(GetUIString("FormulaExpectedCloseParen"));
            return true;
        }
        if (std::isdigit(static_cast<unsigned char>(*p)) || *p == '.') {
            char* end = nullptr;
            out = std::strtod(p, &end);
            if (end == p) return Fail(GetUIString("FormulaBadNumber"));
            p = end;
            return true;
        }
        if (std::isalpha(static_cast<unsigned char>(*p)) || *p == '_') {
            std::string name;
            while (std::isalnum(static_cast<unsigned char>(*p)) || *p == '_')
                name += static_cast<char>(std::tolower(static_cast<unsigned char>(*p++)));
            auto vit = vars->find(name);
            if (vit != vars->end()) { out = vit->second; return true; }
            if (!IsFunctionName(name))
                return Fail(FormatUIString("FormulaVarNoSource", name));
            std::vector<double> a;
            if (!Args(a)) return false;
            auto need = [&](std::size_t n) {
                return a.size() == n ||
                       Fail(FormatUIString("FormulaArgCount", name, n, a.size()));
            };
            if (name == "min") { if (!need(2)) return false; out = std::min(a[0], a[1]); }
            else if (name == "max") { if (!need(2)) return false; out = std::max(a[0], a[1]); }
            else if (name == "clamp") {
                if (!need(3)) return false;
                out = std::min(std::max(a[0], a[1]), a[2]);
            }
            else if (name == "floor") { if (!need(1)) return false; out = std::floor(a[0]); }
            else if (name == "ceil") { if (!need(1)) return false; out = std::ceil(a[0]); }
            else if (name == "round") { if (!need(1)) return false; out = std::round(a[0]); }
            else if (name == "sqrt") {
                if (!need(1)) return false;
                if (a[0] < 0.0) return Fail(GetUIString("FormulaSqrtNegative"));
                out = std::sqrt(a[0]);
            }
            else if (name == "pow") { if (!need(2)) return false; out = std::pow(a[0], a[1]); }
            return true;
        }
        return Fail(*p ? FormatUIString("FormulaUnexpectedChar", *p) : GetUIString("FormulaUnexpectedEnd"));
    }
};
// Evaluate with the named variables bound. False + error on parse error,
// a variable without a source, division by zero, sqrt of negative, or a
// non-finite result; caller keeps the last valid target.
bool Eval(const std::string& formula, const Vars& vars, double& out, std::string& error) {
    if (formula.empty()) { error = GetUIString("EmptyFormula"); return false; }
    Parser ps{formula.c_str(), &vars, "", 0};
    if (!ps.Expr(out)) { error = ps.error; return false; }
    ps.Skip();
    if (*ps.p) { error = FormatUIString("FormulaTrailing", *ps.p); return false; }
    if (!std::isfinite(out)) { error = GetUIString("FormulaNotFinite"); return false; }
    return true;
}
// Parse-only validation: structure, names and variable binding, without
// rejecting formulas that only divide by zero at some values (e.g. 100/a).
bool Validate(const std::string& formula, const std::vector<std::string>& varNames,
              std::string& error) {
    Vars dummy;
    for (auto& v : varNames) dummy[NormalizeVar(v)] = 1.0;
    double out = 0.0;
    if (Eval(formula, dummy, out, error)) return true;
    // A value-dependent failure at the dummy values still proves the
    // formula parses; only structural errors block saving.
    if (error == GetUIString("FormulaDivisionByZero") ||
        error == GetUIString("FormulaSqrtNegative") ||
        error == GetUIString("FormulaNotFinite")) {
        error.clear();
        return true;
    }
    return false;
}
}  // namespace DerivedExpr

struct EffectiveAttr {
    bool hasDisplayName = false;
    std::string displayName;
    bool hasBase = false;
    double base = 0.0;
    bool hasRegenRate = false;
    double regenRate = 0.0;
    bool hasRegenDelay = false;
    double regenDelay = 0.0;
    bool hasRegenFixed = false;
    bool regenFixed = false;
    bool hasGain = false;
    double gain = 0.0;
    // Override state as reported by the Writer: -1 unknown, 0 inherited,
    // 1 override. Only used to warn when the Writer still reflects the
    // previous saved state; the attribute file itself is authoritative
    // for editing.
    int repDisplayName = -1;
    int repBase = -1;
    int repRegenRate = -1;
    int repRegenDelay = -1;
    int repRegenFixed = -1;
    int repGain = -1;
    // Live derived state from the Writer () + permanent value,
    // used for the formula preview when this attribute is a source.
    bool hasPermanent = false;
    double permanent = 0.0;
    bool hasCurrent = false;
    double current = 0.0;
    bool hasDerived = false;
    std::string derivedSource;
    std::string derivedFormula;
    bool hasDerivedX = false;
    double derivedX = 0.0;
    bool hasDerivedTarget = false;
    double derivedTarget = 0.0;
    struct DerivedSourceValue {
        std::string var;
        std::string source;
        bool hasValue = false;
        double value = 0.0;
    };
    std::vector<DerivedSourceValue> derivedSources;
    // Live effect state from the Writer (effects cut).
    struct EffectStateInfo {
        std::string id;
        std::string status;
        std::string error;
        bool hasComputed = false;
        double computed = 0.0;
        bool hasSourceValue = false;
        double sourceValue = 0.0;
        double appliedDelta = 0.0;
        double totalSpent = 0.0;
        bool thresholdActive = false;
        std::string shoutName;
        bool shoutBlocked = false;
        bool hasNextShoutCost = false;
        double nextShoutCost = 0.0;
    };
    std::vector<EffectStateInfo> effectStates;
};
// Discovery published by the Writer in effective.json: every named
// ActorValue (vanilla + AVG, ours and other mods'), entry points with
// donor counts, and AVG TOML declarations. Dropdowns are built from
// this, never from a hardcoded catalogue.
struct DiscoveredAV {
    int index = -1;
    std::string name;
    std::string fullName;
    int effectSettings = 0;
};
struct DiscoveredEntryPoint {
    int index = -1;
    std::string name;
    int donorEntries = 0;
    std::vector<std::string> parameters;  // condition tabs, in order
};
struct DiscoveredConditionFunction {
    int index = -1;
    std::string name;
    int donorUses = 0;
};
struct DiscoveredGlobal {
    std::string editorID;
    double value = 0.0;
    bool constant = false;
};
std::vector<DiscoveredAV> g_discoveredAVs;
std::vector<DiscoveredEntryPoint> g_discoveredEntryPoints;
std::vector<DiscoveredConditionFunction> g_discoveredConditionFunctions;
std::vector<DiscoveredGlobal> g_discoveredGlobals;
// Condition parameter forms discovered by the Writer from the load
// order, by category (keywords, perks, factions, races, magicEffects,
// spells, quests, formLists). EditorID is the value stored in JSON.
struct DiscoveredForm {
    std::string editorID;
    std::string name;
    std::uint32_t formID = 0;
};
std::map<std::string, std::vector<DiscoveredForm>> g_discoveredForms;
std::vector<std::pair<std::string, std::string>> g_avgDeclared;  // name, file
std::string g_shoutDiscovery;  // equipped shout + per-word recovery, live
int g_characterLevel = 0;  // from effective.json, 0 = unknown
struct HudEffectiveSurface {
    bool present = false;
    bool hasX = false;
    double x = 0.0;
    bool hasY = false;
    double y = 0.0;
    bool hasWidth = false;
    double width = 0.0;
    bool hasHeight = false;
    double height = 0.0;
    std::string color;  // #RRGGBB when reported
    bool hasVisible = false;
    bool visible = false;
};
struct HudEffectiveAttr {
    HudEffectiveSurface main;
    HudEffectiveSurface skills;
};
std::map<std::string, EffectiveAttr> g_effective;
std::map<std::string, HudEffectiveAttr> g_hudEffective;
bool g_effectiveAvailable = false;
bool g_hudEffectiveAvailable = false;

const Json* ChildObj(const Json& j, const char* key) {
    if (j.is_object() && j.contains(key) && j[key].is_object()) return &j[key];
    return nullptr;
}
bool LookupNum(const Json& j, std::initializer_list<const char*> keys, double& out) {
    if (!j.is_object()) return false;
    for (const char* k : keys)
        if (j.contains(k) && j[k].is_number()) {
            out = j[k].get<double>();
            return true;
        }
    return false;
}
bool LookupBool(const Json& j, std::initializer_list<const char*> keys, bool& out) {
    if (!j.is_object()) return false;
    for (const char* k : keys)
        if (j.contains(k) && j[k].is_boolean()) {
            out = j[k].get<bool>();
            return true;
        }
    return false;
}
bool LookupStr(const Json& j, std::initializer_list<const char*> keys, std::string& out) {
    if (!j.is_object()) return false;
    for (const char* k : keys)
        if (j.contains(k) && j[k].is_string() && !j[k].get<std::string>().empty()) {
            out = j[k].get<std::string>();
            return true;
        }
    return false;
}
// Collect id -> attribute node from any of the tolerated container shapes.
void CollectAttrNodes(const Json& root, std::map<std::string, Json>& out) {
    static const std::set<std::string> kReserved = {
        "schemaVersion", "generatedAt", "timestamp", "revision", "attributes",
        "attrs",         "items",       "effective", "data",     "hud",
        "surfaces",      "overrides",   "override",  "version",  "session"};
    std::vector<const Json*> containers{&root};
    for (const char* k : {"attributes", "attrs", "items", "effective", "data", "hud"})
        if (root.is_object() && root.contains(k)) containers.push_back(&root[k]);
    for (const Json* c : containers) {
        if (c->is_array()) {
            for (auto& item : *c) {
                if (!item.is_object()) continue;
                std::string id = GetStr(item, "id");
                if (id.empty()) id = GetStr(item, "avgName");
                if (!id.empty() && !out.count(id)) out[id] = item;
            }
        } else if (c->is_object()) {
            std::string ownId = GetStr(*c, "id");
            if (!ownId.empty() && !out.count(ownId)) out[ownId] = *c;
            for (auto it = c->begin(); it != c->end(); ++it) {
                if (!it.value().is_object() || kReserved.count(it.key())) continue;
                if (!out.count(it.key())) out[it.key()] = it.value();
            }
        }
    }
}
// -1 unknown, 0 inherited, 1 override, from a Writer overrides node.
int ReportedOverride(const Json& node, std::initializer_list<const char*> flatKeys,
                     const char* groupKey, const char* leafKey) {
    const Json* ov = nullptr;
    for (const char* k : {"overrides", "override", "isOverride", "overridden"})
        if (auto* p = ChildObj(node, k)) {
            ov = p;
            break;
        }
    if (!ov) return -1;
    auto read = [](const Json& v) -> int {
        if (v.is_boolean()) return v.get<bool>() ? 1 : 0;
        if (v.is_string()) {
            std::string s = v.get<std::string>();
            if (s == "override" || s == "defined" || s == "user") return 1;
            if (s == "inherited" || s == "herdado") return 0;
        }
        return -1;
    };
    for (const char* k : flatKeys)
        if (ov->contains(k)) {
            int r = read((*ov)[k]);
            if (r >= 0) return r;
        }
    if (groupKey && leafKey)
        if (auto* g = ChildObj(*ov, groupKey); g && g->contains(leafKey))
            return read((*g)[leafKey]);
    return -1;
}
EffectiveAttr ParseEffectiveAttr(const Json& node) {
    EffectiveAttr e;
    const Json* src = &node;
    if (auto* p = ChildObj(node, "effective")) src = p;
    else if (auto* p = ChildObj(node, "values")) src = p;
    e.hasDisplayName = LookupStr(*src, {"displayName", "name", "label"}, e.displayName);
    if (auto* v = ChildObj(*src, "value"))
        e.hasBase = LookupNum(*v, {"base", "effectiveBase", "max", "maximum"}, e.base);
    if (!e.hasBase)
        e.hasBase = LookupNum(*src, {"base", "effectiveBase", "max", "maximum"}, e.base);
    const Json* regen = ChildObj(*src, "regen");
    if (regen) {
        e.hasRegenRate =
            LookupNum(*regen, {"ratePercentOfMaxPerSecond", "rate", "regenRate"}, e.regenRate);
        e.hasRegenDelay = LookupNum(*regen, {"delaySeconds", "delay"}, e.regenDelay);
        e.hasRegenFixed = LookupBool(*regen, {"fixed"}, e.regenFixed);
    }
    if (!e.hasRegenRate) e.hasRegenRate = LookupNum(*src, {"regenRate"}, e.regenRate);
    if (!e.hasRegenDelay) e.hasRegenDelay = LookupNum(*src, {"regenDelay"}, e.regenDelay);
    if (!e.hasRegenFixed) e.hasRegenFixed = LookupBool(*src, {"regenFixed"}, e.regenFixed);
    if (auto* lu = ChildObj(*src, "levelUp"))
        e.hasGain = LookupNum(*lu, {"gain"}, e.gain);
    if (!e.hasGain) e.hasGain = LookupNum(*src, {"gain"}, e.gain);
    e.repDisplayName = ReportedOverride(node, {"displayName"}, nullptr, nullptr);
    e.repBase = ReportedOverride(node, {"base", "value.base"}, "value", "base");
    e.repRegenRate = ReportedOverride(
        node, {"regenRate", "regen.ratePercentOfMaxPerSecond", "ratePercentOfMaxPerSecond"},
        "regen", "ratePercentOfMaxPerSecond");
    e.repRegenDelay = ReportedOverride(node, {"regenDelay", "regen.delaySeconds"}, "regen",
                                       "delaySeconds");
    e.repRegenFixed =
        ReportedOverride(node, {"regenFixed", "regen.fixed"}, "regen", "fixed");
    e.repGain = ReportedOverride(node, {"gain", "levelUp.gain"}, "levelUp", "gain");
    e.hasPermanent = LookupNum(*src, {"permanent"}, e.permanent);
    e.hasCurrent = LookupNum(*src, {"current"}, e.current);
    const Json* der = ChildObj(node, "derived");
    if (!der) der = ChildObj(*src, "derived");
    if (der) {
        e.hasDerived = true;
        e.derivedSource = GetStr(*der, "source");
        e.derivedFormula = GetStr(*der, "formula");
        e.hasDerivedX = LookupNum(*der, {"x"}, e.derivedX);
        e.hasDerivedTarget = LookupNum(*der, {"target"}, e.derivedTarget);
        if (der->contains("sources") && (*der)["sources"].is_array())
            for (auto& item : (*der)["sources"]) {
                if (!item.is_object()) continue;
                EffectiveAttr::DerivedSourceValue dsv;
                dsv.var = GetStr(item, "var");
                dsv.source = GetStr(item, "source");
                dsv.hasValue = LookupNum(item, {"value"}, dsv.value);
                e.derivedSources.push_back(dsv);
            }
    }
    if (node.contains("effects") && node["effects"].is_array())
        for (auto& item : node["effects"]) {
            if (!item.is_object()) continue;
            EffectiveAttr::EffectStateInfo st;
            st.id = GetStr(item, "id");
            st.status = GetStr(item, "status");
            st.error = GetStr(item, "error");
            st.hasComputed = LookupNum(item, {"computed"}, st.computed);
            st.hasSourceValue = LookupNum(item, {"sourceValue"}, st.sourceValue);
            LookupNum(item, {"appliedDelta"}, st.appliedDelta);
            LookupNum(item, {"totalSpent"}, st.totalSpent);
            LookupBool(item, {"thresholdActive"}, st.thresholdActive);
            st.shoutName = GetStr(item, "shoutName");
            LookupBool(item, {"shoutBlocked"}, st.shoutBlocked);
            st.hasNextShoutCost =
                LookupNum(item, {"nextShoutCost"}, st.nextShoutCost);
            e.effectStates.push_back(st);
        }
    return e;
}
HudEffectiveSurface ParseHudSurface(const Json& node) {
    HudEffectiveSurface s;
    s.present = true;
    s.hasX = LookupNum(node, {"x", "offsetX", "left"}, s.x);
    s.hasY = LookupNum(node, {"y", "offsetY", "top"}, s.y);
    if (auto* p = ChildObj(node, "position")) {
        if (!s.hasX) s.hasX = LookupNum(*p, {"x", "offsetX", "left"}, s.x);
        if (!s.hasY) s.hasY = LookupNum(*p, {"y", "offsetY", "top"}, s.y);
    }
    s.hasWidth = LookupNum(node, {"width", "w"}, s.width);
    s.hasHeight = LookupNum(node, {"height", "h"}, s.height);
    if (auto* p = ChildObj(node, "size")) {
        if (!s.hasWidth) s.hasWidth = LookupNum(*p, {"width", "w"}, s.width);
        if (!s.hasHeight) s.hasHeight = LookupNum(*p, {"height", "h"}, s.height);
    }
    LookupStr(node, {"color", "colorHex"}, s.color);
    if (s.color.empty())
        if (auto* p = ChildObj(node, "color")) LookupStr(*p, {"hex", "color"}, s.color);
    s.hasVisible = LookupBool(node, {"visible", "shown"}, s.visible);
    return s;
}
HudEffectiveAttr ParseHudEffectiveAttr(const Json& node) {
    HudEffectiveAttr h;
    const Json* surfaces = ChildObj(node, "surfaces");
    const Json* hud = ChildObj(node, "hud");
    auto find = [&](const char* key, const char* altKey) -> const Json* {
        if (auto* p = ChildObj(node, key)) return p;
        if (surfaces)
            if (auto* p = ChildObj(*surfaces, key)) return p;
        if (hud) {
            if (auto* p = ChildObj(*hud, key)) return p;
            if (auto* hs = ChildObj(*hud, "surfaces"))
                if (auto* p = ChildObj(*hs, key)) return p;
        }
        if (altKey)
            if (auto* p = ChildObj(node, altKey)) return p;
        return nullptr;
    };
    if (auto* p = find("main", "hudMain")) h.main = ParseHudSurface(*p);
    if (auto* p = find("skills", "hudSkills")) h.skills = ParseHudSurface(*p);
    // A bare surface node (position/size at attribute level) is the main HUD.
    if (!h.main.present && (node.contains("x") || node.contains("position") ||
                            node.contains("width")))
        h.main = ParseHudSurface(node);
    return h;
}
struct EffectiveFileStamp {
    bool exists = false;
    std::filesystem::file_time_type mtime{};
    std::uintmax_t size = 0;
    bool operator==(const EffectiveFileStamp& o) const {
        return exists == o.exists && size == o.size && (!exists || mtime == o.mtime);
    }
};
EffectiveFileStamp StampOf(const char* path) {
    EffectiveFileStamp s;
    std::error_code ec;
    s.exists = std::filesystem::exists(path, ec);
    if (s.exists) {
        s.mtime = std::filesystem::last_write_time(path, ec);
        if (ec) s.exists = false;
        s.size = std::filesystem::file_size(path, ec);
        if (ec) s.size = 0;
    }
    return s;
}
// Fresh = written in this game session. A file from a previous session is
// stale even if it is minutes old; the Writer rewrites it once a save is
// loaded. 60s grace covers plugin load order within this session.
bool StampFresh(const EffectiveFileStamp& s) {
    return s.exists && s.mtime >= g_sessionFileTime - std::chrono::seconds(60);
}
// Re-read both effective files when they changed. Throttled to 2s unless
// forced, so Render can call it every frame. Never touches attribute
// edit state: unsaved changes survive a refresh.
void RefreshEffective(bool force = false) {
    static std::chrono::steady_clock::time_point lastCheck{};
    static std::optional<EffectiveFileStamp> lastEff, lastHud;
    auto now = std::chrono::steady_clock::now();
    if (!force && now - lastCheck < std::chrono::seconds(2)) return;
    lastCheck = now;
    auto effStamp = StampOf(kEffectivePath);
    if (force || !lastEff || !(*lastEff == effStamp)) {
        lastEff = effStamp;
        g_effective.clear();
        g_effectiveAvailable = false;
        if (StampFresh(effStamp)) {
            try {
                std::ifstream f(kEffectivePath);
                Json root = Json::parse(f);
                std::map<std::string, Json> nodes;
                CollectAttrNodes(root, nodes);
                for (auto& [id, node] : nodes) g_effective[id] = ParseEffectiveAttr(node);
                g_discoveredAVs.clear();
                g_discoveredEntryPoints.clear();
                g_discoveredConditionFunctions.clear();
                g_discoveredGlobals.clear();
                g_discoveredForms.clear();
                g_avgDeclared.clear();
                if (root.contains("actorValues") && root["actorValues"].is_array())
                    for (auto& item : root["actorValues"]) {
                        if (!item.is_object()) continue;
                        DiscoveredAV d;
                        d.index = static_cast<int>(GetNum(item, "index", -1));
                        d.name = GetStr(item, "name");
                        d.fullName = GetStr(item, "fullName");
                        d.effectSettings =
                            static_cast<int>(GetNum(item, "effectSettings", 0));
                        if (!d.name.empty()) g_discoveredAVs.push_back(d);
                    }
                if (root.contains("entryPoints") && root["entryPoints"].is_array())
                    for (auto& item : root["entryPoints"]) {
                        if (!item.is_object()) continue;
                        DiscoveredEntryPoint d;
                        d.index = static_cast<int>(GetNum(item, "index", -1));
                        d.name = GetStr(item, "name");
                        d.donorEntries =
                            static_cast<int>(GetNum(item, "donorEntries", 0));
                        if (item.contains("parameters") &&
                            item["parameters"].is_array())
                            for (auto& prm : item["parameters"])
                                if (prm.is_object())
                                    d.parameters.push_back(GetStr(prm, "name"));
                        g_discoveredEntryPoints.push_back(d);
                    }
                if (root.contains("conditionFunctions") &&
                    root["conditionFunctions"].is_array())
                    for (auto& item : root["conditionFunctions"]) {
                        if (!item.is_object()) continue;
                        DiscoveredConditionFunction d;
                        d.index = static_cast<int>(GetNum(item, "index", -1));
                        d.name = GetStr(item, "name");
                        d.donorUses =
                            static_cast<int>(GetNum(item, "donorUses", 0));
                        if (!d.name.empty())
                            g_discoveredConditionFunctions.push_back(d);
                    }
                if (root.contains("globals") && root["globals"].is_array())
                    for (auto& item : root["globals"]) {
                        if (!item.is_object()) continue;
                        DiscoveredGlobal d;
                        d.editorID = GetStr(item, "editorID");
                        d.value = GetNum(item, "value", 0.0);
                        d.constant = GetBool(item, "constant", false);
                        if (!d.editorID.empty()) g_discoveredGlobals.push_back(d);
                    }
                if (root.contains("conditionForms") &&
                    root["conditionForms"].is_object())
                    for (auto& [cat, arr] : root["conditionForms"].items()) {
                        if (!arr.is_array()) continue;
                        auto& out = g_discoveredForms[cat];
                        for (auto& item : arr) {
                            if (!item.is_array() || item.size() < 3) continue;
                            DiscoveredForm d;
                            if (item[0].is_string())
                                d.editorID = item[0].get<std::string>();
                            if (item[1].is_string())
                                d.name = item[1].get<std::string>();
                            if (item[2].is_number())
                                d.formID = item[2].get<std::uint32_t>();
                            if (!d.editorID.empty()) out.push_back(d);
                        }
                    }
                if (root.contains("avgDeclared") && root["avgDeclared"].is_array())
                    for (auto& item : root["avgDeclared"]) {
                        if (!item.is_object()) continue;
                        g_avgDeclared.emplace_back(GetStr(item, "name"),
                                                   GetStr(item, "file"));
                    }
                g_characterLevel =
                    static_cast<int>(GetNum(root, "characterLevel", 0));
                g_shoutDiscovery.clear();
                if (auto* sc = ChildObj(root, "shoutConsumer")) {
                    std::string name = GetStr(*sc, "equippedShout");
                    std::string vars;
                    if (sc->contains("variations") &&
                        (*sc)["variations"].is_array())
                        for (auto& v : (*sc)["variations"]) {
                            if (!vars.empty()) vars += "/";
                            vars += std::format(
                                "{:.0f}", GetNum(v, "recoveryTime", 0.0));
                        }
                    if (!name.empty())
                        g_shoutDiscovery = FormatUIString(
                            "EffectShoutDiscovery", name, vars,
                            std::format("{:.2f}",
                                        GetNum(*sc, "shoutRecoveryMult", 1.0)));
                }
                if (!g_discoveredAVs.empty())
                    Log(std::format("[DAF Editor] discovery: {} actor values, {} entry "
                                    "points, {} AVG declarations",
                                    g_discoveredAVs.size(),
                                    g_discoveredEntryPoints.size(),
                                    g_avgDeclared.size()));
                for (auto& [id, e] : g_effective)
                    if (e.hasDisplayName || e.hasBase || e.hasRegenRate || e.hasRegenDelay ||
                        e.hasRegenFixed || e.hasGain)
                        g_effectiveAvailable = true;
                Log(std::format("[DAF Editor] effective.json: {} attributes", g_effective.size()));
            } catch (const std::exception& ex) {
                Log(std::format("[DAF Editor] WARNING: effective.json unreadable: {}",
                                ex.what()));
            }
        }
    }
    auto hudStamp = StampOf(kHudEffectivePath);
    if (force || !lastHud || !(*lastHud == hudStamp)) {
        lastHud = hudStamp;
        g_hudEffective.clear();
        g_hudEffectiveAvailable = false;
        if (StampFresh(hudStamp)) {
            try {
                std::ifstream f(kHudEffectivePath);
                Json root = Json::parse(f);
                std::map<std::string, Json> nodes;
                CollectAttrNodes(root, nodes);
                for (auto& [id, node] : nodes) g_hudEffective[id] = ParseHudEffectiveAttr(node);
                for (auto& [id, h] : g_hudEffective)
                    if (h.main.present || h.skills.present) g_hudEffectiveAvailable = true;
                Log(std::format("[DAF Editor] hud-effective.json: {} attributes",
                                g_hudEffective.size()));
            } catch (const std::exception& ex) {
                Log(std::format("[DAF Editor] WARNING: hud-effective.json unreadable: {}",
                                ex.what()));
            }
        }
    }
}

struct DerivedSource {
    char var[32] = "";
    char source[128] = "";
};

// hud.surfaces.main / hud.surfaces.skills (schema v2). Visibility and
// placement are independent per surface; manual values are kept while a
// surface is in auto mode so switching back restores them.
struct SurfaceMain {
    bool visible = true;
    std::string mode = "auto";  // auto | manual
    std::string anchor = "health";
    int offsetX = 0;
    int offsetY = 0;
    int width = 0;   // 0 = inherit cloned meter size
    int height = 0;  // 0 = inherit
};
struct SurfaceSkills {
    bool visible = true;
    std::string mode = "auto";  // auto | manual
    int order = 0;              // stack order, used in both modes
    int offsetX = 0;
    int offsetY = 0;
    int width = 0;  // 0 = inherit
};

struct EffectSourceEdit {
    char var[32] = "";
    char source[128] = "";
    std::string read = "permanent";
};
// One effects[] entry as edited in the Effects tab. Mirrors the Writer
// schema; nothing here is a preset, defaults are only the empty shape a
// new entry starts from and validation blocks saving until it is filled.
struct EffectEdit {
    char id[64] = "";
    std::string kind = "passive";  // passive|threshold|spend|gate
    bool enabled = true;
    std::string source;            // empty = owner attribute
    std::string read = "permanent";
    std::vector<EffectSourceEdit> sources;
    char formula[256] = "";
    std::string roundMode = "none";
    std::string target;
    std::string targetType = "avDelta";  // avDelta|entryPoint|globalDelta
    std::string entryFunction = "multiply";
    struct ConditionEdit {
        int tab = 0;
        char function[96] = "";
        char param[128] = "";
        char param2[128] = "";
        std::string paramType = "auto";  // auto|form|actorValue|int
        bool orFlag = false;
        std::string op = "==";
        float value = 1.0f;
    };
    std::vector<ConditionEdit> conditions;
    bool hasEnterBelow = false;
    float enterBelow = 25.0f;
    bool hasExitAbove = false;
    float exitAbove = 35.0f;
    bool hasEnterAbove = false;
    float enterAbove = 75.0f;
    bool hasExitBelow = false;
    float exitBelow = 65.0f;
    float minSeconds = 0.0f;
    std::string consumer;
    float costScale = 1.0f;
    float gateMin = 1.0f;
    bool suppressRegen = true;
};

struct Attr {
    Json raw;  // whole file, so unknown fields survive a save untouched
    std::string file;  // file name inside kAttrDir
    bool synthetic = false;  // vanilla entry with no file yet; created on save
    std::string id;
    int revision = 0;
    std::string kind;  // "avg" | "vanilla" (read-only)
    std::string avgName;
    int vanillaIndex = -1;
    std::string type = "pool";  // read-only for now, only pool is implemented
    // Inheritable fields: ov* = definido por voce (value written on save),
    // !ov* = herdado (null written on save, buffer is only a seed for the
    // moment the user assumes the override and is never saved as-is).
    char displayName[128] = "";
    bool ovDisplayName = false;
    char description[512] = "";
    bool hadDescription = false;
    float base = 100.0f;
    bool ovBase = false;
    // Derived base (): replaces Base as the target while on;
    // the Base value is kept in the file for when it is switched off.
    bool derived = false;
    std::vector<DerivedSource> derivedSources;
    char derivedFormula[256] = "";
    float regenRate = 0.0f;  // % of max per second, or flat points if fixed
    bool ovRegenRate = false;
    float regenDelay = 0.0f;
    bool ovRegenDelay = false;
    bool regenFixed = false;
    bool ovRegenFixed = false;
    bool appears = true;
    float gain = 10.0f;
    bool ovGain = false;
    char gainFormula[256] = "";  // levelUp.gainFormula, empty = flat gain
    // Buffer values at load, to tell a never-touched seed (reseed from the
    // live effective value when assuming an override) from a value the
    // user already typed (keep it across herdado/definido toggles).
    std::string seedDisplayName;
    float seedBase = 100.0f;
    float seedRegenRate = 0.0f;
    float seedRegenDelay = 0.0f;
    bool seedRegenFixed = false;
    float seedGain = 10.0f;
    std::vector<EffectEdit> effects;
    SurfaceMain mainHud;
    SurfaceSkills skillsHud;
    std::string cloneFrom;  // empty = same as anchor (main surface art)
    char colorHex[16] = "";
    float colorRGB[3] = {1.0f, 1.0f, 1.0f};
    std::string visibility = "whenNotFull";  // main surface: always | whenNotFull
    std::string snapshot;  // editable state at load, for the dirty marker
};

std::vector<Attr> g_attrs;
std::vector<std::string> g_loadErrors;
int g_selected = -1;
std::string g_status;
bool g_reloadArmed = false;
char g_newId[64] = "";
char g_newName[128] = "";
char g_newFlatId[64] = "";
char g_newFlatName[128] = "";
float g_newFlatValue = 10.0f;
// Inline result of the last Create click, shown right under the button:
// the top-of-tab status line is too far from the form to be noticed, and
// LoadAll() after a successful create overwrites it anyway.
std::string g_createFeedback;
bool g_createFeedbackError = false;
std::string g_createFlatFeedback;
bool g_createFlatFeedbackError = false;
std::string g_flatSelectedId;
std::string g_effectsSelectedId;
std::string g_deleteId;
bool g_deleteOpenPending = false;  // OpenPopup must run in Render root ID scope
bool g_deleteConfirmed = false;

std::string DerivedDescribe(const Attr& a) {
    std::string s;
    for (auto& ds : a.derivedSources)
        s += std::format("{}={},", Trim(ds.var), Trim(ds.source));
    if (!s.empty()) s.pop_back();
    return std::format("{}:'{}'", s, Trim(a.derivedFormula));
}
const Attr* FindAttrForSource(const std::string& source) {
    for (auto& other : g_attrs)
        if (other.id == source || (!other.avgName.empty() && other.avgName == source))
            return &other;
    return nullptr;
}
bool IsKnownSourceAlias(const std::string& source) {
    std::string low = source;
    for (auto& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return low == "health" || low == "magicka" || low == "mana" || low == "stamina" ||
           low == "carryweight";
}
std::string SnapshotOf(const Attr& a) {
    // Override flags are part of the state: flipping herdado/definido is a
    // change even when the number stays the same, and an inherited buffer
    // seed is not (it is never written).
    std::string s = std::format(
        "{}:{}|{}|{}:{:.4f}|{}:{:.4f}|{}:{:.4f}|{}:{}|{}|{}:{:.4f}|"
        "main:{}:{}:{}:{}:{}:{}:{}|skills:{}:{}:{}:{}:{}:{}|{}|{}|{}",
        a.ovDisplayName, a.ovDisplayName ? a.displayName : "", a.description, a.ovBase,
        a.ovBase ? a.base : 0.0f, a.ovRegenRate, a.ovRegenRate ? a.regenRate : 0.0f,
        a.ovRegenDelay, a.ovRegenDelay ? a.regenDelay : 0.0f, a.ovRegenFixed,
        a.ovRegenFixed && a.regenFixed, a.appears, a.ovGain, a.ovGain ? a.gain : 0.0f,
        a.mainHud.visible, a.mainHud.mode, a.mainHud.anchor, a.mainHud.offsetX,
        a.mainHud.offsetY, a.mainHud.width, a.mainHud.height, a.skillsHud.visible,
        a.skillsHud.mode, a.skillsHud.order, a.skillsHud.offsetX, a.skillsHud.offsetY,
        a.skillsHud.width, a.cloneFrom, a.colorHex, a.visibility);
    if (a.derived)
        s += "|derived:" + DerivedDescribe(a);
    else
        s += "|derived:off";
    s += "|gainFormula:" + Trim(a.gainFormula);
    for (auto& e : a.effects) {
        s += std::format(
            "|fx:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}",
            Trim(e.id), e.kind, e.enabled, e.source, e.read, Trim(e.formula),
            e.roundMode, e.target, e.targetType, e.entryFunction,
            e.hasEnterBelow ? std::format("{:.3f}", e.enterBelow) : "-",
            e.hasExitAbove ? std::format("{:.3f}", e.exitAbove) : "-",
            e.hasEnterAbove ? std::format("{:.3f}", e.enterAbove) : "-",
            e.hasExitBelow ? std::format("{:.3f}", e.exitBelow) : "-",
            e.minSeconds, e.consumer, e.costScale, e.gateMin, e.suppressRegen);
        for (auto& ds : e.sources)
            s += std::format("|fxsrc:{}={}:{}", Trim(ds.var), Trim(ds.source), ds.read);
        for (auto& c : e.conditions)
            s += std::format("|fxcond:{}:{}:{}:{}:{}:{}:{}:{:.4f}", c.tab,
                             Trim(c.function), Trim(c.param), Trim(c.param2),
                             c.paramType, c.orFlag, c.op, c.value);
    }
    return s;
}
const EffectiveAttr* EffectiveFor(const Attr& a) {
    auto it = g_effective.find(a.id);
    if (it != g_effective.end()) return &it->second;
    if (!a.avgName.empty()) {
        it = g_effective.find(a.avgName);
        if (it != g_effective.end()) return &it->second;
    }
    return nullptr;
}
const HudEffectiveAttr* HudEffectiveFor(const Attr& a) {
    auto it = g_hudEffective.find(a.id);
    if (it != g_hudEffective.end()) return &it->second;
    if (!a.avgName.empty()) {
        it = g_hudEffective.find(a.avgName);
        if (it != g_hudEffective.end()) return &it->second;
    }
    return nullptr;
}
std::string CapitalizedId(const std::string& id) {
    if (id.empty()) return id;
    std::string s = id;
    s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
    return s;
}
// What the list/title shows: the override name, else the live effective
// (inherited) name, else the id. Never an invented name.
std::string DisplayLabel(const Attr& a) {
    if (a.ovDisplayName && a.displayName[0]) return a.displayName;
    if (auto* e = EffectiveFor(a); e && e->hasDisplayName) return e->displayName;
    if (a.displayName[0]) return a.displayName;
    return CapitalizedId(a.id);
}
bool IsDirty(const Attr& a) { return SnapshotOf(a) != a.snapshot; }
bool AnyDirty() {
    for (auto& a : g_attrs)
        if (IsDirty(a)) return true;
    return false;
}

void LoadAll(const std::string& keepSelectedId = "") {
    std::string wanted = keepSelectedId;
    if (wanted.empty() && g_selected >= 0 && g_selected < static_cast<int>(g_attrs.size()))
        wanted = g_attrs[g_selected].id;
    g_attrs.clear();
    g_loadErrors.clear();
    g_reloadArmed = false;
    RefreshEffective(true);  // seeds inherited buffers, never edit state
    auto files = CollectAttributeFiles();
    for (auto& ref : files) {
        const auto& p = ref.path;
        try {
            Json j;
            {
                std::ifstream f(p);
                if (!f.is_open()) throw std::runtime_error(GetUIString("CannotOpenFile"));
                j = Json::parse(f);
            }
            if (!j.is_object()) throw std::runtime_error(GetUIString("RootNotObject"));
            Attr a;
            a.raw = j;
            a.file = ref.name;
            a.id = GetStr(j, "id", std::filesystem::path(ref.name).stem().string());
            a.revision = static_cast<int>(GetNum(j, "revision", 0));
            Json ident = GetObj(j, "identity");
            a.kind = GetStr(ident, "kind", "avg");
            a.avgName = GetStr(ident, "avgName");
            a.vanillaIndex = static_cast<int>(GetNum(ident, "vanillaIndex", -1));
            a.type = GetStr(j, "type", "pool");
            // Schema v2 inheritable fields: a present non-null value is an
            // override, null/missing is herdado. Legacy (pre-v2) vanilla
            // files stored preset numbers that were never applied to the
            // pools, so they migrate to herdado instead of suddenly
            // overriding other mods; a non-empty legacy displayName was a
            // real rename and stays an override. Legacy AVG fields are the
            // attribute definition and stay overrides. Empty displayName
            // and vanilla base 0 were the old "keep original" sentinels.
            int schemaVersion = static_cast<int>(GetNum(j, "schemaVersion", 1));
            bool legacyVanilla = a.kind == "vanilla" && schemaVersion < 2;
            auto isValue = [](const Json& obj, const char* key) {
                return obj.is_object() && obj.contains(key) && !obj[key].is_null();
            };
            const EffectiveAttr* eff = EffectiveFor(a);
            std::string fileName = GetStr(j, "displayName");
            a.ovDisplayName = isValue(j, "displayName") && j["displayName"].is_string() &&
                              !Trim(fileName).empty();
            CopyBuf(a.displayName,
                    a.ovDisplayName ? fileName
                    : eff && eff->hasDisplayName
                        ? eff->displayName
                        : (a.kind == "vanilla" ? CapitalizedId(a.id) : fileName));
            a.hadDescription = j.contains("description");
            CopyBuf(a.description, GetStr(j, "description"));
            Json value = GetObj(j, "value");
            double fileBase = GetNum(value, "base", 0.0);
            a.ovBase = !legacyVanilla && isValue(value, "base") && value["base"].is_number() &&
                       !(a.kind == "vanilla" && fileBase == 0.0);
            a.base = a.ovBase ? static_cast<float>(fileBase)
                     : eff && eff->hasBase ? static_cast<float>(eff->base)
                                           : 100.0f;
            if (value.is_object() && value.contains("derived") &&
                value["derived"].is_object()) {
                a.derived = true;
                const Json& der = value["derived"];
                CopyBuf(a.derivedFormula, GetStr(der, "formula"));
                if (der.contains("sources") && der["sources"].is_array()) {
                    for (auto& item : der["sources"]) {
                        if (!item.is_object()) continue;
                        DerivedSource ds;
                        CopyBuf(ds.var, DerivedExpr::NormalizeVar(
                                            GetStr(item, "var", GetStr(item, "name"))));
                        CopyBuf(ds.source, GetStr(item, "source"));
                        a.derivedSources.push_back(ds);
                    }
                } else if (der.contains("sources") && der["sources"].is_object()) {
                    for (auto it = der["sources"].begin(); it != der["sources"].end();
                         ++it) {
                        if (!it.value().is_string()) continue;
                        DerivedSource ds;
                        CopyBuf(ds.var, DerivedExpr::NormalizeVar(it.key()));
                        CopyBuf(ds.source, it.value().get<std::string>());
                        a.derivedSources.push_back(ds);
                    }
                }
                if (a.derivedSources.empty()) {
                    // Legacy single-source shape: {source, formula} in x.
                    std::string src = Trim(GetStr(der, "source"));
                    if (!src.empty()) {
                        DerivedSource ds;
                        CopyBuf(ds.var, std::string("x"));
                        CopyBuf(ds.source, src);
                        a.derivedSources.push_back(ds);
                    }
                }
            }
            Json regen = GetObj(j, "regen");
            a.ovRegenRate = !legacyVanilla && isValue(regen, "ratePercentOfMaxPerSecond") &&
                            regen["ratePercentOfMaxPerSecond"].is_number();
            a.regenRate =
                a.ovRegenRate
                    ? static_cast<float>(GetNum(regen, "ratePercentOfMaxPerSecond", 0.0))
                : eff && eff->hasRegenRate ? static_cast<float>(eff->regenRate)
                                           : 0.0f;
            a.ovRegenDelay = !legacyVanilla && isValue(regen, "delaySeconds") &&
                             regen["delaySeconds"].is_number();
            a.regenDelay = a.ovRegenDelay
                               ? static_cast<float>(GetNum(regen, "delaySeconds", 0.0))
                           : eff && eff->hasRegenDelay
                               ? static_cast<float>(eff->regenDelay)
                               : 0.0f;
            a.ovRegenFixed = !legacyVanilla && isValue(regen, "fixed") &&
                             regen["fixed"].is_boolean();
            a.regenFixed = a.ovRegenFixed ? GetBool(regen, "fixed", false)
                           : eff && eff->hasRegenFixed ? eff->regenFixed
                                                       : false;
            Json lu = GetObj(j, "levelUp");
            a.appears = GetBool(lu, "appears", true);
            a.ovGain = !legacyVanilla && isValue(lu, "gain") && lu["gain"].is_number();
            a.gain = a.ovGain ? static_cast<float>(GetNum(lu, "gain", 10.0))
                     : eff && eff->hasGain ? static_cast<float>(eff->gain)
                                           : 10.0f;
            if (j.contains("effects") && j["effects"].is_array())
                for (auto& item : j["effects"]) {
                    if (!item.is_object()) continue;
                    EffectEdit e;
                    CopyBuf(e.id, GetStr(item, "id"));
                    e.kind = GetStr(item, "kind", "passive");
                    e.enabled = GetBool(item, "enabled", true);
                    Json srcObj = GetObj(item, "source");
                    if (!srcObj.empty()) {
                        e.source = GetStr(srcObj, "attribute", GetStr(srcObj, "source"));
                        e.read = GetStr(srcObj, "read", "permanent");
                    } else if (item.contains("source") && item["source"].is_string()) {
                        e.source = item["source"].get<std::string>();
                    }
                    if (item.contains("read") && item["read"].is_string())
                        e.read = item["read"].get<std::string>();
                    if (item.contains("sources") && item["sources"].is_array())
                        for (auto& si : item["sources"]) {
                            if (!si.is_object()) continue;
                            EffectSourceEdit ds;
                            CopyBuf(ds.var, DerivedExpr::NormalizeVar(
                                                GetStr(si, "var", GetStr(si, "name"))));
                            CopyBuf(ds.source,
                                    GetStr(si, "source", GetStr(si, "attribute")));
                            ds.read = GetStr(si, "read", "permanent");
                            e.sources.push_back(ds);
                        }
                    CopyBuf(e.formula, GetStr(item, "formula"));
                    e.roundMode = GetStr(item, "round", "none");
                    e.target = GetStr(item, "target");
                    e.targetType = GetStr(item, "targetType", "avDelta");
                    e.entryFunction = GetStr(item, "entryFunction", "multiply");
                    auto optF = [&](const char* k, bool& has, float& v) {
                        if (item.contains(k) && item[k].is_number()) {
                            has = true;
                            v = static_cast<float>(item[k].get<double>());
                        }
                    };
                    optF("enterBelow", e.hasEnterBelow, e.enterBelow);
                    optF("exitAbove", e.hasExitAbove, e.exitAbove);
                    optF("enterAbove", e.hasEnterAbove, e.enterAbove);
                    optF("exitBelow", e.hasExitBelow, e.exitBelow);
                    e.minSeconds = static_cast<float>(GetNum(item, "minSeconds", 0.0));
                    e.consumer = GetStr(item, "consumer");
                    Json costObj = GetObj(item, "cost");
                    e.costScale = static_cast<float>(
                        GetNum(item, "costScale", GetNum(costObj, "scale", 1.0)));
                    Json gateObj = GetObj(item, "gate");
                    e.gateMin = static_cast<float>(
                        GetNum(item, "gateMin", GetNum(gateObj, "min", 1.0)));
                    e.suppressRegen = GetBool(item, "suppressRegen", true);
                    if (item.contains("conditions") && item["conditions"].is_array())
                        for (auto& ci : item["conditions"]) {
                            if (!ci.is_object()) continue;
                            EffectEdit::ConditionEdit c;
                            c.tab = static_cast<int>(GetNum(ci, "tab", 0));
                            CopyBuf(c.function, GetStr(ci, "function"));
                            if (ci.contains("param") && ci["param"].is_number())
                                CopyBuf(c.param, std::format("{}", static_cast<long long>(GetNum(ci, "param", 0))));
                            else
                                CopyBuf(c.param, GetStr(ci, "param"));
                            if (ci.contains("param2") && ci["param2"].is_number())
                                CopyBuf(c.param2, std::format("{}", static_cast<long long>(GetNum(ci, "param2", 0))));
                            else
                                CopyBuf(c.param2, GetStr(ci, "param2"));
                            c.paramType = GetStr(ci, "paramType", "auto");
                            c.orFlag = GetBool(ci, "or", false);
                            c.op = GetStr(ci, "op", "==");
                            c.value = static_cast<float>(GetNum(ci, "value", 1.0));
                            e.conditions.push_back(c);
                        }
                    if (e.kind == "threshold" && !item.contains("read") &&
                        !srcObj.contains("read"))
                        e.read = "percent";
                    a.effects.push_back(e);
                }
            CopyBuf(a.gainFormula, GetStr(lu, "gainFormula"));
            a.seedDisplayName = a.displayName;
            a.seedBase = a.base;
            a.seedRegenRate = a.regenRate;
            a.seedRegenDelay = a.regenDelay;
            a.seedRegenFixed = a.regenFixed;
            a.seedGain = a.gain;
            Json hud = GetObj(j, "hud");
            a.cloneFrom = GetStr(hud, "cloneFrom");
            CopyBuf(a.colorHex, GetStr(hud, "color"));
            ParseHexColor(a.colorHex, a.colorRGB);
            a.visibility = GetStr(hud, "visibility", "whenNotFull");
            // Surfaces (v2), legacy hud.* as fallback. A legacy AVG bar was
            // placed by anchor+offset, so it migrates to main/manual with
            // its exact placement; a legacy vanilla meter was native, so
            // it migrates to main/auto. Legacy kind=hidden hid the only
            // bar there was, so it hides both surfaces until re-enabled.
            Json surfaces = GetObj(hud, "surfaces");
            Json mainS = GetObj(surfaces, "main");
            Json skillsS = GetObj(surfaces, "skills");
            bool legacyHidden = GetStr(hud, "kind", "bar") == "hidden";
            auto surfBool = [](const Json& s, const char* key, bool fallback) {
                return s.contains(key) && s[key].is_boolean() ? s[key].get<bool>()
                                                               : fallback;
            };
            auto surfNum = [](const Json& s, const char* key, double fallback) {
                return s.contains(key) && s[key].is_number() ? s[key].get<double>()
                                                              : fallback;
            };
            a.mainHud.visible = surfBool(mainS, "visible", !legacyHidden);
            a.mainHud.mode = GetStr(mainS, "mode",
                                    a.kind == "avg" && !hud.empty() ? "manual" : "auto");
            a.mainHud.anchor =
                GetStr(mainS, "anchor", GetStr(hud, "anchor", "health"));
            a.mainHud.offsetX = static_cast<int>(std::lround(
                surfNum(mainS, "offsetX", GetNum(hud, "offsetX", 0.0))));
            a.mainHud.offsetY = static_cast<int>(std::lround(
                surfNum(mainS, "offsetY", GetNum(hud, "offsetY", 0.0))));
            a.mainHud.width = static_cast<int>(
                std::lround(surfNum(mainS, "width", GetNum(hud, "width", 0.0))));
            a.mainHud.height = static_cast<int>(
                std::lround(surfNum(mainS, "height", GetNum(hud, "height", 0.0))));
            a.skillsHud.visible = surfBool(skillsS, "visible", !legacyHidden);
            a.skillsHud.mode = GetStr(skillsS, "mode", "auto");
            a.skillsHud.order = static_cast<int>(
                surfNum(skillsS, "order", GetNum(hud, "order", 0.0)));
            a.skillsHud.offsetX =
                static_cast<int>(std::lround(surfNum(skillsS, "offsetX", 0.0)));
            a.skillsHud.offsetY =
                static_cast<int>(std::lround(surfNum(skillsS, "offsetY", 0.0)));
            a.skillsHud.width =
                static_cast<int>(std::lround(surfNum(skillsS, "width", 0.0)));
            a.snapshot = SnapshotOf(a);
            g_attrs.push_back(std::move(a));
        } catch (const std::exception& ex) {
            // A broken file is shown and left alone, never overwritten.
            std::string err = std::format("{}: {}", ref.name, ex.what());
            g_loadErrors.push_back(err);
            Log(std::format("[DAF Editor] WARNING: bad JSON {}", err));
        }
    }
    // Health/Magicka/Stamina always appear, with the same controls as AVG
    // attributes. If no file defines one yet, synthesize it in memory
    // with every inheritable field herdado; the file is only created if
    // the user actually saves a change. Matched by id or vanilla index so
    // an existing definition under another id is never duplicated.
    static const struct {
        const char* id;
        int vanillaIndex;
        int order;
    } kVanilla[] = {{"health", 24, 0}, {"magicka", 25, 1}, {"stamina", 26, 2}};
    for (auto& v : kVanilla) {
        bool exists = false;
        for (auto& a : g_attrs)
            if (a.id == v.id || (a.kind == "vanilla" && a.vanillaIndex == v.vanillaIndex))
                exists = true;
        if (exists) continue;
        Attr a;
        a.synthetic = true;
        a.file = std::string(v.id) + ".json";
        a.id = v.id;
        a.kind = "vanilla";
        a.vanillaIndex = v.vanillaIndex;
        const EffectiveAttr* eff = EffectiveFor(a);
        CopyBuf(a.displayName,
                eff && eff->hasDisplayName ? eff->displayName : CapitalizedId(a.id));
        if (eff && eff->hasBase) a.base = static_cast<float>(eff->base);
        if (eff && eff->hasRegenRate) a.regenRate = static_cast<float>(eff->regenRate);
        if (eff && eff->hasRegenDelay) a.regenDelay = static_cast<float>(eff->regenDelay);
        if (eff && eff->hasRegenFixed) a.regenFixed = eff->regenFixed;
        if (eff && eff->hasGain) a.gain = static_cast<float>(eff->gain);
        a.seedDisplayName = a.displayName;
        a.seedBase = a.base;
        a.seedRegenRate = a.regenRate;
        a.seedRegenDelay = a.regenDelay;
        a.seedRegenFixed = a.regenFixed;
        a.seedGain = a.gain;
        a.mainHud.visible = true;
        a.mainHud.mode = "auto";
        a.mainHud.anchor = v.id;
        a.skillsHud.visible = true;
        a.skillsHud.mode = "auto";
        a.skillsHud.order = v.order;
        a.snapshot = SnapshotOf(a);
        g_attrs.push_back(std::move(a));
    }
    // Vanilla pools first (Health, Magicka, Stamina), then AVG by id.
    std::stable_sort(g_attrs.begin(), g_attrs.end(), [](const Attr& x, const Attr& y) {
        int kx = x.kind == "vanilla" ? 0 : 1;
        int ky = y.kind == "vanilla" ? 0 : 1;
        if (kx != ky) return kx < ky;
        if (kx == 0) return x.vanillaIndex < y.vanillaIndex;
        return x.id < y.id;
    });
    g_selected = g_attrs.empty() ? -1 : 0;
    for (int i = 0; i < static_cast<int>(g_attrs.size()); ++i)
        if (g_attrs[i].id == wanted) g_selected = i;
    g_status = FormatUIString(
        "AttributesLoaded", g_attrs.size(),
        g_effectiveAvailable ? std::string() : GetUIString("NoEffectiveYetSuffix"));
    Log(std::format("[DAF Editor] listed {} attributes ({} bad files, effective={})",
                    g_attrs.size(), g_loadErrors.size(), g_effectiveAvailable));
    for (auto& a : g_attrs)
        Log(std::format(
            "[DAF Editor] row id={} rev={} kind={} avgName={} vanilla={} synthetic={} "
            "display='{}'({}) base={:.1f}({}) derived={} regen={:.2f}({})/delay={:.2f}({})/fixed={}({}) "
            "appears={} gain={:.1f}({}) main[vis={} {} anchor={} offset=({},{}) size={}x{}] "
            "skills[vis={} {} order={} offset=({},{}) width={}] clone={} color={} visibility={}",
            a.id, a.revision, a.kind, a.avgName, a.vanillaIndex, a.synthetic,
            DisplayLabel(a), a.ovDisplayName ? "definido" : "herdado", a.base,
            a.ovBase ? "definido" : "herdado",
            a.derived ? DerivedDescribe(a) : std::string("none"),
            a.regenRate,
            a.ovRegenRate ? "definido" : "herdado", a.regenDelay,
            a.ovRegenDelay ? "definido" : "herdado", a.regenFixed,
            a.ovRegenFixed ? "definido" : "herdado", a.appears, a.gain,
            a.ovGain ? "definido" : "herdado", a.mainHud.visible, a.mainHud.mode,
            a.mainHud.anchor, a.mainHud.offsetX, a.mainHud.offsetY, a.mainHud.width,
            a.mainHud.height, a.skillsHud.visible, a.skillsHud.mode, a.skillsHud.order,
            a.skillsHud.offsetX, a.skillsHud.offsetY, a.skillsHud.width,
            a.cloneFrom.empty() ? "(anchor)" : a.cloneFrom, a.colorHex, a.visibility));
}

// Sane limits, checked before any write. Returns every problem found.
// Generic formula variable namespace (same list the Writer reserves):
// level, attrLevel/permanent/current/percent/base of the attribute the
// formula belongs to (for effects: the source), gain, regenRate,
// regenDelay. Documented in the insert-variable dropdown labels.
const std::vector<std::string>& ReservedVars() {
    static const std::vector<std::string> kVars = {
        "a", "level", "attrLevel", "permanent", "perm", "maxv", "current",
        "cur", "percent", "pct", "base", "gain", "regenRate", "regenDelay"};
    return kVars;
}
bool IsReservedVar(const std::string& var) {
    for (auto& r : ReservedVars())
        if (r == var) return true;
    return false;
}
std::vector<std::string> Validate(const Attr& a) {
    std::vector<std::string> errs;
    auto finite = [&](float v, const char* what) {
        if (!std::isfinite(v)) errs.push_back(FormatUIString("NotANumber", what));
    };
    // Only override (definido por voce) values are validated. A herdado
    // field holds no user value, so it can never block saving another
    // field, whatever seed sits in its buffer.
    std::string name = Trim(a.displayName);
    if (a.ovDisplayName && name.empty())
        errs.push_back(GetUIString("DisplayNameEmptyOverride"));
    if (a.ovDisplayName && name.size() > 64)
        errs.push_back(GetUIString("DisplayNameTooLong"));
    if (std::strlen(a.description) > 400)
        errs.push_back(GetUIString("DescriptionTooLong"));
    if (a.ovBase) {
        finite(a.base, GetUIString("BaseLabel").c_str());
        float minBase = a.type == "flat" ? 0.0f : 1.0f;
        if (a.base < minBase || a.base > 100000.0f)
            errs.push_back(FormatUIString("BaseRange", minBase));
    }
    if (a.ovRegenRate) {
        finite(a.regenRate, GetUIString("RegenRateField").c_str());
        if (a.regenRate < 0.0f || a.regenRate > 1000.0f)
            errs.push_back(GetUIString("RegenRateRange"));
    }
    if (a.ovRegenDelay) {
        finite(a.regenDelay, GetUIString("RegenDelayField").c_str());
        if (a.regenDelay < 0.0f || a.regenDelay > 60.0f)
            errs.push_back(GetUIString("RegenDelayRange"));
    }
    if (a.ovGain) {
        finite(a.gain, GetUIString("LevelUpGainField").c_str());
        if (a.gain < 0.0f || a.gain > 1000.0f)
            errs.push_back(GetUIString("GainRange"));
        if (a.appears && a.gain <= 0.0f)
            errs.push_back(GetUIString("GainAboveZero"));
    }
    auto checkSurface = [&](const char* what, const std::string& mode, int ox, int oy,
                            int w) {
        if (mode != "auto" && mode != "manual")
            errs.push_back(FormatUIString("SurfaceModeInvalid", what));
        if (ox < -2000 || ox > 2000 || oy < -2000 || oy > 2000)
            errs.push_back(FormatUIString("SurfaceOffsetsInvalid", what));
        if (w < 0 || w > 2000)
            errs.push_back(FormatUIString("SurfaceWidthInvalid", what));
    };
    checkSurface(GetUIString("MainHudHeader").c_str(), a.mainHud.mode, a.mainHud.offsetX,
                 a.mainHud.offsetY, a.mainHud.width);
    checkSurface(GetUIString("SkillsHudHeader").c_str(), a.skillsHud.mode,
                 a.skillsHud.offsetX, a.skillsHud.offsetY, a.skillsHud.width);
    if (a.mainHud.height < 0 || a.mainHud.height > 2000)
        errs.push_back(FormatUIString("SurfaceHeightInvalid", GetUIString("MainHudHeader")));
    if (a.skillsHud.order < -10 || a.skillsHud.order > 50)
        errs.push_back(FormatUIString("SkillsOrderInvalid", GetUIString("SkillsHudHeader")));
    std::string hex = Trim(a.colorHex);
    float rgb[3];
    if (!hex.empty() && !ParseHexColor(hex, rgb))
        errs.push_back(GetUIString("HudColorInvalid"));
    if (!Trim(a.gainFormula).empty()) {
        std::string perr;
        if (!DerivedExpr::Validate(Trim(a.gainFormula), ReservedVars(), perr))
            errs.push_back(FormatUIString("GainFormulaInvalid", perr));
    }
    if (a.derived) {
        std::string fml = Trim(a.derivedFormula);
        if (a.derivedSources.empty())
            errs.push_back(GetUIString("DerivedNeedsSource"));
        std::vector<std::string> varNames;
        std::set<std::string> seenVars;
        for (auto& r : ReservedVars()) varNames.push_back(r);
        DerivedExpr::Vars liveVars;
        bool allLive = !a.derivedSources.empty();
        for (auto& ds : a.derivedSources) {
            std::string var = DerivedExpr::NormalizeVar(Trim(ds.var));
            std::string src = Trim(ds.source);
            varNames.push_back(var);
            if (!DerivedExpr::IsValidVarName(var))
                errs.push_back(FormatUIString("DerivedVarInvalidName", var));
            else if (IsReservedVar(var))
                errs.push_back(FormatUIString("VarReserved", var));
            else if (!seenVars.insert(var).second)
                errs.push_back(FormatUIString("DerivedVarUsedTwice", var));
            if (src.empty())
                errs.push_back(FormatUIString("DerivedVarNoSource", var));
            if (src == a.id || (!a.avgName.empty() && src == a.avgName))
                errs.push_back(FormatUIString("DerivedVarSelfSource", var));
            const Attr* srcAttr = src.empty() ? nullptr : FindAttrForSource(src);
            if (!src.empty() && !srcAttr && !IsKnownSourceAlias(src))
                errs.push_back(FormatUIString("DerivedSourceUnknown", src, var));
            if (srcAttr) {
                if (const EffectiveAttr* se = EffectiveFor(*srcAttr);
                    se && (se->hasPermanent || se->hasBase))
                    liveVars[var] = se->hasPermanent ? se->permanent : se->base;
                else
                    allLive = false;
            } else {
                allLive = false;
            }
        }
        std::string perr;
        if (fml.empty() || !DerivedExpr::Validate(fml, varNames, perr))
            errs.push_back(FormatUIString(
                "DerivedFormulaInvalid",
                perr.empty() ? GetUIString("EmptyFormula") : perr));
        // Full cycle check over the derived graph, with this attribute's
        // edited sources in place of its loaded ones.
        {
            std::set<std::string> visiting, done;
            bool cycle = false;
            std::function<void(const Attr&)> visit = [&](const Attr& cur) {
                if (cycle || done.count(cur.id)) return;
                if (visiting.count(cur.id)) { cycle = true; return; }
                visiting.insert(cur.id);
                const std::vector<DerivedSource>* srcs = nullptr;
                if (cur.id == a.id) {
                    if (a.derived) srcs = &a.derivedSources;
                } else if (cur.derived) {
                    srcs = &cur.derivedSources;
                }
                if (srcs)
                    for (auto& ds : *srcs)
                        if (const Attr* next = FindAttrForSource(Trim(ds.source)))
                            visit(*next);
                visiting.erase(cur.id);
                done.insert(cur.id);
            };
            visit(a);
            if (cycle)
                errs.push_back(FormatUIString("DerivedCycle", a.id));
        }
        // Preview at the live source values: a negative result right now
        // would never apply, so block it here instead of silently in game.
        if (allLive && !fml.empty()) {
            double out = 0.0;
            std::string eerr;
            if (DerivedExpr::Eval(fml, liveVars, out, eerr) && out < 0.0)
                errs.push_back(FormatUIString("DerivedNegativeResult",
                                              std::format("{:.1f}", out)));
        }
    }
    // Effects: same rules the Writer enforces, checked before any write.
    {
        std::set<std::string> seenFx;
        for (auto& e : a.effects) {
            std::string id = Trim(e.id);
            if (id.empty()) {
                errs.push_back(GetUIString("EffectNeedsId"));
                continue;
            }
            if (!seenFx.insert(id).second)
                errs.push_back(FormatUIString("EffectDuplicateId", id));
            if (e.kind == "passive" || e.kind == "threshold") {
                if (Trim(e.target).empty())
                    errs.push_back(FormatUIString("EffectNeedsTarget", id));
                std::vector<std::string> varNames = ReservedVars();
                for (auto& ds : e.sources) {
                    std::string var = DerivedExpr::NormalizeVar(Trim(ds.var));
                    if (!DerivedExpr::IsValidVarName(var))
                        errs.push_back(FormatUIString("DerivedVarInvalidName", var));
                    else if (IsReservedVar(var))
                        errs.push_back(FormatUIString("VarReserved", var));
                    if (Trim(ds.source).empty())
                        errs.push_back(FormatUIString("DerivedVarNoSource", var));
                    varNames.push_back(var);
                }
                std::string fml = Trim(e.formula).empty() ? "a" : Trim(e.formula);
                std::string perr;
                if (!DerivedExpr::Validate(fml, varNames, perr))
                    errs.push_back(FormatUIString("EffectFormulaInvalid", id, perr));
                std::string src = e.source.empty() ? a.id : e.source;
                if (e.targetType == "avDelta" && e.read == "permanent" &&
                    LowerAscii(Trim(e.target)) == LowerAscii(src))
                    errs.push_back(FormatUIString("EffectSelfTarget", id));
                if (!e.conditions.empty() && e.targetType != "entryPoint")
                    errs.push_back(FormatUIString("EffectConditionsEntryOnly", id));
                for (auto& c : e.conditions) {
                    if (c.tab < 0)
                        errs.push_back(FormatUIString("EffectConditionTabRange", id));
                    if (Trim(c.function).empty())
                        errs.push_back(FormatUIString("EffectConditionNeedsFunction", id));
                    // Tab range against the discovered parameters of the
                    // chosen entry point, when discovery knows it.
                    for (auto& d : g_discoveredEntryPoints)
                        if (LowerAscii(d.name) == LowerAscii(Trim(e.target)) &&
                            !d.parameters.empty() &&
                            c.tab >= static_cast<int>(d.parameters.size()))
                            errs.push_back(FormatUIString(
                                "EffectConditionTabOutOfRange", id, c.tab,
                                d.parameters.size()));
                }
            }
            if (e.kind == "threshold") {
                if (!e.hasEnterBelow && !e.hasEnterAbove)
                    errs.push_back(FormatUIString("EffectThresholdNeedsEnter", id));
                if (e.hasEnterBelow && e.hasExitAbove && e.exitAbove <= e.enterBelow)
                    errs.push_back(FormatUIString("EffectThresholdBandOrder", id));
                if (e.hasEnterAbove && e.hasExitBelow && e.exitBelow >= e.enterAbove)
                    errs.push_back(FormatUIString("EffectThresholdBandOrder", id));
                if (e.minSeconds < 0.0f)
                    errs.push_back(FormatUIString("EffectMinSecondsRange", id));
            }
            if (e.kind == "spend" || e.kind == "gate") {
                if (Trim(e.consumer).empty())
                    errs.push_back(FormatUIString("EffectNeedsConsumer", id));
                std::string src = e.source.empty() ? a.id : e.source;
                if (LowerAscii(Trim(e.consumer)) == LowerAscii(src))
                    errs.push_back(FormatUIString("EffectConsumerIsSource", id));
                if (e.kind == "spend" && e.costScale <= 0.0f)
                    errs.push_back(FormatUIString("EffectCostScaleRange", id));
                // One spend/gate owner per consumer across all attributes.
                for (auto& other : g_attrs) {
                    if (&other == &a) continue;
                    for (auto& oe : other.effects)
                        if (oe.enabled && (oe.kind == "spend" || oe.kind == "gate") &&
                            LowerAscii(Trim(oe.consumer)) ==
                                LowerAscii(Trim(e.consumer)))
                            errs.push_back(FormatUIString("EffectConsumerConflict",
                                                          e.consumer, other.id,
                                                          Trim(oe.id)));
                }
            }
        }
    }
    // Identity collisions with the other files on disk.
    for (auto& other : g_attrs) {
        if (&other == &a) continue;
        if (other.id == a.id)
            errs.push_back(FormatUIString("DuplicateId", a.id));
        if (a.kind == "avg" && !a.avgName.empty() && other.avgName == a.avgName)
            errs.push_back(FormatUIString("SlotAlsoUsed", a.avgName, other.id));
    }
    return errs;
}

bool AtomicWriteJson(const std::filesystem::path& path, const Json& j, std::string& error) {
    std::error_code dirEc;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), dirEc);
    auto tmp = path;
    tmp += ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f.is_open()) {
            error = FormatUIString("CannotOpenPath", tmp.string());
            return false;
        }
        f << j.dump(2) << "\n";
        f.flush();
        if (!f.good()) {
            error = FormatUIString("WriteFailedPath", tmp.string());
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {  // rename over existing can fail on some VFS paths: remove+rename
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmp, path, ec);
        if (ec) {
            error = FormatUIString("AtomicRenameFailed", ec.message());
            return false;
        }
    }
    return true;
}

// The one save path: Save button and F7 test hotkey both call this.
bool SaveAttr(Attr& a, const char* source) {
    auto errs = Validate(a);
    if (!errs.empty()) {
        g_status = FormatUIString("NotSaved", errs.front());
        Log(std::format("[DAF Editor] WARNING: save of {} refused: {}", a.id, errs.front()));
        return false;
    }
    std::filesystem::path path = std::filesystem::path(kAttrDir) / a.file;
    try {
        std::error_code dirEc;
        std::filesystem::create_directories(kAttrDir, dirEc);
        // Refuse to clobber a file that changed on disk since it was loaded.
        // A synthetic vanilla entry has no file yet: saving creates it.
        Json disk = Json::object();
        {
            // Read the merged real candidate (mod/overwrite), not only the
            // virtual path: a file created externally with the game open
            // reads empty through USVFS (). The write below
            // still goes through the virtual path into the overwrite.
            std::filesystem::path readPath = path;
            for (auto& ref : CollectAttributeFiles())
                if (LowerAscii(ref.name) == LowerAscii(a.file)) readPath = ref.path;
            std::ifstream f(readPath);
            if (f.is_open())
                disk = Json::parse(f);
            else if (!a.synthetic)
                throw std::runtime_error(GetUIString("FileVanished"));
        }
        if (!disk.is_object()) throw std::runtime_error(GetUIString("RootNotObject"));
        int diskRev = static_cast<int>(GetNum(disk, "revision", 0));
        if (diskRev != a.revision) {
            g_status = FormatUIString("ChangedOnDisk", a.file, a.revision, diskRev);
            Log(std::format("[DAF Editor] WARNING: {}", g_status));
            return false;
        }
        Json j = disk;  // start from disk so unknown/external fields survive
        int rev = diskRev + 1;
        j["schemaVersion"] = 2;
        j["id"] = a.id;
        j["revision"] = rev;
        if (!j.contains("identity") || !j["identity"].is_object()) {
            Json ident;
            ident["kind"] = a.kind;
            if (a.kind == "vanilla")
                ident["vanillaIndex"] = a.vanillaIndex;
            else
                ident["avgName"] = a.avgName;
            j["identity"] = ident;
        }
        if (!j.contains("type")) j["type"] = a.type;
        if (a.synthetic && !j.contains("removal")) j["removal"] = nullptr;
        // Inheritable fields: override writes the value, herdado writes
        // null. An untouched inherited field therefore stays null when
        // other fields are saved; it never silently becomes an override.
        if (a.ovDisplayName)
            j["displayName"] = std::string(a.displayName);
        else
            j["displayName"] = nullptr;
        // Only introduce the description field once it carries text (or was
        // already there), so untouched presets keep their exact shape.
        if (a.hadDescription || Trim(a.description).size() > 0)
            j["description"] = std::string(a.description);
        if (!j.contains("value") || !j["value"].is_object()) j["value"] = Json::object();
        if (a.ovBase)
            j["value"]["base"] = a.base;
        else
            j["value"]["base"] = nullptr;
        // Derived: written only while on, in the sources[] shape (a legacy
        // {source, formula} file migrates here, same result); switching
        // off removes the field again.
        if (a.derived) {
            Json d;
            Json arr = Json::array();
            for (auto& ds : a.derivedSources) {
                Json item;
                item["var"] = DerivedExpr::NormalizeVar(Trim(ds.var));
                item["source"] = Trim(ds.source);
                arr.push_back(item);
            }
            d["sources"] = arr;
            d["formula"] = Trim(a.derivedFormula);
            j["value"]["derived"] = d;
        } else {
            j["value"].erase("derived");
        }
        if (!j.contains("regen") || !j["regen"].is_object()) j["regen"] = Json::object();
        if (a.ovRegenRate)
            j["regen"]["ratePercentOfMaxPerSecond"] = a.regenRate;
        else
            j["regen"]["ratePercentOfMaxPerSecond"] = nullptr;
        if (a.ovRegenDelay)
            j["regen"]["delaySeconds"] = a.regenDelay;
        else
            j["regen"]["delaySeconds"] = nullptr;
        if (a.ovRegenFixed)
            j["regen"]["fixed"] = a.regenFixed;
        else
            j["regen"]["fixed"] = nullptr;
        if (!j.contains("levelUp") || !j["levelUp"].is_object()) j["levelUp"] = Json::object();
        j["levelUp"]["appears"] = a.appears;
        if (a.ovGain)
            j["levelUp"]["gain"] = a.gain;
        else
            j["levelUp"]["gain"] = nullptr;
        if (Trim(a.gainFormula).empty())
            j["levelUp"].erase("gainFormula");
        else
            j["levelUp"]["gainFormula"] = Trim(a.gainFormula);
        // levelUp.sideEffects was removed from the schema: an old file
        // loses the dead field on save, it is never rewritten.
        j["levelUp"].erase("sideEffects");
        // Effects: written only while at least one exists, so untouched
        // presets keep their exact shape.
        if (a.effects.empty()) {
            j.erase("effects");
        } else {
            Json arr = Json::array();
            for (auto& e : a.effects) {
                Json item;
                item["id"] = Trim(e.id);
                item["kind"] = e.kind;
                item["enabled"] = e.enabled;
                Json src;
                src["attribute"] = e.source.empty() ? a.id : e.source;
                src["read"] = e.read;
                item["source"] = src;
                if (!e.sources.empty()) {
                    Json sarr = Json::array();
                    for (auto& ds : e.sources) {
                        Json si;
                        si["var"] = DerivedExpr::NormalizeVar(Trim(ds.var));
                        si["source"] = Trim(ds.source);
                        si["read"] = ds.read;
                        sarr.push_back(si);
                    }
                    item["sources"] = sarr;
                }
                if (e.kind == "passive" || e.kind == "threshold") {
                    item["formula"] = Trim(e.formula).empty() ? "a" : Trim(e.formula);
                    if (e.roundMode != "none") item["round"] = e.roundMode;
                    item["target"] = Trim(e.target);
                    item["targetType"] = e.targetType;
                    if (e.targetType == "entryPoint") {
                        item["entryFunction"] = e.entryFunction;
                        if (!e.conditions.empty()) {
                            Json carr = Json::array();
                            for (auto& c : e.conditions) {
                                Json ci;
                                ci["tab"] = c.tab;
                                ci["function"] = Trim(c.function);
                                if (!Trim(c.param).empty()) ci["param"] = Trim(c.param);
                                if (!Trim(c.param2).empty()) ci["param2"] = Trim(c.param2);
                                if (c.paramType != "auto") ci["paramType"] = c.paramType;
                                if (c.orFlag) ci["or"] = true;
                                if (c.op != "==") ci["op"] = c.op;
                                if (c.value != 1.0f) ci["value"] = c.value;
                                carr.push_back(ci);
                            }
                            item["conditions"] = carr;
                        }
                    }
                }
                if (e.kind == "threshold") {
                    if (e.hasEnterBelow) item["enterBelow"] = e.enterBelow;
                    if (e.hasExitAbove) item["exitAbove"] = e.exitAbove;
                    if (e.hasEnterAbove) item["enterAbove"] = e.enterAbove;
                    if (e.hasExitBelow) item["exitBelow"] = e.exitBelow;
                    if (e.minSeconds > 0.0f) item["minSeconds"] = e.minSeconds;
                }
                if (e.kind == "spend" || e.kind == "gate") {
                    item["consumer"] = Trim(e.consumer);
                    if (e.kind == "spend") {
                        item["costScale"] = e.costScale;
                        item["suppressRegen"] = e.suppressRegen;
                    } else {
                        item["gateMin"] = e.gateMin;
                    }
                }
                arr.push_back(item);
            }
            j["effects"] = arr;
        }
        if (!j.contains("hud") || !j["hud"].is_object()) j["hud"] = Json::object();
        if (!j["hud"].contains("surfaces") || !j["hud"]["surfaces"].is_object())
            j["hud"]["surfaces"] = Json::object();
        // Start each surface from disk so unknown surface fields survive.
        if (!j["hud"]["surfaces"].contains("main") ||
            !j["hud"]["surfaces"]["main"].is_object())
            j["hud"]["surfaces"]["main"] = Json::object();
        Json& mainS = j["hud"]["surfaces"]["main"];
        mainS["visible"] = a.mainHud.visible;
        mainS["mode"] = a.mainHud.mode;
        mainS["anchor"] = a.mainHud.anchor;
        mainS["offsetX"] = a.mainHud.offsetX;
        mainS["offsetY"] = a.mainHud.offsetY;
        mainS["width"] = a.mainHud.width;
        mainS["height"] = a.mainHud.height;
        if (!j["hud"]["surfaces"].contains("skills") ||
            !j["hud"]["surfaces"]["skills"].is_object())
            j["hud"]["surfaces"]["skills"] = Json::object();
        Json& skillsS = j["hud"]["surfaces"]["skills"];
        skillsS["visible"] = a.skillsHud.visible;
        skillsS["mode"] = a.skillsHud.mode;
        skillsS["order"] = a.skillsHud.order;
        skillsS["offsetX"] = a.skillsHud.offsetX;
        skillsS["offsetY"] = a.skillsHud.offsetY;
        skillsS["width"] = a.skillsHud.width;
        // Legacy hud.* mirrored from the surfaces, for readers that only
        // know the old shape. v2 readers use surfaces and ignore these.
        j["hud"]["kind"] = a.mainHud.visible ? "bar" : "hidden";
        j["hud"]["anchor"] = a.mainHud.anchor;
        if (a.cloneFrom.empty())
            j["hud"].erase("cloneFrom");
        else
            j["hud"]["cloneFrom"] = a.cloneFrom;
        j["hud"]["offsetX"] = a.mainHud.offsetX;
        j["hud"]["offsetY"] = a.mainHud.offsetY;
        j["hud"]["width"] = a.mainHud.width;
        j["hud"]["height"] = a.mainHud.height;
        j["hud"]["order"] = a.skillsHud.order;
        j["hud"]["color"] = Trim(a.colorHex);
        j["hud"]["visibility"] = a.visibility;
        std::string error;
        if (!AtomicWriteJson(path, j, error)) {
            g_status = FormatUIString("SaveFailed", error);
            Log(std::format("[DAF Editor] WARNING: {}", g_status));
            return false;
        }
        std::string id = a.id;
        g_status = FormatUIString("SavedStatus", a.file, rev, GetUIString(source));
        Log(std::format(
            "[DAF Editor] {} saved revision={} schema=2 displayName={} base={} derived={} regen={}/{}/{} "
            "appears={} gain={} main[vis={} {} anchor={} offset=({},{}) size={}x{}] "
            "skills[vis={} {} order={} offset=({},{}) width={}] clone={} color={} "
            "visibility={} via {} (atomic tmp+rename)",
            a.file, rev,
            a.ovDisplayName ? std::format("'{}'", a.displayName) : std::string("null(herdado)"),
            a.ovBase ? std::format("{:.1f}", a.base) : std::string("null(herdado)"),
            a.derived ? DerivedDescribe(a) : std::string("none"),
            a.ovRegenRate ? std::format("{:.2f}", a.regenRate) : std::string("null"),
            a.ovRegenDelay ? std::format("{:.2f}", a.regenDelay) : std::string("null"),
            a.ovRegenFixed ? std::format("{}", a.regenFixed) : std::string("null"), a.appears,
            a.ovGain ? std::format("{:.1f}", a.gain) : std::string("null(herdado)"),
            a.mainHud.visible, a.mainHud.mode, a.mainHud.anchor, a.mainHud.offsetX,
            a.mainHud.offsetY, a.mainHud.width, a.mainHud.height, a.skillsHud.visible,
            a.skillsHud.mode, a.skillsHud.order, a.skillsHud.offsetX, a.skillsHud.offsetY,
            a.skillsHud.width, a.cloneFrom.empty() ? "(anchor)" : a.cloneFrom, a.colorHex,
            a.visibility, source));
        Log(std::format("[DAF Editor] {} effects={}", a.file, a.effects.size()));
        LoadAll(id);
        return true;
    } catch (const std::exception& ex) {
        g_status = FormatUIString("SaveFailed", ex.what());
        Log(std::format("[DAF Editor] WARNING: save of {} failed: {}", a.id, ex.what()));
        return false;
    }
}

std::string FreeSpare() {
    std::set<std::string> used;
    for (auto& a : g_attrs)
        if (!a.avgName.empty()) used.insert(a.avgName);
    for (int i = 1; i < 100; ++i) {
        std::string name = std::format("DAFSpare{:02d}", i);
        if (!used.count(name)) return name;
    }
    return "";
}
// A spare only exists live if the AVG TOML already declared it at startup.
bool DeclaredInToml(const std::string& name) {
    std::ifstream f(kAvgTomlPath);
    std::string line;
    std::string wanted = "[" + name + "]";
    while (std::getline(f, line))
        if (Trim(line) == wanted) return true;
    return false;
}
bool ValidId(const std::string& id) {
    if (id.size() < 2 || id.size() > 32) return false;
    for (char c : id)
        if (!(std::islower(static_cast<unsigned char>(c)) ||
              std::isdigit(static_cast<unsigned char>(c)) || c == '_' || c == '-'))
            return false;
    return std::islower(static_cast<unsigned char>(id.front())) != 0;
}

bool CreateAttr(bool flat = false) {
    std::string id = Trim(flat ? g_newFlatId : g_newId);
    std::string name = Trim(flat ? g_newFlatName : g_newName);
    auto fail = [flat](std::string msg) {
        g_status = msg;
        (flat ? g_createFlatFeedback : g_createFeedback) = msg;
        (flat ? g_createFlatFeedbackError : g_createFeedbackError) = true;
        Log(std::format("[DAF Editor] create {} rejected: {}", flat ? "flat" : "pool",
                        msg));
        return false;
    };
    if (!ValidId(id))
        return fail(GetUIString("NewIdInvalid"));
    if (name.empty() || name.size() > 64)
        return fail(GetUIString("NewNameRequired"));
    for (auto& a : g_attrs)
        if (a.id == id) return fail(FormatUIString("IdAlreadyExists", id));
    std::filesystem::path path = std::filesystem::path(kAttrDir) / (id + ".json");
    std::error_code ec;
    bool existsMerged = std::filesystem::exists(path, ec);
    for (auto& ref : CollectAttributeFiles())
        if (LowerAscii(ref.name) == LowerAscii(id + ".json")) existsMerged = true;
    if (existsMerged) return fail(FormatUIString("FileAlreadyExists", id));
    std::string spare = FreeSpare();
    if (spare.empty()) return fail(GetUIString("NoFreeSlotFull"));
    bool live = DeclaredInToml(spare);
    int avgCount = 0;
    for (auto& a : g_attrs)
        if (a.kind == "avg") ++avgCount;
    static const char* kPalette[] = {"#7AC74F", "#E67E22", "#9B59B6", "#1ABC9C",
                                     "#F1C40F", "#E91E63", "#00BCD4", "#FF7043"};
    Json j;
    j["schemaVersion"] = 2;
    j["id"] = id;
    j["revision"] = 1;
    Json ident;
    ident["kind"] = "avg";
    ident["avgName"] = spare;
    j["identity"] = ident;
    j["displayName"] = name;
    j["description"] = "";
    j["type"] = flat ? "flat" : "pool";
    Json value;
    value["base"] = flat ? static_cast<double>(g_newFlatValue) : 100.0;
    j["value"] = value;
    Json regen;
    regen["ratePercentOfMaxPerSecond"] = flat ? 0.0 : 4.0;
    regen["delaySeconds"] = flat ? 0.0 : 1.5;
    regen["fixed"] = false;
    j["regen"] = regen;
    Json lu;
    lu["appears"] = !flat;
    lu["gain"] = flat ? 1.0 : 10.0;
    j["levelUp"] = lu;
    Json hud;
    hud["kind"] = flat ? "hidden" : "bar";
    hud["anchor"] = "health";
    hud["cloneFrom"] = "magicka";
    hud["offsetX"] = -80;
    hud["offsetY"] = -30 - 30 * avgCount;  // stack above the existing bars
    hud["width"] = 480;
    hud["height"] = 0;
    hud["order"] = avgCount;
    hud["color"] = kPalette[avgCount % 8];
    hud["visibility"] = "whenNotFull";
    Json surfaces;
    Json mainS;
    mainS["visible"] = !flat;
    mainS["mode"] = "manual";  // explicit placement above the existing bars
    mainS["anchor"] = "health";
    mainS["offsetX"] = -80;
    mainS["offsetY"] = -30 - 30 * avgCount;
    mainS["width"] = 480;
    mainS["height"] = 0;
    surfaces["main"] = mainS;
    Json skillsS;
    skillsS["visible"] = !flat;
    skillsS["mode"] = "auto";
    skillsS["order"] = avgCount;
    skillsS["offsetX"] = 0;
    skillsS["offsetY"] = 0;
    skillsS["width"] = 0;
    surfaces["skills"] = skillsS;
    hud["surfaces"] = surfaces;
    j["hud"] = hud;
    j["removal"] = nullptr;
    std::string error;
    if (!AtomicWriteJson(path, j, error)) {
        Log(std::format("[DAF Editor] WARNING: Create failed: {}", error));
        return fail(FormatUIString("CreateFailed", error));
    }
    g_status = live ? FormatUIString("CreatedLive", name, spare)
                    : FormatUIString("CreatedNextStart", name, spare);
    Log(std::format("[DAF Editor] created id={} type={} displayName='{}' avgName={} "
                    "declaredLive={} file={}.json (atomic tmp+rename)",
                    id, flat ? "flat" : "pool", name, spare, live, id));
    (flat ? g_createFlatFeedback : g_createFeedback) = g_status;
    (flat ? g_createFlatFeedbackError : g_createFeedbackError) = false;
    if (flat) {
        g_newFlatId[0] = '\0';
        g_newFlatName[0] = '\0';
        g_flatSelectedId = id;
    } else {
        g_newId[0] = '\0';
        g_newName[0] = '\0';
    }
    LoadAll(id);  // overwrites g_status with "N attributes loaded"
    g_status = flat ? g_createFlatFeedback : g_createFeedback;
    return true;
}

bool DeleteAttr(const std::string& id) {
    for (auto& a : g_attrs) {
        if (a.id != id) continue;
        if (a.kind != "avg") {
            g_status = GetUIString("VanillaCannotDelete");
            return false;
        }
        std::filesystem::path path = std::filesystem::path(kAttrDir) / a.file;
        // Remove every copy (virtual, real mod, real overwrite): leaving
        // the mod copy behind would resurrect the attribute on the next
        // merged reload ().
        std::error_code ec;
        bool removed = std::filesystem::remove(path, ec);
        ec.clear();
        for (auto& ref : CollectAttributeFiles(true))
            if (LowerAscii(ref.name) == LowerAscii(a.file)) {
                std::error_code rec;
                if (std::filesystem::remove(ref.path, rec)) removed = true;
            }
        bool remains = false;
        for (auto& ref : CollectAttributeFiles())
            if (LowerAscii(ref.name) == LowerAscii(a.file)) remains = true;
        if (!removed || remains) {
            g_status = FormatUIString("DeleteFailedStillPresent", a.file);
            Log(std::format("[DAF Editor] WARNING: {}", g_status));
            return false;
        }
        g_status = FormatUIString("RemovedStatus", a.displayName, a.file, a.avgName);
        Log(std::format("[DAF Editor] removed id={} file={} avgName={} (AVG declaration kept)",
                        a.id, a.file, a.avgName));
        LoadAll();
        return true;
    }
    g_status = FormatUIString("AttributeNoLongerExists", id);
    return false;
}

// Combo over string values; an unknown current value is kept as its own
// option so saving an unrelated field never silently rewrites it.
bool ComboStr(const char* label, std::string& current,
              std::vector<std::pair<std::string, std::string>> options) {
    int idx = -1;
    for (int i = 0; i < static_cast<int>(options.size()); ++i)
        if (options[i].first == current) idx = i;
    if (idx < 0) {
        options.insert(options.begin(), {current, FormatUIString("CurrentOption", current)});
        idx = 0;
    }
    std::vector<const char*> labels;
    for (auto& o : options) labels.push_back(o.second.c_str());
    if (ImGuiMCP::Combo(label, &idx, labels.data(), static_cast<int>(labels.size()))) {
        current = options[idx].first;
        return true;
    }
    return false;
}

// Insert-variable dropdown for formula fields: the generic namespace,
// each option labelled with what it means. Selecting appends the
// variable name to the formula buffer.
void RenderVariableInsert(char* buf, std::size_t bufSize, const char* idSuffix) {
    std::string picked;
    std::vector<std::pair<std::string, std::string>> options = {
        {"level", GetUIString("VarLevel")},
        {"attrLevel", GetUIString("VarAttrLevel")},
        {"permanent", GetUIString("VarPermanent")},
        {"current", GetUIString("VarCurrent")},
        {"percent", GetUIString("VarPercent")},
        {"base", GetUIString("VarBase")},
        {"gain", GetUIString("VarGain")},
        {"regenRate", GetUIString("VarRegenRate")},
        {"regenDelay", GetUIString("VarRegenDelay")},
        {"a", GetUIString("VarA")},
    };
    std::string label = GetUIString("InsertVariableLabel") + "##" + idSuffix;
    if (ComboStr(label.c_str(), picked, options) && !picked.empty()) {
        std::string cur = Trim(buf);
        if (!cur.empty()) cur += " ";
        cur += picked;
        std::snprintf(buf, bufSize, "%s", cur.c_str());
    }
}
void RenderGainFormula(Attr& a, const char* idSuffix) {
    ImGuiMCP::SetNextItemWidth(320.0f);
    ImGuiMCP::InputText((GetUIString("GainFormulaLabel") + "##" + idSuffix).c_str(),
                        a.gainFormula, sizeof(a.gainFormula));
    RenderVariableInsert(a.gainFormula, sizeof(a.gainFormula), idSuffix);
}

// Existing ActorValues for derived-source dropdowns: every attribute in
// the list, AVG flat values included, plus carryWeight (not an attribute
// file). Value stored is the attribute id, which the Writer resolves to
// its ActorValue.
std::vector<std::pair<std::string, std::string>> AVTargetOptions(
    const std::string& excludeId = "") {
    std::vector<std::pair<std::string, std::string>> options;
    for (auto& other : g_attrs) {
        if (other.id == excludeId) continue;
        std::string where = other.kind == "avg"
                                ? other.avgName
                                : FormatUIString("VanillaTag", other.vanillaIndex);
        if (other.type == "flat") where += GetUIString("FlatTag");
        options.emplace_back(other.id,
                             std::format("{} ({}, {})", DisplayLabel(other), other.id, where));
    }
    options.emplace_back("carryWeight", GetUIString("CarryWeightOption"));
    return options;
}

// One inheritable field: seal (herdado / definido por voce), the live
// effective value read-only, and the explicit assume/return actions.
// Inherited fields have no editable input at all, so they cannot be
// touched by accident; assuming an override seeds from the live effective
// value when the buffer was never typed in.
void SealLine(const char* label, bool ov, const std::string& effectiveText, int reported) {
    ImGuiMCP::Text("%s  [%s]", label,
                   GetUIString(ov ? "DefinedByYou" : "Inherited").c_str());
    ImGuiMCP::TextDisabled("%s", FormatUIString("EffectiveValueNow", effectiveText).c_str());
    if (reported >= 0 && reported != (ov ? 1 : 0))
        ImGuiMCP::TextDisabled("%s", GetUIString("WriterStaleField").c_str());
}
std::string EffectiveNumText(bool has, double v, int decimals) {
    if (!has) return EffectiveUnavailable();
    return decimals == 1 ? std::format("{:.1f}", v) : std::format("{:.2f}", v);
}
constexpr float kStepperWidth = 240.0f;  // value field + -/+ buttons, legible
void RenderInheritableFloat(const char* label, bool& ov, float& value, float seed, bool effHas,
                            double effValue, int reported, float step, const char* fmt,
                            int decimals) {
    ImGuiMCP::PushID(label);
    SealLine(label, ov, EffectiveNumText(effHas, effValue, decimals), reported);
    if (ov) {
        ImGuiMCP::SetNextItemWidth(kStepperWidth);
        ImGuiMCP::InputFloat("##value", &value, step, step * 10.0f, fmt);
        ImGuiMCP::SameLine();
        if (ImGuiMCP::Button(GetUIString("RevertToInheritedButton").c_str())) ov = false;
    } else {
        if (ImGuiMCP::Button(GetUIString("DefineYourselfButton").c_str())) {
            if (value == seed && effHas) value = static_cast<float>(effValue);
            ov = true;
        }
    }
    ImGuiMCP::PopID();
}
void RenderInheritableText(const char* label, bool& ov, char* buf, std::size_t bufSize,
                           const std::string& seed, const EffectiveAttr* eff) {
    ImGuiMCP::PushID(label);
    SealLine(label, ov,
             eff && eff->hasDisplayName ? eff->displayName : EffectiveUnavailable(),
             eff ? eff->repDisplayName : -1);
    if (ov) {
        ImGuiMCP::SetNextItemWidth(240.0f);
        ImGuiMCP::InputText("##value", buf, bufSize);
        ImGuiMCP::SameLine();
        if (ImGuiMCP::Button(GetUIString("RevertToInheritedButton").c_str())) ov = false;
    } else {
        if (ImGuiMCP::Button(GetUIString("DefineYourselfButton").c_str())) {
            if (seed == buf && eff && eff->hasDisplayName)
                std::snprintf(buf, bufSize, "%s", eff->displayName.c_str());
            ov = true;
        }
    }
    ImGuiMCP::PopID();
}
void RenderInheritableBool(const char* label, bool& ov, bool& value, bool seed,
                           const EffectiveAttr* eff) {
    ImGuiMCP::PushID(label);
    SealLine(label, ov,
             eff && eff->hasRegenFixed
                 ? GetUIString(eff->regenFixed ? "RegenFixedYes" : "RegenFixedNo")
                                       : EffectiveUnavailable(),
             eff ? eff->repRegenFixed : -1);
    if (ov) {
        ImGuiMCP::Checkbox(GetUIString("RegenFixedCheckbox").c_str(), &value);
        ImGuiMCP::SameLine();
        if (ImGuiMCP::Button(GetUIString("RevertToInheritedButton").c_str())) ov = false;
    } else {
        if (ImGuiMCP::Button(GetUIString("DefineYourselfButton").c_str())) {
            if (value == seed && eff && eff->hasRegenFixed) value = eff->regenFixed;
            ov = true;
        }
    }
    ImGuiMCP::PopID();
}
// Measured surface state from hud-effective.json, always read-only. In
// auto mode this is the position; in manual mode it is what the HUD
// actually measured last, next to the editable offsets.
void RenderHudEffectiveLine(const HudEffectiveSurface* s) {
    if (!s || !s->present || (!s->hasX && !s->hasY && !s->hasWidth)) {
        ImGuiMCP::TextDisabled("%s", FormatUIString("HudEffectivePosition", EffectiveUnavailable()).c_str());
        return;
    }
    std::string text = GetUIString("HudEffectiveReadOnly");
    if (s->hasX) text += FormatUIString("HudEffectiveX", std::format("{:.0f}", s->x));
    if (s->hasY) text += FormatUIString("HudEffectiveY", std::format("{:.0f}", s->y));
    if (s->hasWidth) text += FormatUIString("HudEffectiveWidth", std::format("{:.0f}", s->width));
    if (s->hasHeight) text += FormatUIString("HudEffectiveHeight", std::format("{:.0f}", s->height));
    if (!s->color.empty()) text += FormatUIString("HudEffectiveColor", s->color);
    if (s->hasVisible) text += GetUIString(s->visible ? "HudEffectiveVisibleYes" : "HudEffectiveVisibleNo");
    ImGuiMCP::TextDisabled("%s", text.c_str());
}

void RenderAttrEditor(Attr& a) {
    ImGuiMCP::PushID(a.id.c_str());
    auto errs = Validate(a);
    bool dirty = IsDirty(a);
    const EffectiveAttr* eff = EffectiveFor(a);
    const HudEffectiveAttr* hudEff = HudEffectiveFor(a);
    ImGuiMCP::Text(
        "%s",
        FormatUIString("AttrHeader", DisplayLabel(a),
                       dirty ? GetUIString("UnsavedMarker") : std::string(), a.id,
                       a.revision, a.file,
                       a.synthetic ? GetUIString("NoFileYetSuffix") : std::string())
            .c_str());
    ImGuiMCP::BeginDisabled(!dirty || !errs.empty());
    if (ImGuiMCP::Button(GetUIString("SaveButton").c_str())) {
        SaveAttr(a, "SaveSourceEditor");  // reloads g_attrs: reference dies here
        ImGuiMCP::PopID();
        return;
    }
    ImGuiMCP::EndDisabled();
    ImGuiMCP::SameLine();
    ImGuiMCP::BeginDisabled(!dirty);
    if (ImGuiMCP::Button(GetUIString("DiscardChangesButton").c_str())) {
        LoadAll(a.id);
        ImGuiMCP::PopID();
        return;
    }
    ImGuiMCP::EndDisabled();
    for (auto& e : errs)
        ImGuiMCP::TextColored(ImGuiMCP::ImVec4{1.0f, 0.45f, 0.45f, 1.0f}, "%s", e.c_str());

    if (ImGuiMCP::CollapsingHeader(GetUIString("IdentityHeader").c_str(),
                                   ImGuiMCP::ImGuiTreeNodeFlags_DefaultOpen)) {
        if (a.kind == "avg")
            ImGuiMCP::Text("%s", FormatUIString("KindAvg", a.avgName).c_str());
        else
            ImGuiMCP::Text("%s", FormatUIString("KindVanilla", a.vanillaIndex).c_str());
        ImGuiMCP::Text("%s", FormatUIString("TypeLine", a.type).c_str());
        std::string removal = a.raw.contains("removal") ? a.raw["removal"].dump() : GetUIString("NoneValue");
        ImGuiMCP::TextWrapped("%s", FormatUIString("RemovalLine", removal).c_str());
    }

    if (ImGuiMCP::CollapsingHeader(GetUIString("DisplayHeader").c_str(), ImGuiMCP::ImGuiTreeNodeFlags_DefaultOpen)) {
        RenderInheritableText(GetUIString("DisplayNameLabel").c_str(), a.ovDisplayName, a.displayName,
                              sizeof(a.displayName), a.seedDisplayName, eff);
        ImGuiMCP::InputTextMultiline(GetUIString("DescriptionLabel").c_str(), a.description, sizeof(a.description),
                                     ImGuiMCP::ImVec2{0.0f, 60.0f}, 0, nullptr, nullptr);
    }

    if (ImGuiMCP::CollapsingHeader(GetUIString("ValueRegenHeader").c_str(), ImGuiMCP::ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGuiMCP::BeginDisabled(a.derived);
        RenderInheritableFloat(GetUIString("BaseLabel").c_str(), a.ovBase, a.base, a.seedBase, eff && eff->hasBase,
                               eff ? eff->base : 0.0, eff ? eff->repBase : -1, 1.0f, "%.1f", 1);
        ImGuiMCP::EndDisabled();
        ImGuiMCP::Checkbox(GetUIString("DerivedCheckbox").c_str(), &a.derived);
        if (a.derived) {
            if (a.derivedSources.empty()) {
                DerivedSource ds;
                CopyBuf(ds.var, std::string("x"));
                auto opts = AVTargetOptions(a.id);
                if (!opts.empty()) CopyBuf(ds.source, opts.front().first);
                a.derivedSources.push_back(ds);
                if (Trim(a.derivedFormula).empty())
                    CopyBuf(a.derivedFormula, std::string("100 + 10*x"));
            }
            int removeIdx = -1;
            for (int i = 0; i < static_cast<int>(a.derivedSources.size()); ++i) {
                ImGuiMCP::PushID(i);
                ImGuiMCP::SetNextItemWidth(60.0f);
                ImGuiMCP::InputText("##var", a.derivedSources[i].var,
                                    sizeof(a.derivedSources[i].var));
                ImGuiMCP::SameLine();
                ImGuiMCP::Text("=");
                ImGuiMCP::SameLine();
                std::string srcSel = Trim(a.derivedSources[i].source);
                ImGuiMCP::SetNextItemWidth(320.0f);
                if (ComboStr((GetUIString("SourceLabel") + "##derived").c_str(), srcSel, AVTargetOptions(a.id)))
                    CopyBuf(a.derivedSources[i].source, srcSel);
                ImGuiMCP::SameLine();
                if (ImGuiMCP::Button(GetUIString("RemoveButton").c_str())) removeIdx = i;
                ImGuiMCP::PopID();
            }
            if (removeIdx >= 0)
                a.derivedSources.erase(a.derivedSources.begin() + removeIdx);
            ImGuiMCP::BeginDisabled(a.derivedSources.size() >= 8);
            if (ImGuiMCP::Button(GetUIString("AddSourceButton").c_str())) {
                DerivedSource ds;
                std::string var;
                for (char c = 'a'; c <= 'z' && var.empty(); ++c) {
                    bool used = false;
                    for (auto& other : a.derivedSources)
                        if (DerivedExpr::NormalizeVar(Trim(other.var)) ==
                            std::string(1, c))
                            used = true;
                    if (!used) var = std::string(1, c);
                }
                if (var.empty())
                    var = std::format("v{}", a.derivedSources.size() + 1);
                CopyBuf(ds.var, var);
                auto opts = AVTargetOptions(a.id);
                if (!opts.empty()) CopyBuf(ds.source, opts.front().first);
                a.derivedSources.push_back(ds);
            }
            ImGuiMCP::EndDisabled();
            ImGuiMCP::SetNextItemWidth(320.0f);
            ImGuiMCP::InputText((GetUIString("FormulaLabel") + "##derived").c_str(), a.derivedFormula,
                                sizeof(a.derivedFormula));
            RenderVariableInsert(a.derivedFormula, sizeof(a.derivedFormula), "derived");
            // Live preview from the source effective values, when known.
            DerivedExpr::Vars vars;
            std::string varsDesc;
            bool allLive = !a.derivedSources.empty();
            for (auto& ds : a.derivedSources) {
                std::string var = DerivedExpr::NormalizeVar(Trim(ds.var));
                std::string src = Trim(ds.source);
                const Attr* srcAttr = FindAttrForSource(src);
                const EffectiveAttr* se = srcAttr ? EffectiveFor(*srcAttr) : nullptr;
                if (se && (se->hasPermanent || se->hasBase)) {
                    double v = se->hasPermanent ? se->permanent : se->base;
                    vars[var] = v;
                    varsDesc += std::format("{}={:.1f} ({}) ", var, v, src);
                } else {
                    allLive = false;
                }
            }
            if (allLive) {
                // Namespace approximations for the preview; the Writer
                // evaluates the real values (self excluding its own
                // derived contribution) and publishes the live target.
                vars["level"] = g_characterLevel > 0 ? g_characterLevel : 1;
                double perm = eff && eff->hasPermanent ? eff->permanent : 0.0;
                double cur = eff && eff->hasCurrent ? eff->current : perm;
                vars["attrLevel"] = perm;
                vars["permanent"] = perm;
                vars["perm"] = perm;
                vars["maxv"] = perm;
                vars["current"] = cur;
                vars["cur"] = cur;
                vars["percent"] = perm > 0.0 ? cur / perm * 100.0 : 0.0;
                vars["pct"] = vars["percent"];
                vars["base"] = eff && eff->hasBase ? eff->base : 0.0;
                vars["gain"] = a.ovGain ? a.gain
                                         : (eff && eff->hasGain ? eff->gain : 10.0);
                vars["regenRate"] = eff && eff->hasRegenRate ? eff->regenRate : 0.0;
                vars["regenDelay"] = eff && eff->hasRegenDelay ? eff->regenDelay : 0.0;
                double out = 0.0;
                std::string perr;
                if (DerivedExpr::Eval(Trim(a.derivedFormula), vars, out, perr))
                    ImGuiMCP::Text("%s", FormatUIString("DerivedPreview", varsDesc, std::format("{:.1f}", out)).c_str());
                else
                    ImGuiMCP::TextColored(ImGuiMCP::ImVec4{1.0f, 0.45f, 0.45f, 1.0f},
                                          "%s", FormatUIString("FormulaErrorLine", perr).c_str());
            } else if (eff && eff->hasDerived && eff->hasDerivedTarget) {
                std::string liveDesc;
                for (auto& dsv : eff->derivedSources)
                    if (dsv.hasValue)
                        liveDesc += std::format("{}={:.1f} ({}) ", dsv.var, dsv.value,
                                                dsv.source);
                if (!liveDesc.empty())
                    ImGuiMCP::Text("%s", FormatUIString("DerivedTargetNow", liveDesc,
                                                        std::format("{:.1f}", eff->derivedTarget))
                                             .c_str());
            }
        }
        bool fixedNow = a.ovRegenFixed ? a.regenFixed
                        : eff && eff->hasRegenFixed ? eff->regenFixed
                                                    : a.regenFixed;
        RenderInheritableFloat(
            GetUIString(fixedNow ? "RegenRatePointsLabel" : "RegenRatePercentLabel").c_str(),
                               a.ovRegenRate, a.regenRate, a.seedRegenRate,
                               eff && eff->hasRegenRate, eff ? eff->regenRate : 0.0,
                               eff ? eff->repRegenRate : -1, 0.1f, "%.2f", 2);
        RenderInheritableFloat(GetUIString("RegenDelayLabel").c_str(), a.ovRegenDelay, a.regenDelay,
                               a.seedRegenDelay, eff && eff->hasRegenDelay,
                               eff ? eff->regenDelay : 0.0, eff ? eff->repRegenDelay : -1, 0.1f,
                               "%.2f", 2);
        RenderInheritableBool(GetUIString("RegenFixedLabel").c_str(), a.ovRegenFixed, a.regenFixed, a.seedRegenFixed,
                              eff);
    }

    if (ImGuiMCP::CollapsingHeader(GetUIString("LevelUpHeader").c_str(), ImGuiMCP::ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGuiMCP::Checkbox(GetUIString("AppearsCheckbox").c_str(), &a.appears);
    RenderGainFormula(a, "flat");
        RenderGainFormula(a, "attr");
        RenderInheritableFloat(GetUIString("GainPerPickLabel").c_str(), a.ovGain, a.gain, a.seedGain,
                               eff && eff->hasGain, eff ? eff->gain : 0.0,
                               eff ? eff->repGain : -1, 1.0f, "%.1f", 1);
    }

    if (ImGuiMCP::CollapsingHeader(GetUIString("MainHudHeader").c_str(), ImGuiMCP::ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGuiMCP::Checkbox(GetUIString("ShowMainHudCheckbox").c_str(), &a.mainHud.visible);
        ComboStr((GetUIString("PositioningLabel") + "##main").c_str(), a.mainHud.mode,
                 {{"auto", GetUIString("ModeAuto")}, {"manual", GetUIString("ModeManual")}});
        RenderHudEffectiveLine(hudEff ? &hudEff->main : nullptr);
        if (a.mainHud.mode == "manual") {
            ComboStr(GetUIString("AnchorLabel").c_str(), a.mainHud.anchor,
                     {{"health", GetUIString("AnchorHealth")},
                      {"magicka", GetUIString("AnchorMagicka")},
                      {"stamina", GetUIString("AnchorStamina")}});
            ImGuiMCP::SetNextItemWidth(kStepperWidth);
            ImGuiMCP::InputInt((GetUIString("OffsetXLabel") + "##main").c_str(), &a.mainHud.offsetX, 1, 10);
            ImGuiMCP::SetNextItemWidth(kStepperWidth);
            ImGuiMCP::InputInt((GetUIString("OffsetYLabel") + "##main").c_str(), &a.mainHud.offsetY, 1, 10);
            ImGuiMCP::SetNextItemWidth(kStepperWidth);
            ImGuiMCP::InputInt((GetUIString("WidthInheritedLabel") + "##main").c_str(), &a.mainHud.width, 1, 10);
            ImGuiMCP::SetNextItemWidth(kStepperWidth);
            ImGuiMCP::InputInt((GetUIString("HeightInheritedLabel") + "##main").c_str(), &a.mainHud.height, 1, 10);
        }
        ComboStr(GetUIString("CloneArtLabel").c_str(), a.cloneFrom,
                 {{"", GetUIString("SameAsAnchor")},
                  {"health", GetUIString("AnchorHealth")},
                  {"magicka", GetUIString("AnchorMagicka")},
                  {"stamina", GetUIString("AnchorStamina")}});
        ComboStr(GetUIString("VisibilityLabel").c_str(), a.visibility,
                 {{"always", GetUIString("VisibilityAlways")},
                  {"whenNotFull", GetUIString("VisibilityWhenNotFull")}});
        if (ImGuiMCP::InputText(GetUIString("ColorHexLabel").c_str(), a.colorHex, sizeof(a.colorHex))) {
            float rgb[3];
            if (ParseHexColor(Trim(a.colorHex), rgb)) {
                a.colorRGB[0] = rgb[0];
                a.colorRGB[1] = rgb[1];
                a.colorRGB[2] = rgb[2];
            }
        }
        {
            // SMF header ColorEdit3 passes col[3] (out of bounds) instead of
            // the array pointer, so it shows garbage; ColorEdit4 is correct.
            float rgba[4] = {a.colorRGB[0], a.colorRGB[1], a.colorRGB[2], 1.0f};
            if (ImGuiMCP::ColorEdit4(GetUIString("ColorPickerLabel").c_str(), rgba)) {
                a.colorRGB[0] = rgba[0];
                a.colorRGB[1] = rgba[1];
                a.colorRGB[2] = rgba[2];
                CopyBuf(a.colorHex, FormatHexColor(a.colorRGB));
            }
        }
    }

    if (ImGuiMCP::CollapsingHeader(GetUIString("SkillsHudHeader").c_str(), ImGuiMCP::ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGuiMCP::Checkbox(GetUIString("ShowSkillsHudCheckbox").c_str(), &a.skillsHud.visible);
        ComboStr((GetUIString("PositioningLabel") + "##skills").c_str(), a.skillsHud.mode,
                 {{"auto", GetUIString("ModeAuto")}, {"manual", GetUIString("ModeManual")}});
        RenderHudEffectiveLine(hudEff ? &hudEff->skills : nullptr);
        ImGuiMCP::SetNextItemWidth(kStepperWidth);
        ImGuiMCP::InputInt((GetUIString("StackOrderLabel") + "##skills").c_str(), &a.skillsHud.order, 1, 1);
        if (a.skillsHud.mode == "manual") {
            ImGuiMCP::SetNextItemWidth(kStepperWidth);
            ImGuiMCP::InputInt((GetUIString("OffsetXLabel") + "##skills").c_str(), &a.skillsHud.offsetX, 1, 10);
            ImGuiMCP::SetNextItemWidth(kStepperWidth);
            ImGuiMCP::InputInt((GetUIString("OffsetYLabel") + "##skills").c_str(), &a.skillsHud.offsetY, 1, 10);
            ImGuiMCP::SetNextItemWidth(kStepperWidth);
            ImGuiMCP::InputInt((GetUIString("WidthInheritedLabel") + "##skills").c_str(), &a.skillsHud.width, 1, 10);
        }
    }

    ImGuiMCP::Separator();
    ImGuiMCP::BeginDisabled(!dirty || !errs.empty());
    if (ImGuiMCP::Button((GetUIString("SaveButton") + "##bottom").c_str())) {
        SaveAttr(a, "SaveSourceEditor");
        ImGuiMCP::PopID();
        return;
    }
    ImGuiMCP::EndDisabled();
    ImGuiMCP::SameLine();
    if (a.kind == "avg") {
        if (ImGuiMCP::Button(GetUIString("RemoveAttributeButton").c_str())) {
            g_deleteId = a.id;
            g_deleteConfirmed = false;
            // OpenPopup here would bind the popup to this PushID(a.id) scope,
            // while BeginPopupModal runs in Render root scope: never opens.
            g_deleteOpenPending = true;
        }
    }
    ImGuiMCP::PopID();
}


// ---- Flat Values tab () --------------------------------------
// type=flat: a fixed value on a real AVG ActorValue (Constitution-style),
// no HUD bars, hidden from the level-up choice by default, no regen. It is
// still an attribute file like any other: the Writer applies its base, the
// derived formula can use it as source, and other frameworks (DPF) can
// attach a skill tree to its avgName ActorValue. Full editing (derived,
// HUD surfaces) stays in the Attributes tab.
void RenderFlatEditor(Attr& a) {
    ImGuiMCP::PushID(a.id.c_str());
    auto errs = Validate(a);
    bool dirty = IsDirty(a);
    const EffectiveAttr* eff = EffectiveFor(a);
    ImGuiMCP::Text(
        "%s",
        FormatUIString("FlatHeader", DisplayLabel(a),
                       dirty ? GetUIString("UnsavedMarker") : std::string(), a.id, a.avgName,
                       a.revision, a.file)
            .c_str());
    if (eff && eff->hasPermanent)
        ImGuiMCP::TextDisabled(
            "%s",
            FormatUIString("FlatPermanentNow", std::format("{:.1f}", eff->permanent), a.avgName)
                .c_str());
    ImGuiMCP::BeginDisabled(!dirty || !errs.empty());
    if (ImGuiMCP::Button(GetUIString("SaveButton").c_str())) {
        SaveAttr(a, "SaveSourceFlatTab");
        ImGuiMCP::PopID();
        return;
    }
    ImGuiMCP::EndDisabled();
    ImGuiMCP::SameLine();
    ImGuiMCP::BeginDisabled(!dirty);
    if (ImGuiMCP::Button(GetUIString("DiscardChangesButton").c_str())) {
        LoadAll(a.id);
        ImGuiMCP::PopID();
        return;
    }
    ImGuiMCP::EndDisabled();
    for (auto& e : errs)
        ImGuiMCP::TextColored(ImGuiMCP::ImVec4{1.0f, 0.45f, 0.45f, 1.0f}, "%s", e.c_str());
    RenderInheritableText(GetUIString("DisplayNameLabel").c_str(), a.ovDisplayName, a.displayName,
                          sizeof(a.displayName), a.seedDisplayName, eff);
    ImGuiMCP::BeginDisabled(a.derived);
    RenderInheritableFloat(GetUIString("FlatValueLabel").c_str(), a.ovBase, a.base, a.seedBase, eff && eff->hasBase,
                           eff ? eff->base : 0.0, eff ? eff->repBase : -1, 1.0f, "%.1f", 1);
    ImGuiMCP::EndDisabled();
    if (a.derived)
        ImGuiMCP::Text("%s", FormatUIString("DerivedLine", DerivedDescribe(a)).c_str());
    ImGuiMCP::Checkbox(GetUIString("AppearsCheckbox").c_str(), &a.appears);
    RenderInheritableFloat(GetUIString("GainPerPickLabel").c_str(), a.ovGain, a.gain, a.seedGain,
                           eff && eff->hasGain, eff ? eff->gain : 0.0,
                           eff ? eff->repGain : -1, 1.0f, "%.1f", 1);
    if (ImGuiMCP::Button(GetUIString("RemoveFlatValueButton").c_str())) {
        g_deleteId = a.id;
        g_deleteConfirmed = false;
        g_deleteOpenPending = true;
    }
    ImGuiMCP::PopID();
}

void RenderFlatValues();  // defined after RenderDeleteModal

void RenderDeleteModal() {
    if (ImGuiMCP::BeginPopupModal(GetUIString("RemoveAttributeTitle").c_str(), nullptr,
                                  ImGuiMCP::ImGuiWindowFlags_AlwaysAutoResize)) {
        const Attr* target = nullptr;
        for (auto& a : g_attrs)
            if (a.id == g_deleteId) target = &a;
        if (!target) {
            ImGuiMCP::Text("%s", GetUIString("AttributeGone").c_str());
            if (ImGuiMCP::Button(GetUIString("CloseButton").c_str())) ImGuiMCP::CloseCurrentPopup();
        } else {
            ImGuiMCP::TextWrapped(
                "%s",
                FormatUIString("DeleteConfirmText", target->file, DisplayLabel(*target),
                               target->avgName)
                    .c_str());
            ImGuiMCP::Checkbox(GetUIString("DeleteUnderstandCheckbox").c_str(), &g_deleteConfirmed);
            ImGuiMCP::BeginDisabled(!g_deleteConfirmed);
            if (ImGuiMCP::Button(GetUIString("DeleteButton").c_str())) {
                DeleteAttr(g_deleteId);
                ImGuiMCP::CloseCurrentPopup();
            }
            ImGuiMCP::EndDisabled();
            ImGuiMCP::SameLine();
            if (ImGuiMCP::Button(GetUIString("CancelButton").c_str())) ImGuiMCP::CloseCurrentPopup();
        }
        ImGuiMCP::EndPopup();
    }
}

// Result of the last Create click, directly under its button.
void RenderCreateFeedback(bool flat) {
    const std::string& msg = flat ? g_createFlatFeedback : g_createFeedback;
    if (msg.empty()) return;
    bool error = flat ? g_createFlatFeedbackError : g_createFeedbackError;
    ImGuiMCP::TextColored(error ? ImGuiMCP::ImVec4{1.0f, 0.45f, 0.45f, 1.0f}
                                : ImGuiMCP::ImVec4{0.55f, 1.0f, 0.55f, 1.0f},
                          "%s", msg.c_str());
}

void __stdcall Render() {
    CheckUIStringsReload();
    if (g_attrs.empty() && g_loadErrors.empty()) LoadAll();
    RefreshEffective();  // throttled; picks up Writer/HUD publications live
    ImGuiMCP::Text("%s", GetUIString("AttributesTitle").c_str());
    ImGuiMCP::Separator();
    if (ImGuiMCP::Button(GetUIString("ReloadListButton").c_str())) {
        if (AnyDirty() && !g_reloadArmed) {
            g_reloadArmed = true;
            g_status = GetUIString("ReloadConfirmStatus");
        } else {
            LoadAll();
        }
    }
    ImGuiMCP::SameLine();
    ImGuiMCP::TextWrapped("%s", g_status.c_str());
    if (!g_effectiveAvailable)
        ImGuiMCP::TextDisabled("%s", FormatUIString("EffectiveValuesLine", EffectiveUnavailable()).c_str());
    if (!g_hudEffectiveAvailable)
        ImGuiMCP::TextDisabled("%s", FormatUIString("HudEffectivePositionsLine", EffectiveUnavailable()).c_str());
    for (auto& e : g_loadErrors)
        ImGuiMCP::TextColored(ImGuiMCP::ImVec4{1.0f, 0.45f, 0.45f, 1.0f},
                              "%s", FormatUIString("BrokenFileLine", e).c_str());
    ImGuiMCP::Separator();
    for (int i = 0; i < static_cast<int>(g_attrs.size()); ++i) {
        auto& a = g_attrs[i];
        std::string label = std::format(
            "{}  [{}{}]{}##{}", DisplayLabel(a),
            a.kind == "avg" ? a.avgName : FormatUIString("VanillaTag", a.vanillaIndex),
            a.type == "flat" ? GetUIString("FlatTag") : std::string(),
            IsDirty(a) ? " *" : "", a.id);
        if (ImGuiMCP::Selectable(label.c_str(), i == g_selected)) g_selected = i;
    }
    ImGuiMCP::Separator();
    if (g_selected >= 0 && g_selected < static_cast<int>(g_attrs.size()))
        RenderAttrEditor(g_attrs[g_selected]);
    ImGuiMCP::Separator();
    if (ImGuiMCP::CollapsingHeader(GetUIString("CreateAttributeHeader").c_str())) {
        std::string spare = FreeSpare();
        if (spare.empty()) {
            ImGuiMCP::TextWrapped("%s", GetUIString("NoFreeSlot").c_str());
        } else {
            ImGuiMCP::TextWrapped(
                "%s",
                FormatUIString("NextFreeSlot", spare,
                               GetUIString(DeclaredInToml(spare) ? "SlotDeclaredLive"
                                                                 : "SlotNotDeclared"))
                    .c_str());
            ImGuiMCP::InputText(GetUIString("NewIdLabel").c_str(), g_newId, sizeof(g_newId));
            ImGuiMCP::InputText(GetUIString("NewDisplayNameLabel").c_str(), g_newName, sizeof(g_newName));
            if (ImGuiMCP::Button((GetUIString("CreateAttributeButton") + "##create-attribute").c_str())) CreateAttr();
            RenderCreateFeedback(false);
        }
    }
    if (g_deleteOpenPending) {
        g_deleteOpenPending = false;
        ImGuiMCP::OpenPopup(GetUIString("RemoveAttributeTitle").c_str());
    }
    RenderDeleteModal();
}


void RenderFlatValues() {
    CheckUIStringsReload();
    if (g_attrs.empty() && g_loadErrors.empty()) LoadAll();
    RefreshEffective();
    ImGuiMCP::Text("%s", GetUIString("FlatValuesTitle").c_str());
    ImGuiMCP::Separator();
    if (ImGuiMCP::Button((GetUIString("ReloadListButton") + "##flat").c_str())) LoadAll();
    ImGuiMCP::SameLine();
    ImGuiMCP::TextWrapped("%s", g_status.c_str());
    ImGuiMCP::Separator();
    int flatCount = 0;
    for (auto& a : g_attrs) {
        if (a.type != "flat") continue;
        ++flatCount;
        std::string label = std::format("{}  [{}, {}]{}##flat-{}", DisplayLabel(a), a.id,
                                        a.avgName, IsDirty(a) ? " *" : "", a.id);
        if (ImGuiMCP::Selectable(label.c_str(), a.id == g_flatSelectedId))
            g_flatSelectedId = a.id;
    }
    if (flatCount == 0)
        ImGuiMCP::TextDisabled("%s", GetUIString("NoFlatValues").c_str());
    ImGuiMCP::Separator();
    for (auto& a : g_attrs)
        if (a.type == "flat" && a.id == g_flatSelectedId) {
            RenderFlatEditor(a);
            break;
        }
    ImGuiMCP::Separator();
    if (ImGuiMCP::CollapsingHeader(GetUIString("CreateFlatValueHeader").c_str(),
                                   ImGuiMCP::ImGuiTreeNodeFlags_DefaultOpen)) {
        std::string spare = FreeSpare();
        if (spare.empty()) {
            ImGuiMCP::TextWrapped("%s", GetUIString("NoFreeSlot").c_str());
        } else {
            ImGuiMCP::TextWrapped(
                "%s",
                FormatUIString("NextFreeSlot", spare,
                               GetUIString(DeclaredInToml(spare) ? "SlotDeclaredLive"
                                                                 : "SlotNotDeclared"))
                    .c_str());
            ImGuiMCP::InputText((GetUIString("NewIdLabel") + "##flat").c_str(), g_newFlatId,
                                sizeof(g_newFlatId));
            ImGuiMCP::InputText((GetUIString("NewDisplayNameLabel") + "##flat").c_str(), g_newFlatName,
                                sizeof(g_newFlatName));
            ImGuiMCP::SetNextItemWidth(kStepperWidth);
            ImGuiMCP::InputFloat((GetUIString("FlatValueLabel") + "##flat").c_str(), &g_newFlatValue, 1.0f, 5.0f, "%.1f");
            if (ImGuiMCP::Button((GetUIString("CreateFlatValueButton") + "##create-flat-value").c_str()))
                CreateAttr(true);
            RenderCreateFeedback(true);
        }
    }
    if (g_deleteOpenPending) {
        g_deleteOpenPending = false;
        ImGuiMCP::OpenPopup(GetUIString("RemoveAttributeTitle").c_str());
    }
    RenderDeleteModal();
}


// ---- Effects tab ----------------------------------------------------------
// Generic action/event/effect binding per attribute. Source, target and
// consumer dropdowns are built from the Writer discovery in
// effective.json (every named ActorValue, entry points with donor
// counts, AVG declarations) plus the attribute list; no catalogue is
// hardcoded here. Saving goes through the same SaveAttr path as every
// other tab, and the Writer hot-reload applies it.
std::vector<std::pair<std::string, std::string>> EffectSourceOptions(
    const Attr& owner) {
    std::vector<std::pair<std::string, std::string>> options;
    std::set<std::string> seen;
    options.emplace_back(owner.id, FormatUIString("EffectSourceOwner", owner.id));
    seen.insert(LowerAscii(owner.id));
    for (auto& other : g_attrs) {
        if (seen.insert(LowerAscii(other.id)).second)
            options.emplace_back(other.id, std::format("{} ({})", DisplayLabel(other),
                                                       other.id));
        if (!other.avgName.empty() && seen.insert(LowerAscii(other.avgName)).second)
            options.emplace_back(other.avgName,
                                 std::format("{} ({})", DisplayLabel(other),
                                             other.avgName));
    }
    for (auto& d : g_discoveredAVs) {
        if (!seen.insert(LowerAscii(d.name)).second) continue;
        std::string label = d.fullName.empty() || d.fullName == d.name
                                ? std::format("{} [{}]", d.name, d.index)
                                : std::format("{} ({}) [{}]", d.fullName, d.name,
                                              d.index);
        if (d.effectSettings > 0)
            label += FormatUIString("EffectConsumerCount", d.effectSettings);
        options.emplace_back(d.name, label);
    }
    for (auto& [name, file] : g_avgDeclared)
        if (seen.insert(LowerAscii(name)).second)
            options.emplace_back(name, FormatUIString("EffectAvgDeclared", name, file));
    return options;
}
std::vector<std::pair<std::string, std::string>> EffectTargetOptions() {
    std::vector<std::pair<std::string, std::string>> options;
    std::set<std::string> seen;
    for (auto& d : g_discoveredAVs) {
        if (!seen.insert(LowerAscii(d.name)).second) continue;
        std::string label = d.fullName.empty() || d.fullName == d.name
                                ? std::format("{} [{}]", d.name, d.index)
                                : std::format("{} ({}) [{}]", d.fullName, d.name,
                                              d.index);
        if (d.effectSettings > 0)
            label += FormatUIString("EffectConsumerCount", d.effectSettings);
        options.emplace_back(d.name, label);
    }
    for (auto& other : g_attrs)
        if (seen.insert(LowerAscii(other.id)).second)
            options.emplace_back(other.id, std::format("{} ({})", DisplayLabel(other),
                                                       other.id));
    for (auto& [name, file] : g_avgDeclared)
        if (seen.insert(LowerAscii(name)).second)
            options.emplace_back(name, FormatUIString("EffectAvgDeclared", name, file));
    if (options.empty()) options = AVTargetOptions();
    return options;
}
bool IsShoutConsumerName(const std::string& consumer) {
    return LowerAscii(Trim(consumer)) == "shout" ||
           LowerAscii(Trim(consumer)) == "shouts";
}
std::vector<std::pair<std::string, std::string>> EffectConsumerOptions() {
    auto options = EffectTargetOptions();
    options.insert(options.begin(),
                   {"shout", GetUIString("EffectConsumerShout")});
    return options;
}
std::vector<std::pair<std::string, std::string>> EffectEntryPointOptions() {
    std::vector<std::pair<std::string, std::string>> options;
    for (auto& d : g_discoveredEntryPoints) {
        if (d.name.empty()) continue;
        options.emplace_back(
            d.name, FormatUIString("EffectEntryPointOption", d.name, d.index,
                                   d.donorEntries));
    }
    return options;
}
std::vector<std::pair<std::string, std::string>> EffectGlobalOptions() {
    std::vector<std::pair<std::string, std::string>> options;
    for (auto& d : g_discoveredGlobals)
        options.emplace_back(
            d.editorID,
            FormatUIString("EffectGlobalOption", d.editorID,
                           std::format("{:.3f}", d.value),
                           d.constant ? GetUIString("EffectGlobalConstant") : ""));
    return options;
}
std::vector<std::pair<std::string, std::string>> EffectConditionFunctionOptions() {
    // Donor-used functions first (the ones this load order proves), then
    // the rest alphabetically; all from Writer discovery.
    std::vector<DiscoveredConditionFunction> sorted =
        g_discoveredConditionFunctions;
    std::sort(sorted.begin(), sorted.end(),
              [](const DiscoveredConditionFunction& x,
                 const DiscoveredConditionFunction& y) {
                  if ((x.donorUses > 0) != (y.donorUses > 0))
                      return x.donorUses > 0;
                  return x.name < y.name;
              });
    std::vector<std::pair<std::string, std::string>> options;
    for (auto& d : sorted)
        options.emplace_back(
            d.name, d.donorUses > 0
                        ? FormatUIString("EffectConditionFunctionOption", d.name,
                                         d.index, d.donorUses)
                        : std::format("{} [{}]", d.name, d.index));
    return options;
}
const DiscoveredEntryPoint* DiscoveredEPFor(const std::string& target) {
    for (auto& d : g_discoveredEntryPoints)
        if (LowerAscii(d.name) == LowerAscii(Trim(target))) return &d;
    return nullptr;
}
std::vector<std::pair<std::string, std::string>> EffectReadOptions() {
    return {{"permanent", GetUIString("EffectReadPermanent")},
            {"current", GetUIString("EffectReadCurrent")},
            {"percent", GetUIString("EffectReadPercent")},
            {"missing", GetUIString("EffectReadMissing")},
            {"base", GetUIString("EffectReadBase")}};
}
const EffectiveAttr::EffectStateInfo* EffectStateFor(const Attr& a,
                                                     const std::string& id) {
    if (auto* eff = EffectiveFor(a))
        for (auto& st : eff->effectStates)
            if (st.id == id) return &st;
    return nullptr;
}

// ---- Condition parameter picker (DPF pattern) ---------------------------
// Same shape as the Dynamic Perk Framework condition editor: a button
// showing the current value opens a popup with a Filter field and a
// selectable list filtered by case-insensitive substring over
// EditorID/name/FormID (DPF RenderFormOptionList). Options come from
// the condition function (DPF argument docs, by function index) and
// the parameter type; the stored JSON value stays the plain EditorID /
// actor value name / int string it always was. A current value that is
// not in the list is pinned at the top, selected, never dropped.
std::string ConditionFunctionParamKind(const std::string& function) {
    std::string fn = Trim(function);
    int index = -1;
    for (auto& d : g_discoveredConditionFunctions)
        if (LowerAscii(d.name) == LowerAscii(fn)) index = d.index;
    if (index < 0) {
        try {
            std::size_t used = 0;
            int v = std::stoi(fn, &used);
            if (used == fn.size()) index = v;
        } catch (...) {
        }
    }
    // DPF argument_*.json docs: function index -> parameter source.
    static const std::map<int, const char*> kDocKind = {
        {5, "none"},  // Bool/
        {14, "actorValues"},  // Choice/ActorValues
        {32, "forms"},  // HexInput/GenericForm
        {46, "none"},  // Bool/
        {47, "forms"},  // HexInputWithCount/GenericForm
        {49, "none"},  // Bool/
        {56, "quests"},  // Choice/Quests
        {58, "quests"},  // Choice/Quests
        {59, "quests"},  // ChoiceWithCount/Quests
        {62, "none"},  // Bool/
        {65, "int"},  // Int/
        {69, "races"},  // Choice/Races
        {70, "static"},  // Choice/Static
        {71, "factions"},  // Choice/Factions
        {72, "forms"},  // HexInput/GenericForm
        {74, "globals"},  // Choice/Globals
        {75, "none"},  // Bool/
        {77, "int"},  // Int/
        {80, "int"},  // Int/
        {102, "none"},  // Bool/
        {103, "none"},  // Bool/
        {109, "actorValues"},  // Choice/ActorValues
        {127, "none"},  // Bool/
        {136, "forms"},  // HexInput/GenericForm
        {159, "none"},  // Bool/
        {163, "forms"},  // HexInput/GenericForm
        {182, "forms"},  // HexInput/GenericForm
        {185, "none"},  // Bool/
        {214, "magicEffects"},  // Choice/MagicEffects
        {226, "none"},  // Bool/
        {264, "spells"},  // Choice/Spells
        {267, "none"},  // Bool/
        {277, "actorValues"},  // Choice/ActorValues
        {286, "none"},  // Bool/
        {289, "none"},  // Bool/
        {354, "none"},  // Bool/
        {365, "none"},  // Bool/
        {372, "formLists"},  // Choice/FormLists
        {448, "perks"},  // Choice/Perks
        {453, "none"},  // Bool/
        {494, "actorValues"},  // Choice/ActorValues
        {500, "none"},  // Bool/
        {501, "keywords"},  // Choice/Keywords
        {513, "forms"},  // HexInput/GenericForm
        {560, "keywords"},  // Choice/Keywords
        {562, "keywords"},  // Choice/Keywords
        {568, "none"},  // Bool/
        {569, "none"},  // Bool/
        {580, "none"},  // Bool/
        {597, "static"},  // StaticChoicePair/
        {629, "questText"},  // ChoiceWithText/Quests
        {640, "actorValues"},  // Choice/ActorValues
        {673, "none"},  // Bool/
        {681, "actorValues"},  // Choice/ActorValues
        {682, "keywords"},  // Choice/Keywords
        {693, "keywords"},  // Choice/Keywords
        {696, "actorValues"},  // Choice/ActorValues
        {697, "keywords"},  // Choice/Keywords
        {699, "keywords"},  // Choice/Keywords
        {700, "none"},  // Bool/
        {713, "perks"},  // Choice/Perks
        {715, "none"},  // Bool/
        {718, "none"},  // Bool/
        {722, "keywords"},  // ChoiceWithCount/Keywords
    };
    if (auto it = kDocKind.find(index); it != kDocKind.end())
        return it->second;
    std::string low = LowerAscii(fn);
    auto has = [&](const char* part) {
        return low.find(part) != std::string::npos;
    };
    if (has("haskeyword") || has("keyworddata")) return "keywords";
    if (has("actorvalue") || has("spellhasskill") || has("advanceskill") ||
        has("weaponskilltype"))
        return "actorValues";
    if (has("hasperk") || has("castingperk")) return "perks";
    if (has("hasmagiceffect")) return "magicEffects";
    if (has("hasspell") || has("equippedspell")) return "spells";
    if (has("infaction") || has("factionrank")) return "factions";
    if (has("israce")) return "races";
    if (has("quest")) return "quests";
    if (has("formlist")) return "formLists";
    if (has("globalvalue")) return "globals";
    return "";
}
bool IsFormParamKind(const std::string& kind) {
    return kind == "keywords" || kind == "perks" || kind == "factions" ||
           kind == "races" || kind == "magicEffects" || kind == "spells" ||
           kind == "quests" || kind == "formLists" || kind == "globals" ||
           kind == "forms";
}
struct ConditionParamOption {
    std::string value;
    std::string label;
    std::string searchable;  // lowercase
};
std::vector<ConditionParamOption> ConditionParamOptions(
    const std::string& kind) {
    std::vector<ConditionParamOption> options;
    std::set<std::string> seen;
    auto add = [&](const std::string& value, const std::string& label) {
        if (value.empty() || !seen.insert(LowerAscii(value)).second) return;
        options.push_back({value, label, LowerAscii(label + " " + value)});
    };
    if (kind == "actorValues" || kind == "formsAndActorValues") {
        for (auto& d : g_discoveredAVs) {
            std::string label =
                d.fullName.empty() || d.fullName == d.name
                    ? std::format("{} [{}]", d.name, d.index)
                    : std::format("{} ({}) [{}]", d.fullName, d.name, d.index);
            add(d.name, label);
        }
        for (auto& other : g_attrs) {
            add(other.id, std::format("{} ({})", DisplayLabel(other), other.id));
            if (!other.avgName.empty())
                add(other.avgName,
                    std::format("{} ({})", DisplayLabel(other), other.avgName));
        }
        for (auto& [name, file] : g_avgDeclared)
            add(name, FormatUIString("EffectAvgDeclared", name, file));
    }
    if (kind == "globals" || kind == "forms" ||
        kind == "formsAndActorValues")
        for (auto& d : g_discoveredGlobals)
            add(d.editorID,
                FormatUIString("EffectGlobalOption", d.editorID,
                               std::format("{:.3f}", d.value),
                               d.constant ? GetUIString("EffectGlobalConstant")
                                          : ""));
    auto addCategory = [&](const std::string& cat) {
        auto it = g_discoveredForms.find(cat);
        if (it == g_discoveredForms.end()) return;
        for (auto& d : it->second) {
            std::string label =
                d.name.empty() || d.name == d.editorID
                    ? std::format("{} ({:08X})", d.editorID, d.formID)
                    : std::format("{} ({}) ({:08X})", d.editorID, d.name,
                                  d.formID);
            add(d.editorID, label);
        }
    };
    if (kind == "forms" || kind == "formsAndActorValues") {
        for (auto& [cat, forms] : g_discoveredForms) addCategory(cat);
    } else if (IsFormParamKind(kind) && kind != "globals") {
        addCategory(kind);
    }
    return options;
}
void RenderConditionParam(EffectEdit::ConditionEdit& c, bool second) {
    char* buf = second ? c.param2 : c.param;
    std::string label = GetUIString(second ? "EffectConditionParam2Label"
                                           : "EffectConditionParamLabel");
    std::string current = Trim(buf);
    std::string docKind = ConditionFunctionParamKind(c.function);
    std::string kind;
    if (c.paramType == "int")
        kind = "int";
    else if (c.paramType == "actorValue")
        kind = "actorValues";
    else if (c.paramType == "form")
        kind = IsFormParamKind(docKind) ? docKind : "forms";
    else if (!docKind.empty())
        kind = docKind;
    else
        kind = "formsAndActorValues";
    if (kind == "questText") kind = second ? "text" : "quests";
    if (kind == "static" && second) kind = "none";
    ImGuiMCP::Text("%s", label.c_str());
    ImGuiMCP::SameLine();
    if (kind == "none") {
        ImGuiMCP::BeginDisabled(true);
        std::string noneLabel =
            (current.empty() ? GetUIString("EffectConditionNoneOption")
                             : current) +
            std::string(second ? "##CondParam2None" : "##CondParamNone");
        ImGuiMCP::Button(noneLabel.c_str());
        ImGuiMCP::EndDisabled();
        return;
    }
    if (kind == "text") {
        ImGuiMCP::SetNextItemWidth(240.0f);
        ImGuiMCP::InputText(
            (std::string(second ? "##CondParam2Text" : "##CondParamText"))
                .c_str(),
            buf, 128);
        return;
    }
    if (kind == "int") {
        int value = 0;
        bool parsed = false;
        try {
            std::size_t used = 0;
            value = std::stoi(current, &used);
            parsed = used == current.size() && !current.empty();
        } catch (...) {
        }
        ImGuiMCP::SetNextItemWidth(kStepperWidth);
        if (ImGuiMCP::InputInt(
                (std::string(second ? "##CondParam2Int" : "##CondParamInt"))
                    .c_str(),
                &value, 1, 10))
            std::snprintf(buf, 128, "%s", std::to_string(value).c_str());
        if (!parsed && !current.empty()) {
            ImGuiMCP::SameLine();
            ImGuiMCP::TextDisabled(
                "%s", FormatUIString("CurrentOption", current).c_str());
        }
        return;
    }
    // Searchable dropdown, DPF shape: button + popup + Filter + list.
    static char searchParam[128] = "";
    static char searchParam2[128] = "";
    char* search = second ? searchParam2 : searchParam;
    std::string popupId = second ? "##CondParam2Popup" : "##CondParamPopup";
    std::string buttonText =
        current.empty() ? GetUIString("EffectConditionNoneOption") : current;
    if (ImGuiMCP::Button(
            (buttonText + (second ? "##CondParam2" : "##CondParam")).c_str(),
            ImGuiMCP::ImVec2(240.0f, 0.0f))) {
        search[0] = '\0';
        ImGuiMCP::OpenPopup(popupId.c_str());
    }
    if (!ImGuiMCP::BeginPopup(popupId.c_str())) return;
    ImGuiMCP::SetNextItemWidth(320.0f);
    ImGuiMCP::InputText(GetUIString("EffectConditionFilterLabel").c_str(),
                        search, 128);
    std::string searchLower = LowerAscii(search);
    auto matches = [&](const std::string& searchable) {
        return searchLower.empty() ||
               searchable.find(searchLower) != std::string::npos;
    };
    std::vector<ConditionParamOption> options;
    if (kind == "static") {
        // DPF static options (GetIsSex, GetEquippedItemType).
        std::string fn = LowerAscii(Trim(c.function));
        if (fn == "getissex" || Trim(c.function) == "70")
            options = {{"0", "Female", "female 0"}, {"1", "Male", "male 1"}};
        else
            options = {{"0", "Left Hand", "left hand 0"},
                       {"1", "Right Hand", "right hand 1"},
                       {"2", "Voice", "voice 2"},
                       {"3", "Instant", "instant 3"}};
    } else {
        options = ConditionParamOptions(kind);
    }
    bool currentListed = current.empty();
    for (auto& o : options)
        if (LowerAscii(o.value) == LowerAscii(current)) currentListed = true;
    if (matches(LowerAscii(GetUIString("EffectConditionNoneOption")))) {
        if (ImGuiMCP::Selectable(
                (GetUIString("EffectConditionNoneOption") + "##none").c_str(),
                current.empty())) {
            buf[0] = '\0';
            ImGuiMCP::CloseCurrentPopup();
        }
    }
    if (!currentListed && matches(LowerAscii(current))) {
        if (ImGuiMCP::Selectable(
                (FormatUIString("CurrentOption", current) + "##current")
                    .c_str(),
                true))
            ImGuiMCP::CloseCurrentPopup();
    }
    int shown = 0, matched = 0;
    for (auto& o : options) {
        if (!matches(o.searchable)) continue;
        ++matched;
        if (shown >= 400) continue;
        ++shown;
        bool selected = LowerAscii(o.value) == LowerAscii(current);
        if (ImGuiMCP::Selectable((o.label + "##" + o.value).c_str(),
                                 selected)) {
            std::snprintf(buf, 128, "%s", o.value.c_str());
            ImGuiMCP::CloseCurrentPopup();
        }
    }
    if (matched > shown)
        ImGuiMCP::TextDisabled(
            "%s",
            FormatUIString("EffectConditionMoreResults", matched - shown)
                .c_str());
    ImGuiMCP::EndPopup();
}
// Comparison as a cycling button, DPF operator order and symbol-only
// label (RenderOperatorCombo order == != > >= < <=, RenderTruthToggle
// button shape): each click advances to the next operator.
void RenderComparisonButton(std::string& op) {
    static const char* kOps[] = {"==", "!=", ">", ">=", "<", "<="};
    int idx = 0;
    for (int i = 0; i < 6; ++i)
        if (op == kOps[i]) idx = i;
    ImGuiMCP::Text("%s", GetUIString("EffectConditionOpLabel").c_str());
    ImGuiMCP::SameLine();
    if (ImGuiMCP::Button((std::string(kOps[idx]) + "##Comparison").c_str(),
                         ImGuiMCP::ImVec2(50.0f, 0.0f)))
        op = kOps[(idx + 1) % 6];
}

void RenderEffectEditor(Attr& a, int index) {
    EffectEdit& e = a.effects[index];
    ImGuiMCP::PushID(index);
    std::string header = std::format("{} [{}]{}##fx{}", Trim(e.id).empty() ? "?" : Trim(e.id),
                                     e.kind, e.enabled ? "" : " (off)", index);
    if (auto* st = EffectStateFor(a, Trim(e.id)))
        header = std::format("{} [{}] {}##fx{}", Trim(e.id), e.kind, st->status, index);
    if (ImGuiMCP::CollapsingHeader(header.c_str(),
                                   ImGuiMCP::ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGuiMCP::SetNextItemWidth(240.0f);
        ImGuiMCP::InputText(GetUIString("EffectIdLabel").c_str(), e.id, sizeof(e.id));
        ImGuiMCP::SameLine();
        ImGuiMCP::Checkbox(GetUIString("EffectEnabledCheckbox").c_str(), &e.enabled);
        ComboStr(GetUIString("EffectKindLabel").c_str(), e.kind,
                 {{"passive", GetUIString("EffectKindPassive")},
                  {"threshold", GetUIString("EffectKindThreshold")},
                  {"spend", GetUIString("EffectKindSpend")},
                  {"gate", GetUIString("EffectKindGate")}});
        if (e.source.empty()) e.source = a.id;
        ComboStr(GetUIString("EffectSourceLabel").c_str(), e.source,
                 EffectSourceOptions(a));
        ComboStr(GetUIString("EffectReadLabel").c_str(), e.read, EffectReadOptions());
        if (auto* st = EffectStateFor(a, Trim(e.id))) {
            std::string line = FormatUIString("EffectStateLine", st->status);
            if (st->hasSourceValue)
                line += FormatUIString("EffectStateSource",
                                       std::format("{:.2f}", st->sourceValue));
            if (st->hasComputed)
                line += FormatUIString("EffectStateComputed",
                                       std::format("{:.2f}", st->computed));
            if (std::fabs(st->appliedDelta) > 0.0001)
                line += FormatUIString("EffectStateApplied",
                                       std::format("{:+.2f}", st->appliedDelta));
            if (st->totalSpent > 0.0)
                line += FormatUIString("EffectStateSpent",
                                       std::format("{:.2f}", st->totalSpent));
            if (!st->shoutName.empty() || st->hasNextShoutCost)
                line += FormatUIString(
                    "EffectStateShout", st->shoutName,
                    std::format("{:.2f}", st->nextShoutCost),
                    GetUIString(st->shoutBlocked ? "EffectShoutBlocked"
                                                 : "EffectShoutOpen"));
            ImGuiMCP::TextDisabled("%s", line.c_str());
            if (!st->error.empty())
                ImGuiMCP::TextColored(ImGuiMCP::ImVec4{1.0f, 0.45f, 0.45f, 1.0f}, "%s",
                                      st->error.c_str());
        }
        if (e.kind == "passive" || e.kind == "threshold") {
            ImGuiMCP::SetNextItemWidth(320.0f);
            ImGuiMCP::InputText(GetUIString("EffectFormulaLabel").c_str(), e.formula,
                                sizeof(e.formula));
            RenderVariableInsert(e.formula, sizeof(e.formula), "effect");
            ComboStr(GetUIString("EffectRoundLabel").c_str(), e.roundMode,
                     {{"none", GetUIString("EffectRoundNone")},
                      {"floor", GetUIString("EffectRoundFloor")},
                      {"ceil", GetUIString("EffectRoundCeil")},
                      {"round", GetUIString("EffectRoundRound")}});
            ComboStr(GetUIString("EffectTargetTypeLabel").c_str(), e.targetType,
                     {{"avDelta", GetUIString("EffectTargetAvDelta")},
                      {"entryPoint", GetUIString("EffectTargetEntryPoint")},
                      {"globalDelta", GetUIString("EffectTargetGlobalDelta")}});
            if (e.targetType == "globalDelta") {
                auto options = EffectGlobalOptions();
                if (options.empty()) {
                    ImGuiMCP::TextDisabled("%s",
                                           GetUIString("EffectNoDiscoveryYet").c_str());
                    char buf[128] = "";
                    CopyBuf(buf, e.target);
                    ImGuiMCP::SetNextItemWidth(320.0f);
                    if (ImGuiMCP::InputText(GetUIString("EffectTargetLabel").c_str(),
                                            buf, sizeof(buf)))
                        e.target = Trim(buf);
                } else {
                    ComboStr(GetUIString("EffectTargetLabel").c_str(), e.target,
                             options);
                }
            } else if (e.targetType == "entryPoint") {
                auto options = EffectEntryPointOptions();
                if (options.empty()) {
                    ImGuiMCP::TextDisabled("%s",
                                           GetUIString("EffectNoDiscoveryYet").c_str());
                    char buf[128] = "";
                    CopyBuf(buf, e.target);
                    ImGuiMCP::SetNextItemWidth(320.0f);
                    if (ImGuiMCP::InputText(GetUIString("EffectTargetLabel").c_str(),
                                            buf, sizeof(buf)))
                        e.target = Trim(buf);
                } else {
                    ComboStr(GetUIString("EffectTargetLabel").c_str(), e.target, options);
                }
                ComboStr(GetUIString("EffectEntryFunctionLabel").c_str(),
                         e.entryFunction,
                         {{"multiply", GetUIString("EffectEntryMultiply")},
                          {"add", GetUIString("EffectEntryAdd")},
                          {"set", GetUIString("EffectEntrySet")}});
                // Declarative conditions on the entry point parameter
                // tabs (tab names from discovery when known).
                ImGuiMCP::TextDisabled("%s",
                                       GetUIString("EffectConditionsHeader").c_str());
                const DiscoveredEntryPoint* epInfo = DiscoveredEPFor(e.target);
                for (int ci = 0; ci < static_cast<int>(e.conditions.size()); ++ci) {
                    ImGuiMCP::PushID(1000 + ci);
                    auto& c = e.conditions[ci];
                    if (epInfo && !epInfo->parameters.empty()) {
                        std::string tabSel = std::to_string(c.tab);
                        std::vector<std::pair<std::string, std::string>> tabOpts;
                        for (int ti = 0;
                             ti < static_cast<int>(epInfo->parameters.size()); ++ti)
                            tabOpts.emplace_back(
                                std::to_string(ti),
                                FormatUIString("EffectConditionTabOption", ti,
                                               epInfo->parameters[ti]));
                        if (ComboStr(GetUIString("EffectConditionTabLabel").c_str(),
                                     tabSel, tabOpts))
                            c.tab = std::stoi(tabSel);
                    } else {
                        ImGuiMCP::SetNextItemWidth(kStepperWidth);
                        ImGuiMCP::InputInt(
                            GetUIString("EffectConditionTabLabel").c_str(), &c.tab,
                            1, 1);
                    }
                    auto fnOptions = EffectConditionFunctionOptions();
                    if (fnOptions.empty()) {
                        ImGuiMCP::SetNextItemWidth(320.0f);
                        ImGuiMCP::InputText(
                            GetUIString("EffectConditionFunctionLabel").c_str(),
                            c.function, sizeof(c.function));
                    } else {
                        std::string fnSel = Trim(c.function);
                        if (ComboStr(
                                GetUIString("EffectConditionFunctionLabel").c_str(),
                                fnSel, fnOptions))
                            CopyBuf(c.function, fnSel);
                    }
                    RenderConditionParam(c, false);
                    ImGuiMCP::SameLine();
                    RenderConditionParam(c, true);
                    ComboStr(GetUIString("EffectConditionParamTypeLabel").c_str(),
                             c.paramType,
                             {{"auto", GetUIString("EffectConditionParamAuto")},
                              {"form", GetUIString("EffectConditionParamForm")},
                              {"actorValue",
                               GetUIString("EffectConditionParamActorValue")},
                              {"int", GetUIString("EffectConditionParamInt")}});
                    RenderComparisonButton(c.op);
                    ImGuiMCP::SameLine();
                    ImGuiMCP::SetNextItemWidth(kStepperWidth);
                    ImGuiMCP::InputFloat(
                        GetUIString("EffectConditionValueLabel").c_str(), &c.value,
                        0.5f, 5.0f, "%.3f");
                    ImGuiMCP::SameLine();
                    ImGuiMCP::Checkbox(GetUIString("EffectConditionOrCheckbox").c_str(),
                                      &c.orFlag);
                    if (ImGuiMCP::Button(
                            GetUIString("EffectRemoveConditionButton").c_str())) {
                        e.conditions.erase(e.conditions.begin() + ci);
                        ImGuiMCP::PopID();
                        break;
                    }
                    ImGuiMCP::PopID();
                }
                if (ImGuiMCP::Button(GetUIString("EffectAddConditionButton").c_str())) {
                    EffectEdit::ConditionEdit c;
                    c.tab = epInfo && epInfo->parameters.size() > 1 ? 1 : 0;
                    e.conditions.push_back(c);
                }
            } else {
                ComboStr(GetUIString("EffectTargetLabel").c_str(), e.target,
                         EffectTargetOptions());
            }
            // Named extra sources for the formula.
            for (int i = 0; i < static_cast<int>(e.sources.size()); ++i) {
                ImGuiMCP::PushID(i);
                auto& ds = e.sources[i];
                ImGuiMCP::SetNextItemWidth(90.0f);
                ImGuiMCP::InputText(GetUIString("DerivedVarLabel").c_str(), ds.var,
                                    sizeof(ds.var));
                ImGuiMCP::SameLine();
                std::string src = Trim(ds.source);
                if (ComboStr(GetUIString("EffectSourceLabel").c_str(), src,
                             EffectSourceOptions(a)))
                    CopyBuf(ds.source, src);
                ComboStr(GetUIString("EffectReadLabel").c_str(), ds.read,
                         EffectReadOptions());
                if (ImGuiMCP::Button(GetUIString("EffectRemoveSourceButton").c_str())) {
                    e.sources.erase(e.sources.begin() + i);
                    ImGuiMCP::PopID();
                    break;
                }
                ImGuiMCP::PopID();
            }
            if (ImGuiMCP::Button(GetUIString("EffectAddSourceButton").c_str())) {
                EffectSourceEdit ds;
                CopyBuf(ds.var, std::string("b"));
                e.sources.push_back(ds);
            }
        }
        if (e.kind == "threshold") {
            auto band = [&](const char* labelKey, bool& has, float& v) {
                ImGuiMCP::Checkbox(GetUIString(labelKey).c_str(), &has);
                if (has) {
                    ImGuiMCP::SameLine();
                    ImGuiMCP::SetNextItemWidth(kStepperWidth);
                    ImGuiMCP::InputFloat("##band", &v, 1.0f, 10.0f, "%.1f");
                }
            };
            ImGuiMCP::PushID("enterBelow");
            band("EffectEnterBelowLabel", e.hasEnterBelow, e.enterBelow);
            ImGuiMCP::PopID();
            ImGuiMCP::PushID("exitAbove");
            band("EffectExitAboveLabel", e.hasExitAbove, e.exitAbove);
            ImGuiMCP::PopID();
            ImGuiMCP::PushID("enterAbove");
            band("EffectEnterAboveLabel", e.hasEnterAbove, e.enterAbove);
            ImGuiMCP::PopID();
            ImGuiMCP::PushID("exitBelow");
            band("EffectExitBelowLabel", e.hasExitBelow, e.exitBelow);
            ImGuiMCP::PopID();
            ImGuiMCP::SetNextItemWidth(kStepperWidth);
            ImGuiMCP::InputFloat(GetUIString("EffectMinSecondsLabel").c_str(),
                                 &e.minSeconds, 0.5f, 5.0f, "%.1f");
        }
        if (e.kind == "spend" || e.kind == "gate") {
            ComboStr(GetUIString("EffectConsumerLabel").c_str(), e.consumer,
                     EffectConsumerOptions());
            if (e.kind == "spend") {
                ImGuiMCP::SetNextItemWidth(kStepperWidth);
                ImGuiMCP::InputFloat(
                    GetUIString(IsShoutConsumerName(e.consumer)
                                    ? "EffectShoutCostScaleLabel"
                                    : "EffectCostScaleLabel")
                        .c_str(),
                    &e.costScale, 0.1f, 1.0f, "%.2f");
                if (!IsShoutConsumerName(e.consumer))
                    ImGuiMCP::Checkbox(
                        GetUIString("EffectSuppressRegenCheckbox").c_str(),
                        &e.suppressRegen);
            } else {
                ImGuiMCP::SetNextItemWidth(kStepperWidth);
                ImGuiMCP::InputFloat(GetUIString("EffectGateMinLabel").c_str(),
                                     &e.gateMin, 1.0f, 10.0f, "%.1f");
            }
        }
        if (ImGuiMCP::Button(GetUIString("EffectRemoveButton").c_str())) {
            a.effects.erase(a.effects.begin() + index);
            ImGuiMCP::PopID();
            return;
        }
    }
    ImGuiMCP::PopID();
}
void RenderEffects() {
    CheckUIStringsReload();
    if (g_attrs.empty() && g_loadErrors.empty()) LoadAll();
    RefreshEffective();
    ImGuiMCP::Text("%s", GetUIString("EffectsTitle").c_str());
    ImGuiMCP::Separator();
    if (ImGuiMCP::Button((GetUIString("ReloadListButton") + "##effects").c_str()))
        LoadAll();
    ImGuiMCP::SameLine();
    ImGuiMCP::TextWrapped("%s", g_status.c_str());
    ImGuiMCP::TextDisabled(
        "%s", FormatUIString("EffectDiscoveryLine", g_discoveredAVs.size(),
                             g_discoveredEntryPoints.size(), g_avgDeclared.size())
                  .c_str());
    ImGuiMCP::Separator();
    for (auto& a : g_attrs) {
        std::string label = std::format("{}  [{}]{}##fx-attr-{}", DisplayLabel(a), a.id,
                                        IsDirty(a) ? " *" : "", a.id);
        if (ImGuiMCP::Selectable(label.c_str(), a.id == g_effectsSelectedId))
            g_effectsSelectedId = a.id;
    }
    ImGuiMCP::Separator();
    Attr* selected = nullptr;
    for (auto& a : g_attrs)
        if (a.id == g_effectsSelectedId) selected = &a;
    if (!selected && !g_attrs.empty()) selected = &g_attrs.front();
    if (selected) {
        Attr& a = *selected;
        auto errs = Validate(a);
        bool dirty = IsDirty(a);
        ImGuiMCP::Text("%s", FormatUIString("EffectAttrHeader", DisplayLabel(a), a.id,
                                            a.effects.size())
                                 .c_str());
        ImGuiMCP::BeginDisabled(!dirty || !errs.empty());
        if (ImGuiMCP::Button((GetUIString("SaveButton") + "##effects").c_str())) {
            SaveAttr(a, "SaveSourceEditor");
            return;
        }
        ImGuiMCP::EndDisabled();
        ImGuiMCP::SameLine();
        ImGuiMCP::BeginDisabled(!dirty);
        if (ImGuiMCP::Button((GetUIString("DiscardChangesButton") + "##effects").c_str())) {
            LoadAll(a.id);
            return;
        }
        ImGuiMCP::EndDisabled();
        for (auto& err : errs)
            ImGuiMCP::TextColored(ImGuiMCP::ImVec4{1.0f, 0.45f, 0.45f, 1.0f}, "%s",
                                  err.c_str());
        for (int i = 0; i < static_cast<int>(a.effects.size()); ++i)
            RenderEffectEditor(a, i);
        auto addEffect = [&](const char* kind, const char* buttonKey) {
            if (!ImGuiMCP::Button(GetUIString(buttonKey).c_str())) return;
            EffectEdit e;
            e.kind = kind;
            e.source = a.id;
            if (std::string(kind) == "threshold") {
                e.read = "percent";
                e.hasEnterBelow = true;
                e.hasExitAbove = true;
            }
            int n = 1;
            std::set<std::string> used;
            for (auto& oe : a.effects) used.insert(Trim(oe.id));
            while (used.count(std::format("effect{}", n))) ++n;
            CopyBuf(e.id, std::format("effect{}", n));
            a.effects.push_back(e);
        };
        addEffect("passive", "EffectAddPassiveButton");
        ImGuiMCP::SameLine();
        addEffect("threshold", "EffectAddThresholdButton");
        ImGuiMCP::SameLine();
        addEffect("spend", "EffectAddSpendButton");
        ImGuiMCP::SameLine();
        addEffect("gate", "EffectAddGateButton");
    }
    ImGuiMCP::Separator();
    if (ImGuiMCP::CollapsingHeader(GetUIString("EffectDiscoveryHeader").c_str())) {
        if (!g_shoutDiscovery.empty())
            ImGuiMCP::Text("%s", g_shoutDiscovery.c_str());
        std::vector<DiscoveredAV> sorted = g_discoveredAVs;
        std::sort(sorted.begin(), sorted.end(),
                  [](const DiscoveredAV& x, const DiscoveredAV& y) {
                      return x.effectSettings > y.effectSettings;
                  });
        int shown = 0;
        for (auto& d : sorted) {
            if (d.effectSettings <= 0 || shown >= 30) break;
            ImGuiMCP::Text("%s", FormatUIString("EffectDiscoveryConsumer", d.name,
                                                d.index, d.effectSettings)
                                     .c_str());
            ++shown;
        }
        for (auto& d : g_discoveredEntryPoints) {
            if (d.donorEntries <= 0) continue;
            ImGuiMCP::Text("%s", FormatUIString("EffectDiscoveryEntryPoint", d.name,
                                                d.index, d.donorEntries)
                                     .c_str());
        }
        for (auto& [name, file] : g_avgDeclared)
            ImGuiMCP::Text("%s",
                           FormatUIString("EffectAvgDeclared", name, file).c_str());
    }
    if (g_deleteOpenPending) {
        g_deleteOpenPending = false;
        ImGuiMCP::OpenPopup(GetUIString("RemoveAttributeTitle").c_str());
    }
    RenderDeleteModal();
}

class InputSink : public RE::BSTEventSink<RE::InputEvent*> {
public:
    static InputSink* Get() {
        static InputSink s;
        return &s;
    }
    RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* ptr,
                                          RE::BSTEventSource<RE::InputEvent*>*) override {
        if (!ptr) return RE::BSEventNotifyControl::kContinue;
        for (auto* ev = *ptr; ev; ev = ev->next) {
            if (ev->GetEventType() != RE::INPUT_EVENT_TYPE::kButton) continue;
            auto* btn = ev->AsButtonEvent();
            if (btn && btn->IsDown() && btn->HeldDuration() == 0.0f &&
                btn->GetIDCode() == 0x41) {  // F7: save selected, same path as the button
                if (g_attrs.empty()) LoadAll();
                if (auto* task = SKSE::GetTaskInterface())
                    task->AddTask([]() {
                        if (g_selected >= 0 &&
                            g_selected < static_cast<int>(g_attrs.size())) {
                            if (IsDirty(g_attrs[g_selected]))
                                SaveAttr(g_attrs[g_selected], "SaveSourceF7");
                            else
                                Log("[DAF Editor] F7: selected attribute has no unsaved "
                                    "changes, nothing saved");
                        }
                    });
            }
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};

bool AddressLibraryPresent() {
    const std::string version = REL::Module::get().version().string();
    std::string path = REL::Module::IsVR() ? "Data/SKSE/Plugins/version-" + version + ".csv"
                       : REL::Module::IsAE() ? "Data/SKSE/Plugins/versionlib-" + version + ".bin"
                                             : "Data/SKSE/Plugins/version-" + version + ".bin";
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) return true;
    SKSE::log::critical("[DAF Editor] Address Library missing: {} (runtime {})", path, version);
    return false;
}
}  // namespace

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    Log("[DAF Editor] plugin load (full editor, schema v2 herdado/definido)");
    if (!AddressLibraryPresent()) return false;
    SKSE::GetMessagingInterface()->RegisterListener(
        [](SKSE::MessagingInterface::Message* msg) {
            if (msg->type == SKSE::MessagingInterface::kDataLoaded) {
                LoadUIStrings();
                LoadAll();
                if (!SKSEMenuFramework::IsInstalled()) {
                    Log("[DAF Editor] WARNING: SKSE Menu Framework not installed, no section "
                        "registered");
                    return;
                }
                SKSEMenuFramework::SetSection("Dynamic Attribute Framework");
                LoadSettings();
                SKSEMenuFramework::AddSectionItem(GetUIString("SectionAttributes").c_str(), Render);
                SKSEMenuFramework::AddSectionItem(GetUIString("SectionFlatValues").c_str(), RenderFlatValues);
                SKSEMenuFramework::AddSectionItem(GetUIString("SectionEffects").c_str(), RenderEffects);
                SKSEMenuFramework::AddSectionItem(GetUIString("SectionSettings").c_str(), RenderSettings);
                Log("[DAF Editor] SMF section 'Dynamic Attribute Framework / Attributes' "
                    "registered");
            } else if (msg->type == SKSE::MessagingInterface::kInputLoaded) {
                RE::BSInputDeviceManager::GetSingleton()->AddEventSink(
                    static_cast<RE::BSTEventSink<RE::InputEvent*>*>(InputSink::Get()));
            }
        });
    return true;
}
