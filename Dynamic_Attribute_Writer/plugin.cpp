// Dynamic Attribute Framework - Writer (schema v2)
// No UI. Reads attribute JSON, generates the AVG TOML, resolves DAFSpareNN
// names to session indices with the DPF guards, gives each adopted slot its
// own ActorValueInfo, applies configured overrides to the player only and
// renames vanilla AVIF fullNames. Runtime has no SKSE Menu Framework dep.
//
// Schema v2 (common to Writer/Editor/HUD): "schemaVersion": 2 at the top.
// Inheritable fields are nullable: displayName, value.base,
// regen.ratePercentOfMaxPerSecond, regen.delaySeconds, regen.fixed and
// levelUp.gain. null or absent = inherited: the Writer applies nothing and
// the game/mods keep deciding. A present value = user override, applied.
// levelUp.appears stays bool (default true); type/identity unchanged.
// hud.surfaces.* is read by the HUD DLL, not here; legacy hud.* stays in the
// JSON as its fallback. Migration: no schemaVersion = v1; vanilla sentinel
// values (base 0, regen rate+delay 0, empty displayName) become null on
// read, a non-empty vanilla displayName (e.g. "Mana") stays an override,
// and concrete avg values stay overrides (framework preset, not defaults).
// Removing an override (back to null) undoes what the Writer applied: base
// and vanilla regen contributions are subtracted again (co-save ledger),
// a renamed vanilla fullName is restored to the captured original, and an
// avg regen block drops out of the generated TOML on the next game start.
// type=flat is a fixed value on a real AVG ActorValue (no
// bars via hud surfaces, appears=false by default, regen 0), published in
// effective.json with id/avgName/actorValue/type so other frameworks (DPF
// skill trees) can attach by avgName; the Writer reuses its own AVI, so a
// perkTree attached to it is preserved across applies.
// value.derived {sources: [{var, source}, ...], formula} makes the base
// target a formula of other attributes' permanent values (legacy
// {source, formula} with x migrates on read), reconciled through the same
// ledger (never stacks); a watcher thread posts a main-thread check every
// 500 ms while any derived exists, so any source change applies without
// reopening a menu. levelUp.sideEffects was removed from the schema (the
// derived formula replaces it): old files still load, the field is ignored
// and never rewritten. levelUp.appears=false hides only the level-up
// option; the skills bar is a separate HUD surface and stays.
// Effects: effects[] per attribute binds any source attribute to a
// target/consumer generically (passive avDelta/entry-point, threshold
// bands with hysteresis, spend pool sync, gate pin), ledger-reconciled
// and watcher-driven; see the Effects section below. No preset effects.
// The Writer also publishes DynamicAttributes/effective.json (live effective
// values + which fields are overrides) for the Editor, on load and reload,
// rewriting the file only when the payload actually changes.
#include <atomic>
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
#include <list>
#include <map>
#include <optional>
#include <set>
#include <thread>
#include <string>
#include <vector>
#include <algorithm>
#include <cctype>
#include <nlohmann/json.hpp>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

namespace {
constexpr const char* kAttrDir = "Data/SKSE/Plugins/DynamicAttributes/Attributes";
constexpr const char* kIniPath = "Data/SKSE/Plugins/DynamicAttributes/DynamicAttributes.ini";
constexpr const char* kLogPath = "Data/SKSE/Plugins/DynamicAttributes/DynamicAttributeWriter.log";
constexpr const char* kAvgTomlPath = "Data/SKSE/Plugins/ActorValueData/DynamicAttributes_AVG.toml";
constexpr const char* kAvgDir = "Data/SKSE/Plugins/ActorValueData";
constexpr const char* kEffectivePath = "Data/SKSE/Plugins/DynamicAttributes/effective.json";
constexpr const char* kPrefix = "DAFSpare";

bool g_debug = true;
int g_spares = 4;
std::uint32_t g_hotkey = 0x44;  // F10 (DIK), legacy HotkeyReload
// Hot-reload triggers, same model as Dynamic Perk Framework Settings
// : reapply only on menu open and/or configurable
// hotkey. First load of the game is mandatory, switches ignored.
bool g_hotReloadOnMenuOpen = true;
bool g_hotReloadOnHotkey = true;
bool g_hotReloadRequireShift = true;
std::uint32_t g_hotReloadKeyCode = 0x0D;  // DIK equals, DPF default
std::ofstream g_log;
std::atomic<bool> g_hasDerived{false};  // any value.derived loaded (watcher gate)
extern std::atomic<bool> g_hasEffects;   // defined in the Effects section
extern std::atomic<bool> g_hasSpendGate;

std::string Timestamp() {
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%H:%M:%S", &tm);
    return buf;
}
void Log(const std::string& msg, bool force = false) {
    if (!g_debug && !force) return;
    if (!g_log.is_open()) {
        std::error_code ec;
        std::filesystem::create_directories("Data/SKSE/Plugins/DynamicAttributes", ec);
        g_log.open(kLogPath, std::ios::app);
    }
    if (g_log.is_open()) { g_log << "[" << Timestamp() << "] " << msg << "\n"; g_log.flush(); }
    // no ConsoleLog::Print per line. Menu-open and click
    // paths log dozens of lines; printing each to the game console on the
    // main thread was part of a reported hitch.
    // The file log above keeps every line.
}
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
            nlohmann::json j = nlohmann::json::parse(f);
            if (!j.is_object()) throw std::runtime_error("root is not an object");
            int applied = 0;
            for (auto it = j.begin(); it != j.end(); ++it) {
                if (!it.value().is_string()) continue;
                std::string v = it.value().get<std::string>();
                if (v.empty()) continue;
                merged[it.key()] = v;
                ++applied;
            }
            Log(std::format("[DAF Writer] UIStrings {} applied {} keys from {}",
                            low == "uistrings.json" ? "base" : "override", applied,
                            path.string()),
                true);
        } catch (const std::exception& ex) {
            Log(std::format("[DAF Writer] WARNING: UIStrings file {} skipped: {}",
                            path.string(), ex.what()),
                true);
        } catch (...) {
            Log(std::format("[DAF Writer] WARNING: UIStrings file {} skipped: unknown error",
                            path.string()),
                true);
        }
    }
    g_uiStrings = std::move(merged);
    g_uiStringsLoaded = true;
    Log(std::format("[DAF Writer] UIStrings loaded {} keys", g_uiStrings.size()), true);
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
        {"SectionFlatValues", "Flat Values"},
        {"SectionSettings", "Settings"},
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
std::string Trim(std::string s) {
    auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}
// a NEW ini created externally in the MO2 overwrite while
// the game runs is not in the USVFS tree built at launch, so opening the
// virtual path keeps reading the mod-folder ini (or nothing). Resolve
// the ini through the same real directories as the attribute JSONs
// (overwrite p30 over mod p20), defined after CollectAttributeFiles.
std::filesystem::path ResolveIniPath();
std::string IniCandidatesSignature();
void LoadIni() {
    // Defaults first: the winning ini replaces the whole file (MO2
    // priority), it does not merge with the shadowed copy, and deleting
    // an overwrite ini must revert to the mod ini / defaults.
    g_debug = true;
    g_spares = 4;
    g_hotkey = 0x44;
    g_hotReloadOnMenuOpen = true;
    g_hotReloadOnHotkey = true;
    g_hotReloadRequireShift = true;
    g_hotReloadKeyCode = 0x0D;
    auto iniPath = ResolveIniPath();
    std::ifstream f(iniPath);
    if (!f.is_open()) {
        Log("[DAF Writer] ini not found, defaults (debug=1 spares=4 hotkey=F10)", true);
        return;
    }
    std::map<std::string, std::string> kv;
    std::string line;
    while (std::getline(f, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        kv[Trim(line.substr(0, eq))] = Trim(line.substr(eq + 1));
    }
    try {
        if (kv.count("DebugLogging")) g_debug = std::stoi(kv["DebugLogging"]) != 0;
        if (kv.count("Spares")) g_spares = std::stoi(kv["Spares"]);
        if (kv.count("HotReloadOnMenuOpen")) g_hotReloadOnMenuOpen = kv["HotReloadOnMenuOpen"] == "1";
        if (kv.count("HotReloadOnHotkey")) g_hotReloadOnHotkey = kv["HotReloadOnHotkey"] == "1";
        if (kv.count("HotReloadRequireShift"))
            g_hotReloadRequireShift = kv["HotReloadRequireShift"] == "1";
        if (kv.count("HotReloadKeyCode")) {
            g_hotReloadKeyCode =
                static_cast<std::uint32_t>(std::stoul(kv["HotReloadKeyCode"], nullptr, 0));
            g_hotkey = g_hotReloadKeyCode;
        } else if (kv.count("HotkeyReload")) {
            // Legacy DAF ini: keep the configured key working as before.
            g_hotkey = static_cast<std::uint32_t>(std::stoul(kv["HotkeyReload"], nullptr, 0));
            g_hotReloadKeyCode = g_hotkey;
            if (!kv.count("HotReloadRequireShift")) g_hotReloadRequireShift = false;
        }
    } catch (...) {}
    static std::string loggedIni;
    if (iniPath.string() != loggedIni) {
        loggedIni = iniPath.string();
        Log("[DAF Writer] ini source: " + loggedIni, true);
    }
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
            Log(std::format("[DAF Writer] MO2 discovery: base={} profile='{}' modlist={}",
                            base.string(), profile, g_mo2ModlistCache.string()), true);
            return true;
        }
    }
    static bool denounced = false;
    if (!denounced) {
        denounced = true;
        Log(std::format("[DAF Writer] WARNING: MO2 base {} found from anchor but no "
                        "ModOrganizer.ini instance matches it; new-mod discovery off",
                        base.string()), true);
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
        Log(std::format("[DAF Writer] MO2 modlist scan profile='{}' {}", g_mo2ProfileCache, scan), true);
    }
    return out;
}
std::string g_attrCandidateSig;
// Real Attributes directories, cached for the session (they do not move).
// File scope so ResolveIniPath can reuse them: the ini lives in the
// parent (DynamicAttributes) of each of these.
std::map<std::string, std::pair<std::filesystem::path, int>> g_cachedRealAttrDirs;
// Launch-mapped anchor dirs only (overwrite/known mod), probed once;
// g_cachedRealAttrDirs is anchors + fresh modlist scan, refreshed on
// every collect and every ini resolution ().
std::map<std::string, std::pair<std::filesystem::path, int>> g_anchorRealAttrDirs;
bool g_anchorProbed = false;
std::vector<AttrFileRef> CollectAttributeFiles(bool allCandidates = false);
void RefreshDiscovery() {
    if (!g_anchorProbed) { CollectAttributeFiles(); return; }
    auto merged = g_anchorRealAttrDirs;
    for (auto& [key, dirPrio] : ScanModlistAttrDirs(g_anchorRealAttrDirs)) {
        auto it = merged.find(key);
        if (it == merged.end() || dirPrio.second > it->second.second)
            merged[key] = dirPrio;
    }
    g_cachedRealAttrDirs = merged;
}
std::vector<AttrFileRef> CollectAttributeFiles(bool allCandidates) {
    std::error_code ec;
    std::vector<AttrFileRef> candidates;
    auto consider = [&](const std::filesystem::path& p, int prio, const char* source) {
        if (LowerAscii(p.extension().string()) != ".json") return;
        candidates.push_back({p.filename().string(), p, prio, source});
    };
    // measured 17 Dec, this collect ran on the HUD
    // main thread every 60 frames and took 900-1465ms (virtual USVFS
    // enumeration + a CreateFile/GetFinalPathNameByHandle probe per
    // file), freezing the game about once a second: the hitch opening
    // skills and clicking the level-up box. The real directories do not
    // move during a session, so resolve them once and afterwards only
    // enumerate/stat the real dirs (new JSON creation there is still
    // detected, ). Virtual candidates are duplicates of the
    // real ones at lower priority and are skipped once dirs are known.
    const bool firstCollect = !g_anchorProbed;
    bool hasOverwriteDir = false;
    for (auto& [key, dirPrio] : g_anchorRealAttrDirs)
        if (dirPrio.second >= kPrioOverwrite) hasOverwriteDir = true;
    std::vector<std::filesystem::path> virtualFiles;
    if (firstCollect) {
        for (auto& e : std::filesystem::directory_iterator(kAttrDir, ec)) {
            virtualFiles.push_back(e.path());
            consider(e.path(), 10, "virtual");
        }
    }
    // Real directories behind the virtual path, deduped, best priority kept.
    std::map<std::string, std::pair<std::filesystem::path, int>> realDirs = g_anchorRealAttrDirs;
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
    // Re-probe the overwrite anchors until one resolves: if log/effective
    // did not exist at the first collect, the overwrite directory is
    // unknown and a JSON/ini created there later would stay invisible
    // for the whole session. Once found, zero probes ().
    if (firstCollect || !hasOverwriteDir) {
        probeParentAttrs(kLogPath, kPrioOverwrite);
        probeParentAttrs(kEffectivePath, kPrioOverwrite);
        if (firstCollect) {
            probeParentAttrs(kIniPath, kPrioKnownMod);
            for (auto& vp : virtualFiles) {
                auto real = RealPathOfVirtual(vp);
                if (!real.empty()) addRealDir(real.parent_path(), kPrioKnownMod);
            }
        }
        g_anchorRealAttrDirs = realDirs;
        g_anchorProbed = true;
    }
    // fresh modlist scan on every collect, so a mod
    // folder created/enabled with the game open enters here and a
    // removed/disabled one leaves, without touching the anchors.
    for (auto& [key, dirPrio] : ScanModlistAttrDirs(g_anchorRealAttrDirs)) {
        auto it = realDirs.find(key);
        if (it == realDirs.end() || dirPrio.second > it->second.second)
            realDirs[key] = dirPrio;
    }
    g_cachedRealAttrDirs = realDirs;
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
            Log(std::format("[DAF Writer] attribute real dirs (USVFS new-file bypass):{}",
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
// Winning ini by MO2 priority among the real DynamicAttributes dirs
// (overwrite over mod), virtual path only when no real ini exists.
std::filesystem::path ResolveIniPath() {
    RefreshDiscovery();
    std::filesystem::path best;
    int bestPrio = -1;
    for (auto& [key, dirPrio] : g_cachedRealAttrDirs) {
        auto cand = dirPrio.first.parent_path() / "DynamicAttributes.ini";
        std::error_code ec;
        if (std::filesystem::is_regular_file(cand, ec) && dirPrio.second > bestPrio) {
            best = cand;
            bestPrio = dirPrio.second;
        }
    }
    return best.empty() ? std::filesystem::path(kIniPath) : best;
}
// Every ini candidate (present or missing), so creating/deleting/editing
// an ini in the overwrite or the mod folder changes the config signature
// and the menu-open/hotkey trigger reloads it in the same session.
std::string IniCandidatesSignature() {
    RefreshDiscovery();
    std::vector<std::string> parts;
    if (g_cachedRealAttrDirs.empty()) {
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
    for (auto& [key, dirPrio] : g_cachedRealAttrDirs) {
        auto cand = dirPrio.first.parent_path() / "DynamicAttributes.ini";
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
                if (r == 0.0) return Fail("division by zero");
                out /= r;
            } else return true;
        }
    }
    bool Unary(double& out) {
        if (++depth > 64) { --depth; return Fail("formula too deeply nested"); }
        bool ok;
        if (Eat('-')) { ok = Unary(out); out = -out; }
        else if (Eat('+')) ok = Unary(out);
        else ok = Primary(out);
        --depth;
        return ok;
    }
    bool Args(std::vector<double>& args) {
        if (!Eat('(')) return Fail("expected '(' after function name");
        if (Eat(')')) return true;
        while (true) {
            double v;
            if (!Expr(v)) return false;
            args.push_back(v);
            if (Eat(',')) continue;
            if (Eat(')')) return true;
            return Fail("expected ',' or ')' in function call");
        }
    }
    bool Primary(double& out) {
        Skip();
        if (Eat('(')) {
            if (!Expr(out)) return false;
            if (!Eat(')')) return Fail("expected ')'");
            return true;
        }
        if (std::isdigit(static_cast<unsigned char>(*p)) || *p == '.') {
            char* end = nullptr;
            out = std::strtod(p, &end);
            if (end == p) return Fail("bad number");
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
                return Fail(std::format("variable '{}' has no source", name));
            std::vector<double> a;
            if (!Args(a)) return false;
            auto need = [&](std::size_t n) {
                return a.size() == n ||
                       Fail(std::format("{} expects {} argument(s), got {}", name, n, a.size()));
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
                if (a[0] < 0.0) return Fail("sqrt of a negative number");
                out = std::sqrt(a[0]);
            }
            else if (name == "pow") { if (!need(2)) return false; out = std::pow(a[0], a[1]); }
            return true;
        }
        return Fail(*p ? std::format("unexpected '{}'", *p) : std::string("unexpected end of formula"));
    }
};
// Evaluate with the named variables bound. False + error on parse error,
// a variable without a source, division by zero, sqrt of negative, or a
// non-finite result; caller keeps the last valid target.
bool Eval(const std::string& formula, const Vars& vars, double& out, std::string& error) {
    if (formula.empty()) { error = "empty formula"; return false; }
    Parser ps{formula.c_str(), &vars, "", 0};
    if (!ps.Expr(out)) { error = ps.error; return false; }
    ps.Skip();
    if (*ps.p) { error = std::format("trailing '{}' after formula", *ps.p); return false; }
    if (!std::isfinite(out)) { error = "result is not finite"; return false; }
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
    if (error == "division by zero" || error == "sqrt of a negative number" ||
        error == "result is not finite") {
        error.clear();
        return true;
    }
    return false;
}
}  // namespace DerivedExpr

const std::vector<std::string>& ReservedVars();  // formula namespace, below
bool IsReservedVar(const std::string& var);

struct Attribute {
    std::string id;
    int revision = 0;
    int schemaVersion = 1;   // absent in JSON = v1 (migrated on read)
    std::string kind;        // "avg" | "vanilla"
    std::string avgName;     // kind=avg
    int vanillaIndex = -1;   // kind=vanilla
    // Nullable = inheritable (schema v2). nullopt = inherited, never applied.
    std::optional<std::string> displayName;
    std::string type = "pool";
    std::optional<float> base;
    // Derived base: when present it replaces base as the reconcile
    // target; each var is its source's permanent value.
    struct Derived {
        struct Source { std::string var; std::string source; };
        std::vector<Source> sources;
        std::string formula;
    };
    std::optional<Derived> derived;
    // Generic effect binding (effects[]). See ApplyEffects below.
    struct Effect {
        std::string id;
        std::string kind;  // passive | threshold | spend | gate
        bool enabled = true;
        std::string scope = "player";
        std::string source;       // attribute id / AV name; empty = owner
        std::string read = "permanent";  // permanent|current|percent|missing|base
        struct Source { std::string var; std::string source; std::string read = "permanent"; };
        std::vector<Source> sources;
        std::string formula;      // empty = "a"
        std::string roundMode = "none";  // none|floor|ceil|round
        std::string target;       // AV name/id, or entry point name/index
        std::string targetType = "avDelta";  // avDelta | entryPoint | globalDelta
        std::string entryFunction = "multiply";  // add|multiply|set
        // Declarative entry-point conditions (classic-attributes cut):
        // each item lands on one parameter tab of the entry point
        // (tab 0 = perk owner, tab 1 = weapon/spell/... as discovered
        // from the entry point parameters). function is a condition
        // function name (HasKeyword, EPMagic_SpellHasSkill, ...) or its
        // numeric id; param/param2 resolve by paramType: form (EditorID
        // in the load order), actorValue (AV name/index, stored as the
        // integer), int, or auto (form, then actorValue, then int).
        // or joins this item with the next one (CK convention: OR ticked
        // on every item of a group except the last). Any unresolved
        // piece is a logged error and the effect does not apply at all,
        // never unfiltered.
        struct Condition {
            int tab = 0;
            std::string function;
            std::string param;
            std::string param2;
            std::string paramType = "auto";  // auto|form|actorValue|int
            bool orFlag = false;
            std::string op = "==";           // == != > >= < <=
            double value = 1.0;
        };
        std::vector<Condition> conditions;
        std::optional<double> enterBelow, exitAbove, enterAbove, exitBelow;
        double minSeconds = 0.0;
        std::string consumer;     // spend/gate pool AV name/id
        double costScale = 1.0;   // source points per consumer point
        double gateMin = 1.0;
        bool suppressRegen = true;
        std::string parseError;
    };
    std::vector<Effect> effects;
    std::optional<double> regenRatePercent;  // % of max per second
    std::optional<double> regenDelay;
    std::optional<bool> regenFixed;
    bool levelUpAppears = true;
    std::optional<float> gain;  // null = game setting iAVDhmsLevelUp
    std::string gainFormula;    // levelUp.gainFormula; empty = flat gain
    std::string file;
};
std::vector<Attribute> g_attrs;
std::string g_signature;

std::string FileSignature() {
    // Every candidate in the virtual listing and the real mod/overwrite
    // directories, so a JSON created with the game open changes the
    // signature and the menu-open check reloads it ().
    // ini candidates in the real overwrite/mod dirs, so a
    // new ini created in the overwrite with the game open changes the
    // signature like a new JSON does.
    return AttributeFilesSignature() + IniCandidatesSignature();
}

std::string DerivedDescribe(const Attribute::Derived& d) {
    std::string s;
    for (auto& ds : d.sources) s += std::format("{}={},", ds.var, ds.source);
    if (!s.empty()) s.pop_back();
    return std::format("{}:'{}'", s, d.formula);
}

bool LoadAttributes() {
    g_attrs.clear();
    std::error_code ec;
    if (!std::filesystem::exists(kAttrDir, ec)) {
        Log(std::format("[DAF Writer] WARNING: attributes dir missing: {}", kAttrDir), true);
        return false;
    }
    auto files = CollectAttributeFiles();
    for (auto& ref : files) {
        const auto& p = ref.path;
        try {
            std::ifstream f(p);
            nlohmann::json j = nlohmann::json::parse(f);
            Attribute a;
            a.file = ref.name;
            a.id = j.value("id", p.stem().string());
            a.revision = j.value("revision", 0);
            a.schemaVersion = j.value("schemaVersion", 1);
            if (a.schemaVersion > 2)
                Log(std::format("[DAF Writer] WARNING: {} schemaVersion={} newer than 2, reading as v2 best effort",
                                a.file, a.schemaVersion), true);
            auto ident = j.value("identity", nlohmann::json::object());
            a.kind = ident.value("kind", std::string("avg"));
            a.avgName = ident.value("avgName", std::string(""));
            a.vanillaIndex = ident.value("vanillaIndex", -1);
            // Nullable inheritable fields: null or absent = inherited.
            auto optStr = [](const nlohmann::json& o, const char* k) -> std::optional<std::string> {
                if (!o.is_object() || !o.contains(k) || o[k].is_null()) return std::nullopt;
                return o[k].get<std::string>();
            };
            auto optNum = [](const nlohmann::json& o, const char* k) -> std::optional<double> {
                if (!o.is_object() || !o.contains(k) || o[k].is_null()) return std::nullopt;
                return o[k].get<double>();
            };
            auto optBool = [](const nlohmann::json& o, const char* k) -> std::optional<bool> {
                if (!o.is_object() || !o.contains(k) || o[k].is_null()) return std::nullopt;
                return o[k].get<bool>();
            };
            auto value = j.value("value", nlohmann::json::object());
            auto regen = j.value("regen", nlohmann::json::object());
            auto lu = j.value("levelUp", nlohmann::json::object());
            a.displayName = optStr(j, "displayName");
            a.type = j.value("type", std::string("pool"));
            if (auto v = optNum(value, "base")) a.base = static_cast<float>(*v);
            if (value.is_object() && value.contains("derived") &&
                !value["derived"].is_null()) {
                auto d = value["derived"];
                Attribute::Derived der;
                der.formula = d.is_object() ? Trim(d.value("formula", std::string(""))) : "";
                if (d.is_object() && d.contains("sources") && d["sources"].is_array()) {
                    for (auto& item : d["sources"]) {
                        if (!item.is_object()) continue;
                        std::string var = DerivedExpr::NormalizeVar(
                            item.value("var", item.value("name", std::string(""))));
                        std::string src = Trim(item.value("source", std::string("")));
                        der.sources.push_back({var, src});
                    }
                } else if (d.is_object() && d.contains("sources") &&
                           d["sources"].is_object()) {
                    for (auto it = d["sources"].begin(); it != d["sources"].end(); ++it)
                        if (it.value().is_string())
                            der.sources.push_back({DerivedExpr::NormalizeVar(it.key()),
                                                   Trim(it.value().get<std::string>())});
                }
                if (der.sources.empty() && d.is_object()) {
                    // Legacy single-source shape: {source, formula} in x.
                    std::string src = Trim(d.value("source", std::string("")));
                    if (!src.empty()) der.sources.push_back({"x", src});
                }
                std::string perr;
                std::vector<std::string> varNames = ReservedVars();
                std::set<std::string> seenVars;
                for (auto& ds : der.sources) {
                    varNames.push_back(ds.var);
                    if (!DerivedExpr::IsValidVarName(ds.var))
                        perr = std::format("invalid variable name '{}'", ds.var);
                    else if (!seenVars.insert(ds.var).second)
                        perr = std::format("duplicate variable '{}'", ds.var);
                    else if (ds.source.empty())
                        perr = std::format("variable '{}' has an empty source", ds.var);
                    else if (IsReservedVar(ds.var))
                        perr = std::format("variable '{}' is reserved (formula namespace)",
                                           ds.var);
                    else if (ds.source == a.id ||
                             (!a.avgName.empty() && ds.source == a.avgName))
                        perr = std::format("variable '{}' source is the attribute itself",
                                           ds.var);
                }
                if (der.sources.empty() && perr.empty()) perr = "no sources";
                if (perr.empty() && !DerivedExpr::Validate(der.formula, varNames, perr)) {
                }
                if (!perr.empty()) {
                    std::string desc;
                    for (auto& ds : der.sources)
                        desc += std::format("{}={},", ds.var, ds.source);
                    Log(std::format("[DAF Writer] WARNING: {} value.derived ignored "
                                    "(sources='{}' formula='{}' error='{}'), base herdado/override stands",
                                    a.file, desc, der.formula, perr), true);
                } else {
                    a.derived = der;
                }
            }
            if (j.contains("effects") && j["effects"].is_array()) {
                std::set<std::string> seenEffectIds;
                for (auto& item : j["effects"]) {
                    if (!item.is_object()) continue;
                    Attribute::Effect e;
                    e.id = Trim(item.value("id", std::string("")));
                    e.kind = Trim(item.value("kind", std::string("")));
                    e.enabled = item.value("enabled", true);
                    e.scope = Trim(item.value("scope", std::string("player")));
                    if (item.contains("source") && item["source"].is_object()) {
                        e.source = Trim(item["source"].value("attribute",
                                            item["source"].value("source", std::string(""))));
                        e.read = Trim(item["source"].value("read", std::string("permanent")));
                    } else if (item.contains("source") && item["source"].is_string()) {
                        e.source = Trim(item["source"].get<std::string>());
                    }
                    if (item.contains("read") && item["read"].is_string())
                        e.read = Trim(item["read"].get<std::string>());
                    if (item.contains("sources") && item["sources"].is_array())
                        for (auto& si : item["sources"]) {
                            if (!si.is_object()) continue;
                            Attribute::Effect::Source ds;
                            ds.var = DerivedExpr::NormalizeVar(
                                si.value("var", si.value("name", std::string(""))));
                            ds.source = Trim(si.value("source",
                                                 si.value("attribute", std::string(""))));
                            ds.read = Trim(si.value("read", std::string("permanent")));
                            e.sources.push_back(ds);
                        }
                    e.formula = Trim(item.value("formula", std::string("")));
                    e.roundMode = Trim(item.value("round", std::string("none")));
                    e.target = Trim(item.value("target", std::string("")));
                    e.targetType = Trim(item.value("targetType", std::string("avDelta")));
                    e.entryFunction = Trim(item.value("entryFunction", std::string("multiply")));
                    auto optD = [&](const char* k) -> std::optional<double> {
                        if (item.contains(k) && item[k].is_number())
                            return item[k].get<double>();
                        return std::nullopt;
                    };
                    e.enterBelow = optD("enterBelow");
                    e.exitAbove = optD("exitAbove");
                    e.enterAbove = optD("enterAbove");
                    e.exitBelow = optD("exitBelow");
                    e.minSeconds = item.value("minSeconds", 0.0);
                    e.consumer = Trim(item.value("consumer", std::string("")));
                    if (item.contains("cost") && item["cost"].is_object())
                        e.costScale = item["cost"].value("scale", 1.0);
                    e.costScale = item.value("costScale", e.costScale);
                    if (item.contains("gate") && item["gate"].is_object())
                        e.gateMin = item["gate"].value("min", 1.0);
                    e.gateMin = item.value("gateMin", e.gateMin);
                    e.suppressRegen = item.value("suppressRegen", true);
                    if (item.contains("conditions") && item["conditions"].is_array())
                        for (auto& ci : item["conditions"]) {
                            if (!ci.is_object()) continue;
                            Attribute::Effect::Condition c;
                            c.tab = ci.value("tab", 0);
                            c.function = Trim(ci.value("function", std::string("")));
                            if (ci.contains("param") && ci["param"].is_string())
                                c.param = Trim(ci["param"].get<std::string>());
                            else if (ci.contains("param") && ci["param"].is_number())
                                c.param = std::format("{}", ci["param"].get<long long>());
                            if (ci.contains("param2") && ci["param2"].is_string())
                                c.param2 = Trim(ci["param2"].get<std::string>());
                            else if (ci.contains("param2") && ci["param2"].is_number())
                                c.param2 = std::format("{}", ci["param2"].get<long long>());
                            c.paramType = Trim(ci.value("paramType", std::string("auto")));
                            c.orFlag = ci.value("or", false);
                            c.op = Trim(ci.value("op", std::string("==")));
                            c.value = ci.value("value", 1.0);
                            e.conditions.push_back(c);
                        }
                    // Threshold default read is percent of the pool.
                    if (e.kind == "threshold" && !item.contains("read") &&
                        !(item.contains("source") && item["source"].is_object() &&
                          item["source"].contains("read")))
                        e.read = "percent";
                    if (e.id.empty()) e.parseError = "effect without id";
                    else if (!seenEffectIds.insert(e.id).second)
                        e.parseError = "duplicate effect id '" + e.id + "'";
                    else if (e.kind != "passive" && e.kind != "threshold" &&
                             e.kind != "spend" && e.kind != "gate")
                        e.parseError = "unknown kind '" + e.kind + "'";
                    else if ((e.kind == "passive" || e.kind == "threshold") &&
                             e.target.empty())
                        e.parseError = "passive/threshold without target";
                    else if ((e.kind == "spend" || e.kind == "gate") &&
                             e.consumer.empty())
                        e.parseError = "spend/gate without consumer";
                    else if (e.kind == "threshold" && !e.enterBelow && !e.enterAbove)
                        e.parseError = "threshold without enterBelow/enterAbove";
                    else if ((e.kind == "passive" || e.kind == "threshold") &&
                             e.targetType != "avDelta" &&
                             e.targetType != "entryPoint" &&
                             e.targetType != "globalDelta")
                        e.parseError = "unknown targetType '" + e.targetType + "'";
                    else if (!e.conditions.empty() && e.targetType != "entryPoint")
                        e.parseError = "conditions[] only apply to targetType entryPoint";
                    if (e.parseError.empty())
                        for (auto& c : e.conditions) {
                            if (c.tab < 0)
                                e.parseError = "condition with negative tab";
                            else if (c.function.empty())
                                e.parseError = "condition without function";
                            else if (c.paramType != "auto" && c.paramType != "form" &&
                                     c.paramType != "actorValue" && c.paramType != "int")
                                e.parseError = "condition paramType '" + c.paramType +
                                               "' unknown (auto|form|actorValue|int)";
                            else if (c.op != "==" && c.op != "!=" && c.op != ">" &&
                                     c.op != ">=" && c.op != "<" && c.op != "<=")
                                e.parseError = "condition op '" + c.op + "' unknown";
                            if (!e.parseError.empty()) break;
                        }
                    if (e.parseError.empty() &&
                        (e.kind == "passive" || e.kind == "threshold")) {
                        std::vector<std::string> varNames = ReservedVars();
                        for (auto& ds : e.sources) {
                            if (IsReservedVar(ds.var))
                                e.parseError = "variable '" + ds.var +
                                               "' is reserved (formula namespace)";
                            varNames.push_back(ds.var);
                        }
                        std::string perr;
                        std::string fml = e.formula.empty() ? "a" : e.formula;
                        if (e.parseError.empty() &&
                            !DerivedExpr::Validate(fml, varNames, perr))
                            e.parseError = "formula '" + fml + "': " + perr;
                    }
                    if (!e.parseError.empty())
                        Log(std::format("[DAF Writer] WARNING: {} effect '{}' ignored: {}",
                                        a.file, e.id, e.parseError), true);
                    else
                        Log(std::format("[DAF Writer] effect loaded {}/{} kind={} source={} "
                                        "read={} target={}({}) consumer={} formula='{}'",
                                        a.id, e.id, e.kind,
                                        e.source.empty() ? a.id : e.source, e.read,
                                        e.target, e.targetType, e.consumer, e.formula));
                    if (!e.conditions.empty() && e.parseError.empty()) {
                        std::string desc;
                        for (auto& c : e.conditions)
                            desc += std::format(" [tab{} {}({}){}{:.2f}{}]", c.tab,
                                                c.function, c.param, c.op, c.value,
                                                c.orFlag ? " OR" : "");
                        Log(std::format("[DAF Writer] effect {}/{} conditions:{}", a.id,
                                        e.id, desc), true);
                    }
                    a.effects.push_back(e);
                }
            }
            a.regenRatePercent = optNum(regen, "ratePercentOfMaxPerSecond");
            a.regenDelay = optNum(regen, "delaySeconds");
            a.regenFixed = optBool(regen, "fixed");
            a.levelUpAppears = lu.value("appears", true);
            if (auto v = optNum(lu, "gain")) a.gain = static_cast<float>(*v);
            if (lu.is_object() && lu.contains("gainFormula") &&
                lu["gainFormula"].is_string()) {
                a.gainFormula = Trim(lu["gainFormula"].get<std::string>());
                std::string perr;
                if (!a.gainFormula.empty() &&
                    !DerivedExpr::Validate(a.gainFormula, ReservedVars(), perr)) {
                    Log(std::format("[DAF Writer] WARNING: {} gainFormula '{}' ignored: {}",
                                    a.file, a.gainFormula, perr), true);
                    a.gainFormula.clear();
                }
            }
            if (lu.is_object() && lu.contains("sideEffects"))
                Log(std::format("[DAF Writer] {} levelUp.sideEffects present in old file, "
                                "ignored (removed from schema, derived formula replaces it)",
                                a.file), true);
            // v1 migration (also guards v2): an empty displayName is never a
            // real override. Vanilla sentinels base 0 / regen 0 were preset
            // defaults, not user edits, so they become inherited. Concrete
            // avg values stay overrides; a non-empty vanilla displayName
            // ("Mana") stays an override. A concrete v1 gain stays an
            // override too (not a listed sentinel); v2 presets null it.
            if (a.displayName && a.displayName->empty()) a.displayName.reset();
            if (a.schemaVersion < 2 && a.kind == "vanilla") {
                if (a.base && *a.base == 0.0f) a.base.reset();
                if (a.regenRatePercent && *a.regenRatePercent == 0.0 &&
                    a.regenDelay && *a.regenDelay == 0.0) {
                    a.regenRatePercent.reset();
                    a.regenDelay.reset();
                    a.regenFixed.reset();
                }
            }
            g_attrs.push_back(a);
            auto field = [](const char* name, bool isOverride, const std::string& val) {
                return std::format("{}={}", name, isOverride ? "override(" + val + ")" : std::string("herdado"));
            };
            Log(std::format("[DAF Writer] attribute loaded id={} rev={} schema=v{}{} kind={} type={} avgName={} vanilla={} file={} {} {} {} {} {} {} derived={} appears={} source={}",
                            a.id, a.revision, a.schemaVersion, a.schemaVersion < 2 ? " (migrated)" : "",
                            a.kind, a.type, a.avgName, a.vanillaIndex, a.file,
                            field("displayName", a.displayName.has_value(), a.displayName.value_or("")),
                            field("base", a.base.has_value(), a.base ? std::format("{:.1f}", *a.base) : ""),
                            field("regenRate", a.regenRatePercent.has_value(),
                                  a.regenRatePercent ? std::format("{:.2f}", *a.regenRatePercent) : ""),
                            field("regenDelay", a.regenDelay.has_value(),
                                  a.regenDelay ? std::format("{:.2f}", *a.regenDelay) : ""),
                            field("regenFixed", a.regenFixed.has_value(),
                                  a.regenFixed ? (*a.regenFixed ? "true" : "false") : ""),
                            field("gain", a.gain.has_value(), a.gain ? std::format("{:.1f}", *a.gain) : ""),
                            a.derived ? DerivedDescribe(*a.derived) : std::string("none"),
                            a.levelUpAppears, ref.source));
        } catch (const std::exception& ex) {
            Log(std::format("[DAF Writer] WARNING: bad JSON {}: {}", p.string(), ex.what()), true);
        }
    }
    g_hasDerived.store(std::any_of(g_attrs.begin(), g_attrs.end(),
                                   [](const Attribute& a) { return a.derived.has_value(); }));
    {
        bool anyEffects = false, anySpendGate = false;
        for (auto& a : g_attrs)
            for (auto& e : a.effects)
                if (e.enabled && e.parseError.empty()) {
                    anyEffects = true;
                    if (e.kind == "spend" || e.kind == "gate") anySpendGate = true;
                }
        g_hasEffects.store(anyEffects);
        g_hasSpendGate.store(anySpendGate);
    }
    g_signature = FileSignature();
    return !g_attrs.empty();
}

// ---- AVG TOML generation -------------------------------------------------
std::set<std::string> DeclaredNamesIn(const std::filesystem::path& p) {
    std::set<std::string> names;
    std::ifstream f(p);
    std::string line;
    while (std::getline(f, line)) {
        line = Trim(line);
        if (line.size() > 2 && line.front() == '[' && line.back() == ']') {
            std::string sec = line.substr(1, line.size() - 2);
            if (sec == "Include") continue;
            auto dot = sec.find('.');
            names.insert(dot == std::string::npos ? sec : sec.substr(0, dot));
        }
    }
    return names;
}
std::string FmtNum(double v) {
    std::string s = std::format("{:.4f}", v);
    while (!s.empty() && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s += "0";
    return s;
}
void GenerateAvgToml() {
    // Desired names: avg attributes first, then spares up to g_spares extra.
    std::vector<std::string> desired;
    std::map<std::string, const Attribute*> byAvg;
    for (auto& a : g_attrs) if (a.kind == "avg" && !a.avgName.empty()) {
        desired.push_back(a.avgName); byAvg[a.avgName] = &a;
    }
    int spareCount = 0;
    for (int i = 1; spareCount < g_spares && i < 100; ++i) {
        std::string n = std::format("{}{:02d}", kPrefix, i);
        if (std::find(desired.begin(), desired.end(), n) == desired.end()) {
            desired.push_back(n); ++spareCount;
        }
    }
    // Never remove a name we already declared (AVG read it at startup).
    std::set<std::string> keep(desired.begin(), desired.end());
    for (auto& n : DeclaredNamesIn(kAvgTomlPath)) keep.insert(n);
    // Collision scan against other mods' TOMLs.
    std::set<std::string> collided;
    std::error_code ec;
    for (auto& e : std::filesystem::directory_iterator(kAvgDir, ec)) {
        if (e.path().extension() != ".toml") continue;
        if (e.path().filename() == "DynamicAttributes_AVG.toml") continue;
        for (auto& n : DeclaredNamesIn(e.path()))
            if (keep.count(n)) {
                collided.insert(n);
                Log(std::format("[DAF Writer] WARNING: name {} already declared by {} - not redeclaring", n, e.path().filename().string()), true);
            }
    }
    std::string out =
        "# GENERATED by Dynamic Attribute Framework Writer. Do not edit by hand.\n"
        "# Declares DAFSpareNN Adaptive actor values for the Actor Value Generator.\n"
        "# No [Include] section: Phase 1 proves whether AVG declares without an .esl.\n\n";
    std::vector<std::string> ordered(keep.begin(), keep.end());
    std::sort(ordered.begin(), ordered.end());
    for (auto& n : ordered) {
        if (collided.count(n)) continue;
        out += std::format("[{}]\ntype = \"Adaptive\"\n", n);
        auto it = byAvg.find(n);
        if (it != byAvg.end() && it->second->regenRatePercent) {
            // AVG wiki: regen.rate/delay are float() formulas (TOML strings),
            // regen.fixed=false means rate is a percent of the maximum.
            // Rate override present (0 included: explicit no-regen). Delay /
            // fixed inherited fall back to the AVG defaults 0 / false, since
            // the TOML block cannot express "inherit" per field.
            const Attribute& a = *it->second;
            out += std::format("regen.rate = \"{}\"\nregen.delay = \"{}\"\nregen.fixed = {}\n",
                               FmtNum(*a.regenRatePercent),
                               FmtNum(a.regenDelay.value_or(0.0)),
                               a.regenFixed.value_or(false) ? "true" : "false");
            if (!a.regenDelay || !a.regenFixed)
                Log(std::format("[DAF Writer] {} regen override rate={:.2f} delay={} fixed={} (herdado delay/fixed use AVG defaults 0/false in TOML)",
                                a.id, *a.regenRatePercent,
                                a.regenDelay ? std::format("{:.2f}", *a.regenDelay) : std::string("herdado"),
                                a.regenFixed ? (*a.regenFixed ? "true" : "false") : "herdado"));
        } else if (it != byAvg.end() && (it->second->regenDelay || it->second->regenFixed)) {
            // Delay/fixed override without a rate override cannot be
            // expressed to AVG; the Editor should edit regen as a group.
            Log(std::format("[DAF Writer] WARNING: {} regen delay/fixed override without rate override - not applied to AVG TOML (rate herdado)",
                            it->second->id), true);
        }
        out += "\n";
    }
    std::string existing;
    { std::ifstream f(kAvgTomlPath); existing.assign(std::istreambuf_iterator<char>(f), {}); }
    if (existing == out) {
        Log("[DAF Writer] AVG TOML unchanged, not rewriting");
        return;
    }
    std::filesystem::create_directories(kAvgDir, ec);
    std::ofstream f(kAvgTomlPath, std::ios::trunc);
    f << out;
    Log(std::format("[DAF Writer] AVG TOML written ({} names) - takes effect next game start", ordered.size()), true);
}

// ---- Slot resolution (DPF guards) ---------------------------------------
std::map<std::string, std::uint32_t> g_adopted;      // avgName -> index (sticky)
std::map<std::uint32_t, RE::ActorValueInfo*> g_avi;  // index -> own AVI
std::list<std::string> g_liveNames;                  // enumName backing store

bool ListExtended(const RE::ActorValueList* list) {
    if (!list) return false;
    const auto base = REL::Module::get().base();
    const auto v = reinterpret_cast<std::uintptr_t>(list);
    return !(v >= base && (v - base) < 0x10000000);
}
RE::ActorValueInfo* InfoSafe(std::uint32_t av) {
    auto* list = RE::ActorValueList::GetSingleton();
    if (!list) return nullptr;
    if (av < static_cast<std::uint32_t>(RE::ActorValue::kTotal)) return list->actorValues[av];
    bool ours = false;
    for (auto& [n, idx] : g_adopted) if (idx == av) ours = true;
    if (!ours || !ListExtended(list)) return nullptr;
    return list->actorValues[av];
}

// Chained hooks behind AVG (same mechanism as DPF SkillTree).
namespace Hooks {
using GetAVI_t = RE::ActorValueInfo* (*)(RE::ActorValue);
using GetName_t = const char* (*)(RE::ActorValue);
using Lookup_t = RE::ActorValue (*)(const char*);
GetAVI_t g_prevAVI = nullptr;
GetName_t g_prevName = nullptr;
Lookup_t g_prevLookup = nullptr;
bool g_installed = false;

bool IsOurs(std::uint32_t idx) {
    for (auto& [n, i] : g_adopted) if (i == idx) return true;
    return false;
}
RE::ActorValueInfo* ThunkAVI(RE::ActorValue av) {
    auto idx = static_cast<std::uint32_t>(av);
    if (IsOurs(idx)) {
        auto it = g_avi.find(idx);
        if (it != g_avi.end() && it->second) return it->second;
    }
    if (g_prevAVI) if (auto* r = g_prevAVI(av)) return r;
    return IsOurs(idx) ? InfoSafe(idx) : nullptr;
}
const char* ThunkName(RE::ActorValue av) {
    auto idx = static_cast<std::uint32_t>(av);
    auto it = g_avi.find(idx);
    if (it != g_avi.end() && it->second && it->second->enumName) return it->second->enumName;
    return g_prevName ? g_prevName(av) : nullptr;
}
RE::ActorValue ThunkLookup(const char* name) {
    if (name && name[0]) {
        for (auto& [idx, avi] : g_avi) {
            if (!avi || !avi->enumName) continue;
            const char* a = avi->enumName; const char* b = name;
            while (*a && *b && std::tolower((unsigned char)*a) == std::tolower((unsigned char)*b)) { ++a; ++b; }
            if (!*a && !*b) return static_cast<RE::ActorValue>(idx);
        }
    }
    return g_prevLookup ? g_prevLookup(name) : RE::ActorValue::kNone;
}
void Install() {
    if (g_installed || g_adopted.empty()) return;
    // GetActorValueInfo out-of-range branch slot (FF 25) or vanilla xor/ret.
    {
        REL::Relocation<std::uintptr_t> func{RELOCATION_ID(26569, 27202)};
        const auto* b = reinterpret_cast<const std::uint8_t*>(func.address());
        Log(std::format("[DAF Writer] GetActorValueInfo prologue {:02X} {:02X} {:02X} {:02X} {:02X} {:02X} {:02X} {:02X}",
                        b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]));
        if (b[0] == 0xE9) {
            g_prevAVI = reinterpret_cast<GetAVI_t>(SKSE::GetTrampoline().write_branch<5>(func.address(), ThunkAVI));
            Log("[DAF Writer] hook GetActorValueInfo chained at E9 entry");
        } else if (b[0] == 0x81 && b[1] == 0xF9 && b[6] == 0x77) {
            const auto branch = func.address() + 8 + static_cast<std::int8_t>(b[7]);
            const auto* r = reinterpret_cast<const std::uint8_t*>(branch);
            Log(std::format("[DAF Writer] GetActorValueInfo branch bytes {:02X} {:02X} {:02X} {:02X} {:02X} {:02X}",
                            r[0], r[1], r[2], r[3], r[4], r[5]));
            if (r[0] == 0xE9) {
                g_prevAVI = reinterpret_cast<GetAVI_t>(SKSE::GetTrampoline().write_branch<5>(branch, ThunkAVI));
                Log("[DAF Writer] hook GetActorValueInfo chained at E9 branch (AVG)");
            } else
            if (r[0] == 0xFF && r[1] == 0x25) {
                const auto disp = *reinterpret_cast<const std::int32_t*>(branch + 2);
                const auto slot = branch + 6 + disp;
                g_prevAVI = *reinterpret_cast<GetAVI_t*>(slot);
                const auto ours = reinterpret_cast<std::uintptr_t>(&ThunkAVI);
                const auto expected = reinterpret_cast<std::uintptr_t>(g_prevAVI);
                if (REL::safe_write(slot, &ours, sizeof(ours), &expected, sizeof(expected)))
                    Log(std::format("[DAF Writer] hook GetActorValueInfo chained, prev={:X}", expected));
                else Log("[DAF Writer] WARNING: GetActorValueInfo slot write failed", true);
            } else if (r[0] == 0x33 && r[1] == 0xC0 && r[2] == 0xC3 &&
                       (r[3] == 0xCC || r[3] == 0x90) && (r[4] == 0xCC || r[4] == 0x90)) {
                SKSE::GetTrampoline().write_branch<5>(branch, ThunkAVI);
                Log("[DAF Writer] hook GetActorValueInfo on vanilla branch");
            } else Log("[DAF Writer] WARNING: GetActorValueInfo branch unexpected, not hooking", true);
        } else Log("[DAF Writer] WARNING: GetActorValueInfo prologue unexpected, not hooking", true);
    }
    // GetActorValueName / LookupActorValueByName: AVG patches entry with E9.
    {
        REL::Relocation<std::uintptr_t> func{RELOCATION_ID(26561, 27192)};
        if (*reinterpret_cast<const std::uint8_t*>(func.address()) == 0xE9) {
            g_prevName = reinterpret_cast<GetName_t>(SKSE::GetTrampoline().write_branch<5>(func.address(), ThunkName));
            Log("[DAF Writer] hook GetActorValueName chained behind AVG");
        } else Log("[DAF Writer] WARNING: GetActorValueName entry is not E9, not hooking", true);
    }
    {
        REL::Relocation<std::uintptr_t> func{RELOCATION_ID(26570, 27203)};
        if (*reinterpret_cast<const std::uint8_t*>(func.address()) == 0xE9) {
            g_prevLookup = reinterpret_cast<Lookup_t>(SKSE::GetTrampoline().write_branch<5>(func.address(), ThunkLookup));
            Log("[DAF Writer] hook LookupActorValueByName chained behind AVG");
        } else Log("[DAF Writer] WARNING: LookupActorValueByName entry is not E9, not hooking", true);
    }
    g_installed = true;
}
}  // namespace Hooks

void ResolveSlots() {
    auto* list = RE::ActorValueList::GetSingleton();
    if (!ListExtended(list)) {
        Log(std::format("[DAF Writer] WARNING: ActorValueList at {:X} is the static game list, AVG extended list not present - no slot adopted",
                        reinterpret_cast<std::uintptr_t>(list)), true);
        return;
    }
    const auto total = static_cast<std::uint32_t>(RE::ActorValue::kTotal);
    for (std::uint32_t av = total; av < total + 64; ++av) {
        const char* name = RE::ActorValueList::GetActorValueName(static_cast<RE::ActorValue>(av));
        if (!name || !std::string_view(name).starts_with(kPrefix)) continue;
        if (!g_adopted.count(name)) {
            g_adopted[name] = av;
            Log(std::format("[DAF Writer] resolved {} -> index {} (name proof + heap list proof)", name, av), true);
        }
    }
    if (g_adopted.empty())
        Log("[DAF Writer] WARNING: no DAFSpareNN name resolved in 164..227 - AVG did not declare our TOML (missing [Include]? TOML not in virtual Data?)", true);
    Hooks::Install();
}

// displayName here is the EFFECTIVE name: the override, or avgName itself
// when inherited, so removing an override restores the slot name.
RE::ActorValueInfo* EnsureOwnAVI(std::uint32_t av, const std::string& avgName, const std::string& displayName) {
    auto* list = RE::ActorValueList::GetSingleton();
    if (!ListExtended(list)) return nullptr;
    bool ours = false;
    for (auto& [n, idx] : g_adopted) if (idx == av) ours = true;
    if (!ours) return nullptr;
    if (auto it = g_avi.find(av); it != g_avi.end()) {
        list->actorValues[av] = it->second;
        const char* cur = it->second->GetFullName();
        if (!displayName.empty() && (!cur || displayName != cur)) it->second->SetFullName(displayName.c_str());
        return it->second;
    }
    auto* factory = RE::IFormFactory::GetFormFactoryByType(RE::FormType::ActorValueInfo);
    if (!factory) { Log("[DAF Writer] WARNING: no ActorValueInfo factory", true); return nullptr; }
    auto* form = factory->Create();
    auto* avi = form ? form->As<RE::ActorValueInfo>() : nullptr;
    if (!avi) { Log("[DAF Writer] WARNING: factory did not create ActorValueInfo", true); return nullptr; }
    avi->InitializeData();
    g_liveNames.push_back(avgName);
    avi->enumName = g_liveNames.back().c_str();
    avi->abbreviation = avgName.substr(0, 4).c_str();
    avi->type = RE::ActorValueInfo::ActorValueType::kAttribute;
    avi->flags.set(RE::ActorValueInfo::ActorValueFlag::kCanHaveModifiers);
    avi->computeBaseFunc = nullptr;
    avi->perkTree = nullptr;
    avi->perkTreeWidth = 0;
    if (void* mem = RE::malloc(sizeof(RE::ActorValueInfo::Skill))) {
        auto* sk = static_cast<RE::ActorValueInfo::Skill*>(mem);
        sk->useMult = 1.0f; sk->offsetMult = 0.0f; sk->improveMult = 1.0f; sk->improveOffset = 0.0f;
        avi->skill = sk;
    } else avi->skill = nullptr;
    avi->isNthAICachedCurrentValue = 0;
    avi->isNthAICachedMaxValue = 0;
    if (!displayName.empty()) avi->SetFullName(displayName.c_str());
    list->actorValues[av] = avi;
    g_avi[av] = avi;
    Log(std::format("[DAF Writer] own AVI installed index={} enumName={} fullName='{}' formID={:08X}",
                    av, avi->enumName, avi->GetFullName() ? avi->GetFullName() : "", avi->formID), true);
    return avi;
}

// ---- Apply ---------------------------------------------------------------
// Contribution ledger: what the Writer itself added on top of the inherited
// value, per attribute and field. Persisted in the co-save. Override present
// reconciles by difference (never stacks, never wipes level-up gains or mod
// changes underneath); override removed (back to herdado) subtracts the
// contribution again. Without a ledger entry (co-save lost) a baked-in
// vanilla contribution cannot be told apart from the inherited value.
struct AppliedEntry { float contribution = 0.0f; float lastOverride = 0.0f; };
std::map<std::string, AppliedEntry> g_baseApplied;   // attr id -> base
std::map<std::string, AppliedEntry> g_regenApplied;  // attr id -> vanilla regen AV
// Base overrides removed this session: re-adding one reconciles against the
// live inherited base (which may include level-up gains) instead of the
// avg first-sight absolute set.
std::set<std::string> g_baseOverrideRemoved;
struct LedgerEntry { std::string attrId; int level = 0; float gain = 0.0f; };
std::vector<LedgerEntry> g_ledger;  // Phase 3: one entry per level-up choice
// Vanilla fullName before our first rename this session (forms reload from
// plugins each start, so the first sight is the game/mods value), and the
// name we last applied per attribute, so herdado restores only our rename.
std::map<int, std::string> g_originalFullName;
std::map<std::string, std::string> g_appliedDisplayName;

void WriteEffectiveSnapshot(const char* reason);  // defined after AttrAV

// Vanilla regen actor values: HealRate 27, MagickaRate 28, StaminaRate 29.
std::int32_t VanillaRegenAV(int vanillaIndex) {
    if (vanillaIndex >= 24 && vanillaIndex <= 26) return vanillaIndex + 3;
    return -1;
}
// Game level-up gain (vanilla default 10). Gain herdado follows this setting,
// so mods that change it keep working.
float GameLevelUpGain(bool* fromSetting = nullptr) {
    if (auto* coll = RE::GameSettingCollection::GetSingleton())
        if (auto* setting = coll->GetSetting("iAVDhmsLevelUp")) {
            if (fromSetting) *fromSetting = true;
            return static_cast<float>(setting->GetInteger());
        }
    if (fromSetting) *fromSetting = false;
    return 10.0f;
}
// Generic formula variable namespace, available in value.derived,
// effects[] and levelUp.gainFormula formulas. Reserved names cannot be
// reused as named sources. Meanings (self = the attribute the formula
// belongs to; for effects, the source attribute):
//   level      character level
//   attrLevel  self permanent value (flat level / pool maximum)
//   permanent, perm, maxv   same permanent value
//   current, cur            self current value
//   percent, pct            current / permanent * 100
//   base                    self base value
//   gain                    self configured level-up gain (flat)
//   regenRate               self regen rate (vanilla rate AV permanent,
//                           or the configured AVG rate)
//   regenDelay              self configured regen delay
// For a derived target the self values exclude the derived contribution
// itself, so a formula reading them cannot feed back into its own target.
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
float EffectiveGain(const Attribute& a, const char** source = nullptr);  // below
void AddNamespaceVars(DerivedExpr::Vars& vars, RE::ActorValueOwner* owner,
                      const Attribute& self, std::int32_t selfAV,
                      double excludeContribution = 0.0) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    vars["level"] = player ? player->GetLevel() : 1;
    vars["gain"] = EffectiveGain(self);
    double regenRate = self.regenRatePercent.value_or(0.0);
    std::int32_t regenAV = self.kind == "vanilla" ? VanillaRegenAV(self.vanillaIndex) : -1;
    if (owner && regenAV >= 0)
        regenRate = owner->GetPermanentActorValue(static_cast<RE::ActorValue>(regenAV));
    vars["regenRate"] = regenRate;
    vars["regenDelay"] = self.regenDelay.value_or(0.0);
    double permanent = 0.0, current = 0.0, base = 0.0;
    if (owner && selfAV >= 0) {
        auto v = static_cast<RE::ActorValue>(selfAV);
        permanent = owner->GetPermanentActorValue(v) - excludeContribution;
        current = owner->GetActorValue(v) - excludeContribution;
        base = owner->GetBaseActorValue(v) - excludeContribution;
    }
    vars["attrLevel"] = permanent;
    vars["permanent"] = permanent;
    vars["perm"] = permanent;
    vars["maxv"] = permanent;
    vars["current"] = current;
    vars["cur"] = current;
    vars["percent"] = permanent > 0.0 ? current / permanent * 100.0 : 0.0;
    vars["pct"] = vars["percent"];
    vars["base"] = base;
}
// Level-up gain actually applied: gainFormula over the namespace when
// configured (gain = the flat configured gain), else the flat gain.
// A broken formula logs and falls back to the flat gain, never to zero.
float EffectiveGainValue(const Attribute& a, RE::ActorValueOwner* owner,
                         std::int32_t av, std::string* describe = nullptr) {
    const char* src = nullptr;
    float flat = EffectiveGain(a, &src);
    if (a.gainFormula.empty()) {
        if (describe) *describe = src ? src : "flat";
        return flat;
    }
    DerivedExpr::Vars vars;
    AddNamespaceVars(vars, owner, a, av);
    double out = 0.0;
    std::string error;
    if (!DerivedExpr::Eval(a.gainFormula, vars, out, error) || out < 0.0) {
        Log(std::format("[DAF Writer] WARNING: {} gainFormula '{}' failed ({}), "
                        "using flat gain {:.2f}",
                        a.id, a.gainFormula,
                        error.empty() ? std::format("negative {:.2f}", out) : error, flat),
            true);
        if (describe) *describe = "gainFormula-error-flat";
        return flat;
    }
    if (describe)
        *describe = std::format("gainFormula '{}' level={:.0f} attrLevel={:.2f} gain={:.2f}",
                                a.gainFormula, vars["level"], vars["attrLevel"], flat);
    return static_cast<float>(out);
}
float EffectiveGain(const Attribute& a, const char** source) {
    if (a.gain) {
        if (source) *source = "override";
        return *a.gain;
    }
    bool fromSetting = false;
    float gain = GameLevelUpGain(&fromSetting);
    if (source) *source = fromSetting ? "gameSetting:iAVDhmsLevelUp" : "fallback";
    return gain;
}

// Reconcile one numeric override against the ledger. currentEffective is the
// value the override targets right now (player base for value.base, permanent
// regen rate for vanilla regen). absoluteFirst (avg base only): first sight
// sets the base outright so an AVG-persisted base never stacks; contribution
// is then the override itself, matching the pre-v2 delta semantics.
void ReconcileOverride(std::map<std::string, AppliedEntry>& ledger, const Attribute& a,
                       const char* field, const std::optional<float>& overrideValue,
                       RE::ActorValueOwner* owner, std::int32_t av,
                       float currentEffective, bool absoluteFirst) {
    auto actorValue = static_cast<RE::ActorValue>(av);
    auto it = ledger.find(a.id);
    if (!overrideValue) {
        if (it != ledger.end()) {
            owner->ModBaseActorValue(actorValue, -it->second.contribution);
            Log(std::format("[DAF Writer] {} {} override removed -> herdado, contribution {:+.2f} subtracted, base now {:.2f}",
                            a.id, field, it->second.contribution, owner->GetBaseActorValue(actorValue)), true);
            ledger.erase(it);
        } else {
            Log(std::format("[DAF Writer] {} {} herdado, nothing applied (effective {:.2f})",
                            a.id, field, currentEffective));
        }
        return;
    }
    float target = *overrideValue;
    if (it == ledger.end()) {
        float contribution;
        if (absoluteFirst) {
            contribution = target;
            if (std::fabs(target - owner->GetBaseActorValue(actorValue)) > 0.001f)
                owner->SetBaseActorValue(actorValue, target);
        } else {
            contribution = target - currentEffective;
            if (std::fabs(contribution) > 0.001f)
                owner->ModBaseActorValue(actorValue, contribution);
        }
        ledger[a.id] = {contribution, target};
        Log(std::format("[DAF Writer] {} {} override {:.2f} applied (effective was {:.2f}, contribution {:+.2f}, base now {:.2f})",
                        a.id, field, target, currentEffective, contribution,
                        owner->GetBaseActorValue(actorValue)), true);
    } else {
        float diff = target - it->second.lastOverride;
        if (std::fabs(diff) > 0.001f) {
            owner->ModBaseActorValue(actorValue, diff);
            it->second.contribution += diff;
        }
        it->second.lastOverride = target;
        Log(std::format("[DAF Writer] {} {} override {:.2f} reconciled (diff {:+.2f}, contribution {:+.2f}, base now {:.2f})",
                        a.id, field, target, diff, it->second.contribution,
                        owner->GetBaseActorValue(actorValue)));
    }
}


// ---- Derived base () ----------------------------------
// Target = formula(vars), each var = permanent value of its source (base +
// permanent modifiers, so a drained pool source does not shrink the target;
// equipment and perk permanent modifiers do count). The target feeds the
// existing ReconcileOverride ledger, so changing any source reconciles by
// difference and removing value.derived subtracts the whole contribution.
std::map<std::string, std::map<std::string, double>> g_derivedLastVars;
std::map<std::string, double> g_derivedLastTarget;
std::map<std::string, float> g_derivedExpectedBase;  // base after our last apply
// Level-up bonus on a derived attribute: a pick (or any external base
// increase) on the derived target is kept here and added to the formula
// target, so a calculated attribute can still be improved by level-up
// instead of the gain being reconciled away. Persisted in the co-save;
// reconciled through the same ledger, so it never stacks on reapply and
// the formula part still recalculates when sources move.
std::map<std::string, float> g_derivedBonus;
std::map<std::string, std::string> g_derivedLastError;
std::set<std::string> g_derivedCycleIds;
std::string g_derivedCycleSig;
std::atomic<bool> g_derivedWatcherStarted{false};
std::atomic<bool> g_derivedCheckPending{false};
void EnsureDerivedWatcher();  // defined after ApplyAll

const Attribute* FindAttrByIdOrAvg(const std::string& source) {
    for (auto& a : g_attrs) if (a.id == source) return &a;
    for (auto& a : g_attrs) if (!a.avgName.empty() && a.avgName == source) return &a;
    return nullptr;
}
std::int32_t DerivedSourceAV(const std::string& source) {
    if (const Attribute* a = FindAttrByIdOrAvg(source)) {
        if (a->kind == "vanilla") return a->vanillaIndex;
        auto it = g_adopted.find(a->avgName);
        return it == g_adopted.end() ? -1 : static_cast<std::int32_t>(it->second);
    }
    std::string low = LowerAscii(source);
    if (low == "health") return 24;
    if (low == "magicka" || low == "mana") return 25;
    if (low == "stamina") return 26;
    if (low == "carryweight") return 32;
    auto adopted = g_adopted.find(source);
    if (adopted != g_adopted.end()) return static_cast<std::int32_t>(adopted->second);
    try {
        std::size_t used = 0;
        int idx = std::stoi(source, &used);
        if (used == source.size() && idx >= 0 &&
            idx < static_cast<int>(RE::ActorValue::kTotal) + 64)
            return idx;
    } catch (...) {
    }
    // Raw ActorValue name fallback (e.g. "OneHanded", "DAFSpare03").
    const auto total = static_cast<std::uint32_t>(RE::ActorValue::kTotal);
    for (std::uint32_t av = 0; av < total + 64; ++av) {
        const char* name = RE::ActorValueList::GetActorValueName(static_cast<RE::ActorValue>(av));
        if (name && LowerAscii(name) == low) return static_cast<std::int32_t>(av);
    }
    return -1;
}
// Apply order with derived sources first (chains), cycle members named and
// skipped by DerivedTarget. Non-derived attributes keep config order.
std::vector<const Attribute*> DerivedApplyOrder() {
    std::vector<const Attribute*> order;
    std::map<std::string, int> state;  // id -> 1 visiting, 2 done
    std::vector<std::string> stack;
    std::set<std::string> cycleIds;
    std::function<void(const Attribute&)> visit = [&](const Attribute& a) {
        if (state[a.id] == 2) return;
        if (state[a.id] == 1) {
            auto it = std::find(stack.begin(), stack.end(), a.id);
            for (auto i = it; i != stack.end(); ++i) cycleIds.insert(*i);
            cycleIds.insert(a.id);
            return;
        }
        state[a.id] = 1;
        stack.push_back(a.id);
        if (a.derived)
            // Every source first, even when not itself derived: its base
            // must be applied before its permanent value is read.
            for (auto& ds : a.derived->sources)
                if (const Attribute* src = FindAttrByIdOrAvg(ds.source)) visit(*src);
        stack.pop_back();
        state[a.id] = 2;
        order.push_back(&a);
    };
    for (auto& a : g_attrs) visit(a);
    g_derivedCycleIds = cycleIds;
    if (!cycleIds.empty()) {
        std::string sig;
        for (auto& id : cycleIds) sig += id + "->";
        if (sig != g_derivedCycleSig) {
            g_derivedCycleSig = sig;
            Log(std::format("[DAF Writer] WARNING: derived cycle involving {}, "
                            "those targets keep their last valid value, the rest applies",
                            sig), true);
        }
    } else {
        g_derivedCycleSig.clear();
    }
    return order;
}
std::optional<float> DerivedKeepLast(const Attribute& a, const std::string& why) {
    if (g_derivedLastError[a.id] != why) {
        g_derivedLastError[a.id] = why;
        auto it = g_baseApplied.find(a.id);
        Log(std::format("[DAF Writer] WARNING: derived {} {} - keeping {}",
                        a.id, why,
                        it != g_baseApplied.end()
                            ? std::format("last valid target {:.2f}", it->second.lastOverride)
                            : std::string("inherited base (nothing applied yet)")), true);
    }
    auto it = g_baseApplied.find(a.id);
    if (it != g_baseApplied.end()) return it->second.lastOverride;
    return std::nullopt;
}
// The base reconcile target: derived formula when present, else value.base.
std::optional<float> BaseTarget(const Attribute& a, RE::ActorValueOwner* owner) {
    if (!a.derived) {
        g_derivedLastVars.erase(a.id);
        g_derivedLastTarget.erase(a.id);
        g_derivedExpectedBase.erase(a.id);
        g_derivedLastError.erase(a.id);
        return a.base;
    }
    if (g_derivedCycleIds.count(a.id))
        return DerivedKeepLast(a, std::format("is in a derived cycle ({})",
                                              DerivedDescribe(*a.derived)));
    DerivedExpr::Vars vars;
    std::string varsDesc;
    for (auto& ds : a.derived->sources) {
        std::int32_t srcAV = DerivedSourceAV(ds.source);
        if (srcAV < 0 || !owner)
            return DerivedKeepLast(
                a, std::format("source '{}' for variable '{}' unresolved (av={} owner={})",
                               ds.source, ds.var, srcAV, owner != nullptr));
        double v = owner->GetPermanentActorValue(static_cast<RE::ActorValue>(srcAV));
        vars[ds.var] = v;
        varsDesc += std::format("{}={}(av={},permanent={:.2f}) ", ds.var, ds.source, srcAV, v);
    }
    {
        std::int32_t selfAV = a.kind == "vanilla"
                                  ? a.vanillaIndex
                                  : (g_adopted.count(a.avgName)
                                         ? static_cast<std::int32_t>(g_adopted[a.avgName])
                                         : -1);
        auto led = g_baseApplied.find(a.id);
        double exclude = led != g_baseApplied.end() ? led->second.contribution : 0.0;
        AddNamespaceVars(vars, owner, a, selfAV, exclude);
    }
    double target = 0.0;
    std::string error;
    if (!DerivedExpr::Eval(a.derived->formula, vars, target, error) || target < 0.0) {
        if (error.empty()) error = std::format("negative result {:.2f}", target);
        return DerivedKeepLast(a, std::format("formula '{}' at {}: {}",
                                              a.derived->formula, varsDesc, error));
    }
    g_derivedLastError.erase(a.id);
    auto lastT = g_derivedLastTarget.find(a.id);
    auto lastV = g_derivedLastVars.find(a.id);
    bool varsMoved = lastV == g_derivedLastVars.end() || lastV->second != vars;
    if (lastT == g_derivedLastTarget.end() || std::fabs(lastT->second - target) > 0.001 ||
        varsMoved)
        Log(std::format("[DAF Writer] derived {} target={:.2f} from {}formula='{}'",
                        a.id, target, varsDesc, a.derived->formula), true);
    float bonus = g_derivedBonus.count(a.id) ? g_derivedBonus[a.id] : 0.0f;
    if (std::fabs(bonus) > 0.001f) {
        target += bonus;
        varsDesc += std::format("levelUpBonus={:+.2f} ", bonus);
    }
    g_derivedLastVars[a.id] = vars;
    g_derivedLastTarget[a.id] = target;
    return static_cast<float>(target);
}
// A level-up gain (or any external base change) on a derived target is
// absorbed into the ledger and the level-up bonus first: the reconcile
// target is formula + bonus, so the gain stays exactly once (never
// stacks on reapply) and the formula part keeps recalculating.
void AbsorbDerivedDrift(const Attribute& a, std::int32_t av, RE::ActorValueOwner* owner) {
    if (!a.derived || !owner) return;
    auto led = g_baseApplied.find(a.id);
    auto exp = g_derivedExpectedBase.find(a.id);
    if (led == g_baseApplied.end() || exp == g_derivedExpectedBase.end()) return;
    float curBase = owner->GetBaseActorValue(static_cast<RE::ActorValue>(av));
    float drift = curBase - exp->second;
    if (std::fabs(drift) > 0.001f) {
        led->second.contribution += drift;
        led->second.lastOverride += drift;
        g_derivedBonus[a.id] += drift;
        Log(std::format("[DAF Writer] derived {} base change {:+.2f} kept as level-up "
                        "bonus (bonus now {:+.2f}, base {:.2f}); formula target adds "
                        "the bonus, so the pick is not reconciled away",
                        a.id, drift, g_derivedBonus[a.id], curBase), true);
    }
}
void NoteDerivedApplied(const Attribute& a, std::int32_t av, RE::ActorValueOwner* owner) {
    if (a.derived && owner)
        g_derivedExpectedBase[a.id] =
            owner->GetBaseActorValue(static_cast<RE::ActorValue>(av));
}


// ---- Effects (generic action/event/effect binding, first cut) ------------
// effects[] in any attribute file. Nothing is preset: source, target,
// consumer and formula all come from the config, for vanilla, AVG and
// other mods' ActorValues alike.
//   passive:   formula(source) -> avDelta on a target AV (permanent
//              modifier, ledger-reconciled, never stacks) or -> hidden
//              perk entry point value (add/multiply/set, any entry point
//              the game exposes, e.g. ModBuyPrices / ModSellPrices /
//              ModPlayerIntimidation / ModSpellCost / ModShoutOK).
//   threshold: same application, only while the source read is inside a
//              band; enter/exit are separate (hysteresis) plus an optional
//              minimum time in the band, so regen at the edge cannot flap.
//   spend:     a consumer pool (magicka, stamina, health, or any pool AV)
//              is pinned to what the source pool can pay; every drain the
//              game makes on the consumer (cast, sprint, power attack,
//              block, bow zoom, ward, another mod) is charged to the
//              source, every restore/refund is credited back. Vanilla
//              pool regen is suppressed through the ledger while active,
//              so the source regen is the only refill and the gate the
//              game already has (insufficient magicka/stamina message and
//              meter blink) fires from the pinned value. costScale is
//              source points charged per consumer point.
//   gate:      while the source read is below gateMin the consumer pool
//              is pinned to 0 (the action cannot start); when the source
//              recovers the consumer value from before the pin returns.
//              The consumer still pays its own cost while open.
// Source reads: permanent | current | percent | missing | base. Formula
// variables: a (the read), cur, perm, maxv, pct of the source, plus any
// named sources[] entries, same parser as value.derived.
// Player only in this cut (scope field reserved, non-player scopes are
// logged and not applied). One spend/gate owner per consumer: a second
// owner is an error state, never silent last-wins.
struct EffectState {
    std::string status = "pending";  // applied|active|inactive|error|pending
    std::string error;
    double sourceValue = 0.0;
    bool hasSourceValue = false;
    double computed = 0.0;
    bool hasComputed = false;
    double appliedDelta = 0.0;
    std::int32_t appliedAV = -1;
    bool thresholdActive = false;
    double thresholdSince = 0.0;  // steady seconds of last band change
    // spend/gate sync
    bool syncInit = false;
    float lastPinned = 0.0f;
    float gateSaved = 0.0f;
    bool gateClosed = false;
    double totalSpent = 0.0;
    std::int32_t consumerAV = -1;
    std::int32_t sourceAV = -1;
    // shout consumer (consumer == "shout", spend/gate)
    bool shoutInit = false;
    bool shoutBlocked = false;
    bool shoutTimerOurs = false;
    float shoutLastTimer = 0.0f;
    double shoutNextCost = 0.0;
    double shoutRecovery = 0.0;      // effective seconds of last shout
    double shoutMult = 1.0;
    double shoutLastAt = 0.0;        // steady seconds of last charged shout
    int shoutLevel = -1;             // 0-based variation of last shout
    std::string shoutName;
    double voiceTimer = 0.0;
    double voicePoints = 0.0;
    double voiceRate = 0.0;
    // Real vanilla shout cooldown (HighProcessData): voiceRecoveryTime
    // is the remaining seconds, counted down by the game and returned
    // verbatim by Actor::GetVoiceRecoveryTime (disassembled). The old
    // Actor.voiceTimer pin/clear touched an unrelated field, so the
    // vanilla cooldown and its top ShoutMeter kept running and a
    // blocked shout still fired once vanilla recovery expired.
    double voiceRecovery = 0.0;   // remaining vanilla recovery seconds
    double voiceElapsed = 0.0;    // HighProcessData.voiceTimeElapsed
    int voiceState = 0;           // VOICE_STATE raw value
    int shoutVariation = -1;      // currentShoutVariation raw value
    float shoutLastRecovery = 0.0f;  // recovery after our last write
    int shoutLastVoiceState = -1;
    bool shoutPinOurs = false;    // blocked pin on voiceRecoveryTime
    // entry point perk (kept allocated for the session, reused on re-add)
    RE::BGSPerk* perk = nullptr;
    RE::BGSEntryPointFunctionDataOneValue* perkData = nullptr;
    bool perkAdded = false;
    std::string perkSignature;  // target/function/conditions the perk was built for
    std::string lastLogKey;
};
std::map<std::string, EffectState> g_effectState;  // ownerId/effectId
struct EffectLedgerEntry { float contribution = 0.0f; std::int32_t av = -1; };
std::map<std::string, EffectLedgerEntry> g_effectLedger;   // avDelta, co-save
struct GlobalLedgerEntry { float contribution = 0.0f; std::string editorID; };
std::map<std::string, GlobalLedgerEntry> g_globalLedger;   // globalDelta, co-save DAF4
std::map<std::int32_t, float> g_effectRegenApplied;        // consumer regen AV
std::atomic<bool> g_hasEffects{false};
std::atomic<bool> g_hasSpendGate{false};

std::string EffectKey(const Attribute& a, const Attribute::Effect& e) {
    return a.id + "/" + e.id;
}
// The shout consumer is not an ActorValue: it is the equipped shout and
// its vanilla voiceTimer cooldown. consumer "shout" (spend or gate) binds
// any pool attribute to shouting; see SyncShout below.
bool IsShoutConsumer(const std::string& consumer) {
    std::string c;
    for (char ch : consumer)
        c += static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return c == "shout" || c == "shouts";
}
constexpr std::int32_t kShoutConsumerAV = -2;  // ownership sentinel
// Blocked-shout feedback for the HUD: the Writer publishes the latest
// blocked attempt and the HUD flashes that attribute bar. One small file,
// rewritten only on a blocked attempt (never per tick).
struct ShoutGateInfo {
    bool blocked = false;
    std::string attribute;  // bar to flash (source attribute id)
    std::string effect;
    double cost = 0.0;
    double current = 0.0;
};
ShoutGateInfo g_shoutGate;
bool g_shoutEffectiveDirty = false;  // shout state changed since effective.json
long long g_shoutFeedbackSeq = 0;
void WriteShoutFeedback(const char* reason) {
    // Unique across sessions so the HUD never mistakes a new blocked
    // press for the stale feedback file of a previous session.
    long long nowSec = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now()
                               .time_since_epoch())
                           .count();
    g_shoutFeedbackSeq = std::max(g_shoutFeedbackSeq + 1, nowSec);
    nlohmann::json j;
    j["seq"] = g_shoutFeedbackSeq;
    j["attribute"] = g_shoutGate.attribute;
    j["effect"] = g_shoutGate.effect;
    j["reason"] = reason;
    j["cost"] = g_shoutGate.cost;
    j["current"] = g_shoutGate.current;
    std::error_code ec;
    std::filesystem::create_directories(
        "Data/SKSE/Plugins/DynamicAttributes", ec);
    const char* tmp =
        "Data/SKSE/Plugins/DynamicAttributes/feedback.json.tmp";
    const char* dst = "Data/SKSE/Plugins/DynamicAttributes/feedback.json";
    { std::ofstream f(tmp, std::ios::trunc); if (!f) return; f << j.dump(2); }
    std::filesystem::rename(tmp, dst, ec);
    if (ec) { std::ofstream f(dst, std::ios::trunc); if (f) f << j.dump(2); }
    Log(std::format("[DAF Writer] shout feedback seq={} attribute={} "
                    "reason={} cost={:.2f} current={:.2f}",
                    g_shoutFeedbackSeq, g_shoutGate.attribute, reason,
                    g_shoutGate.cost, g_shoutGate.current),
        true);
}
// While a spend shout consumer owns the equipped shout, the vanilla
// top-center ShoutMeter must not show a vanilla recharge: the pool bar
// is the indicator. GetFillPct reads GetVoiceRecoveryTime, which we pin
// above zero while blocked, so without this hook the meter would show
// a recharge exactly when the pool says no. Returning 100 (full) makes
// HUDMeter fade it out. Only while the consumer is active; a power in
// the slot or no consumer keeps the vanilla meter untouched.
std::atomic<bool> g_shoutMeterSuppressed{false};
namespace ShoutMeterHook {
using GetFillPct_t = float (*)(RE::ShoutMeter*);
GetFillPct_t g_origGetFillPct = nullptr;
float GetFillPct(RE::ShoutMeter* meter) {
    if (g_shoutMeterSuppressed.load()) {
        if (meter) meter->cooldown = 0.0f;
        return 100.0f;
    }
    return g_origGetFillPct ? g_origGetFillPct(meter) : 100.0f;
}
void Install() {
    REL::Relocation<std::uintptr_t> vtbl{RE::ShoutMeter::VTABLE[0]};
    g_origGetFillPct =
        reinterpret_cast<GetFillPct_t>(vtbl.write_vfunc(5, &GetFillPct));
    Log(std::format("[DAF Writer] ShoutMeter GetFillPct hook slot05 orig={:X}",
                    reinterpret_cast<std::uintptr_t>(g_origGetFillPct)),
        true);
}
}  // namespace ShoutMeterHook
std::int32_t EffectAttrAV(const Attribute& a) {
    if (a.kind == "vanilla") return a.vanillaIndex;
    auto it = g_adopted.find(a.avgName);
    return it == g_adopted.end() ? -1 : static_cast<std::int32_t>(it->second);
}
double EffectNowSeconds() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
// Read one AV in the requested mode. maxv is the permanent value (the
// pool maximum the vanilla meter uses is permanent + temporary; percent
// here is current/permanent, documented in the report).
bool EffectReadAV(RE::ActorValueOwner* owner, std::int32_t av,
                  const std::string& read, double& out) {
    if (!owner || av < 0) return false;
    auto v = static_cast<RE::ActorValue>(av);
    double cur = owner->GetActorValue(v);
    double perm = owner->GetPermanentActorValue(v);
    if (read == "current") out = cur;
    else if (read == "percent") out = perm > 0.0 ? cur / perm * 100.0 : 0.0;
    else if (read == "missing") out = perm - cur;
    else if (read == "base") out = owner->GetBaseActorValue(v);
    else out = perm;  // permanent (default)
    return true;
}
std::int32_t EffectResolveAV(const Attribute& ownerAttr, const std::string& name) {
    if (name.empty()) return EffectAttrAV(ownerAttr);
    return DerivedSourceAV(name);
}
// Consumer discovery: which loaded records already read/write each AV
// (magic effects by primary/secondary AV) and which entry points have
// donor perk entries in the load order. Published in effective.json so
// the Editor dropdowns list real consumers, not a hardcoded catalogue.
struct ConsumerInfo {
    int effectSettings = 0;
    std::vector<std::string> sample;
};
std::map<std::int32_t, ConsumerInfo> g_consumers;
std::map<int, int> g_entryPointDonors;
std::map<int, int> g_conditionFunctionUses;  // condition function id -> donor uses
struct GlobalInfo { std::string editorID; float value = 0.0f; bool constant = false; };
std::vector<GlobalInfo> g_globals;
// Condition parameter forms by category, discovered once from the load
// order and published in effective.json so the Editor parameter picker
// lists real EditorIDs (keywords first: HasKeyword/WeapTypeBow), the
// same categories the DPF condition editor caches.
struct ConditionFormInfo {
    std::string editorID;
    std::string name;
    std::uint32_t formID = 0;
};
std::map<std::string, std::vector<ConditionFormInfo>> g_conditionForms;
bool g_consumersScanned = false;
// Condition function names by id (FUNCTION_DATA::FunctionID enum names
// without the k prefix), so JSON can name HasKeyword /
// EPMagic_SpellHasSkill instead of a bare number. Published in
// effective.json for the Editor dropdown.
const char* ConditionFunctionName(int id);
int ResolveConditionFunction(const std::string& name);
void ScanConsumers() {
    if (g_consumersScanned) return;
    auto* handler = RE::TESDataHandler::GetSingleton();
    if (!handler) return;
    g_consumersScanned = true;
    auto& effects = handler->GetFormArray<RE::EffectSetting>();
    for (auto* mgef : effects) {
        if (!mgef) continue;
        for (auto av : {mgef->data.primaryAV, mgef->data.secondaryAV}) {
            auto idx = static_cast<std::int32_t>(av);
            if (idx < 0 || idx >= static_cast<std::int32_t>(RE::ActorValue::kTotal) + 64)
                continue;
            auto& info = g_consumers[idx];
            ++info.effectSettings;
            if (info.sample.size() < 5 && mgef->GetFormEditorID() &&
                mgef->GetFormEditorID()[0])
                info.sample.push_back(mgef->GetFormEditorID());
        }
    }
    auto& perks = handler->GetFormArray<RE::BGSPerk>();
    int donorEntries = 0;
    // One donor condition sample per entry point, logged so the exact
    // tab/function/param/op/or shape the load order uses is visible
    // before trusting a declarative conditions[] filter.
    std::set<int> sampledEP;
    for (auto* perk : perks) {
        if (!perk) continue;
        for (auto* entry : perk->perkEntries) {
            if (!entry || entry->GetType() != RE::PERK_ENTRY_TYPE::kEntryPoint)
                continue;
            auto* ep = static_cast<RE::BGSEntryPointPerkEntry*>(entry);
            int epIdx = static_cast<int>(ep->entryData.entryPoint.get());
            ++g_entryPointDonors[epIdx];
            ++donorEntries;
            std::string sample;
            for (std::size_t tab = 0; tab < ep->conditions.size(); ++tab)
                for (auto* item = ep->conditions[tab].head; item; item = item->next) {
                    int fn = static_cast<int>(item->data.functionData.function.get());
                    ++g_conditionFunctionUses[fn];
                    if (sampledEP.count(epIdx)) continue;
                    std::uintptr_t raw = reinterpret_cast<std::uintptr_t>(
                        item->data.functionData.params[0]);
                    std::string paramDesc = std::format("raw={:#x}", raw);
                    if (raw > 0x10000 && (raw & 0x7) == 0) {
                        auto* form = reinterpret_cast<RE::TESForm*>(raw);
                        if (RE::TESForm::LookupByID(form->formID) == form &&
                            form->GetFormEditorID() && form->GetFormEditorID()[0])
                            paramDesc = std::format("form={}", form->GetFormEditorID());
                    } else if (raw <= 0x10000) {
                        paramDesc = std::format("int={}", raw);
                    }
                    sample += std::format(" [tab{} {}({}) op{} val{:.3f}{}]", tab,
                                          ConditionFunctionName(fn), paramDesc,
                                          static_cast<int>(item->data.flags.opCode),
                                          item->data.flags.global
                                              ? -999.0f
                                              : item->data.comparisonValue.f,
                                          item->data.flags.isOR ? " OR" : "");
                }
            if (!sample.empty() && sampledEP.insert(epIdx).second) {
                float donorValue = -999.0f;
                if (ep->functionData &&
                    ep->functionData->GetType() ==
                        RE::BGSEntryPointFunctionData::ENTRY_POINT_FUNCTION_DATA::kOneValue)
                    donorValue = static_cast<RE::BGSEntryPointFunctionDataOneValue*>(
                                     ep->functionData)
                                     ->data;
                Log(std::format("[DAF Writer] donor sample ep={} fn={} value={:.4f} "
                                "perk={} tabs={} conditions:{}",
                                epIdx, static_cast<int>(ep->entryData.function.get()),
                                donorValue,
                                perk->GetFormEditorID() ? perk->GetFormEditorID() : "?",
                                ep->conditions.size(), sample),
                    true);
            }
        }
    }
    g_globals.clear();
    for (auto* g : handler->GetFormArray<RE::TESGlobal>()) {
        if (!g || !g->GetFormEditorID() || !g->GetFormEditorID()[0]) continue;
        bool constant = (g->formFlags &
                         static_cast<std::uint32_t>(
                             RE::TESGlobal::RecordFlags::kConstant)) != 0;
        g_globals.push_back({g->GetFormEditorID(), g->value, constant});
    }
    std::sort(g_globals.begin(), g_globals.end(),
              [](const GlobalInfo& x, const GlobalInfo& y) {
                  return x.editorID < y.editorID;
              });
    g_conditionForms.clear();
    auto collectForms = [&]<typename T>(const char* category) {
        auto& out = g_conditionForms[category];
        std::set<std::string> seen;
        for (auto* form : handler->GetFormArray<T>()) {
            if (!form || !form->GetFormEditorID() ||
                !form->GetFormEditorID()[0])
                continue;
            std::string editorID = form->GetFormEditorID();
            std::string low = editorID;
            for (auto& ch : low)
                ch = static_cast<char>(
                    std::tolower(static_cast<unsigned char>(ch)));
            if (!seen.insert(low).second) continue;
            const char* name = form->GetName();
            out.push_back({editorID, name ? name : "", form->formID});
        }
        std::sort(out.begin(), out.end(),
                  [](const ConditionFormInfo& x, const ConditionFormInfo& y) {
                      return x.editorID < y.editorID;
                  });
    };
    collectForms.template operator()<RE::BGSKeyword>("keywords");
    collectForms.template operator()<RE::BGSPerk>("perks");
    collectForms.template operator()<RE::TESFaction>("factions");
    collectForms.template operator()<RE::TESRace>("races");
    collectForms.template operator()<RE::EffectSetting>("magicEffects");
    collectForms.template operator()<RE::SpellItem>("spells");
    collectForms.template operator()<RE::TESQuest>("quests");
    collectForms.template operator()<RE::BGSListForm>("formLists");
    std::size_t conditionFormCount = 0;
    for (auto& [cat, forms] : g_conditionForms)
        conditionFormCount += forms.size();
    Log(std::format("[DAF Writer] effects discovery: {} magic effects scanned, "
                    "{} AVs with consumers, {} perks, {} entry-point donor entries, "
                    "{} condition functions in donor conditions, {} globals, "
                    "{} condition parameter forms",
                    effects.size(), g_consumers.size(), perks.size(), donorEntries,
                    g_conditionFunctionUses.size(), g_globals.size(),
                    conditionFormCount),
        true);
}

// ---- Entry-point pointer guard (CTD 19 Dec 2026) ------------------------
// Some entry point in the load order carries parameters.data[pi].name == 1
// (strlen(1) in WriteEffectiveSnapshot, deterministic CTD before the main
// menu, any config). Never dereference an EP pointer on trust: validate
// the address range and committed-readable pages with VirtualQuery first,
// bound the count, and only then read. A bad parameter NAME only loses its
// label; a bad count/data structure makes the tab count unknown, which the
// caller must treat as an error (never guess tabs, never apply unfiltered).
bool IsReadableRange(const void* ptr, std::size_t bytes) {
    auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    if (bytes == 0) return true;
    // Canonical user-mode range, no null page, no wrap.
    if (addr < 0x10000 || addr >= 0x0000800000000000ull) return false;
    if (addr + bytes < addr || addr + bytes > 0x0000800000000000ull)
        return false;
    std::uintptr_t cur = addr;
    const std::uintptr_t end = addr + bytes;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi,
                         sizeof(mbi)) != sizeof(mbi))
            return false;
        if (mbi.State != MEM_COMMIT) return false;
        DWORD prot = mbi.Protect & 0xFF;
        if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
        constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE |
                                    PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                                    PAGE_EXECUTE_READWRITE |
                                    PAGE_EXECUTE_WRITECOPY;
        if (!(prot & kReadable)) return false;
        auto regionEnd = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) +
                         mbi.RegionSize;
        if (regionEnd <= cur) return false;
        cur = regionEnd < end ? regionEnd : end;
    }
    return true;
}
// Copy a C string only if every byte sits in a committed readable page and
// the text is legible ASCII (EP/parameter names are plain identifiers and
// labels). Returns nullopt + reason without ever dereferencing a suspect
// pointer: each page is proven readable before its bytes are touched.
std::optional<std::string> SafeCString(const char* ptr, std::size_t maxLen,
                                       std::string& why) {
    auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    if (!ptr) { why = "null"; return std::nullopt; }
    if (addr < 0x10000 || addr >= 0x0000800000000000ull) {
        why = std::format("pointer {:#x} outside user range", addr);
        return std::nullopt;
    }
    std::string out;
    std::size_t i = 0;
    while (i <= maxLen) {
        // Prove the page holding byte i readable before touching it; scan
        // only up to that page's end, then re-prove the next page.
        std::uintptr_t byteAddr = addr + i;
        if (!IsReadableRange(reinterpret_cast<const void*>(byteAddr), 1)) {
            why = std::format("byte {} at {:#x} not committed/readable", i,
                              byteAddr);
            return std::nullopt;
        }
        std::uintptr_t pageEnd = (byteAddr & ~std::uintptr_t(0xFFF)) + 0x1000;
        while (i <= maxLen && addr + i < pageEnd) {
            unsigned char c =
                static_cast<unsigned char>(ptr[i]);  // page proven above
            if (c == 0) {
                if (out.empty()) { why = "empty string"; return std::nullopt; }
                return out;
            }
            if (c < 0x20 || c > 0x7E) {
                why = std::format("illegible byte {:#x} at offset {}", c, i);
                return std::nullopt;
            }
            out += static_cast<char>(c);
            ++i;
        }
    }
    why = std::format("no NUL within {} bytes", maxLen);
    return std::nullopt;
}
struct EpParameters {
    bool structuralOk = false;   // count/data trustworthy (tab count known)
    std::uint32_t count = 0;     // raw count as read (0 if unreadable)
    std::uintptr_t dataAddr = 0;
    std::string epName;          // sanitized, "" when illegible
    std::vector<std::string> names;    // per tab, "" when illegible
    std::vector<bool> nonActor;        // per tab, sanitized 0/1
    std::string problem;               // structural problem, "" when ok
};
// Validate ep + ep->parameters without trusting any pointer in it. Logs
// every distinct anomaly once (context + ep + pi + raw pointers), so the
// snapshot loop cannot spam and the bad EP is named in the log.
EpParameters InspectEntryPointParameters(
    RE::BGSEntryPoint::EntryPoint* ep, int epIdx,
                                         const char* context) {
    EpParameters out;
    static std::set<std::string> logged;
    auto logOnce = [&](const std::string& key, const std::string& msg) {
        if (logged.insert(key).second) Log(msg, true);
    };
    auto epAddr = reinterpret_cast<std::uintptr_t>(ep);
    if (!ep) {
        out.problem = "entry point pointer is null";
        logOnce(std::format("{}:{}:null", context, epIdx),
                std::format("[DAF Writer] WARNING: {} ep={} parameters: {}",
                            context, epIdx, out.problem));
        return out;
    }
    // Prove the fields we are about to read (name + parameters) readable
    // before touching ep at all.
    constexpr std::size_t kHeadBytes =
        sizeof(RE::BGSEntryPoint::EntryPoint);
    if (!IsReadableRange(ep, kHeadBytes)) {
        out.problem = std::format(
            "entry point {:#x} head ({} bytes) not committed/readable",
            epAddr, kHeadBytes);
        logOnce(std::format("{}:{}:{:#x}:head", context, epIdx, epAddr),
                std::format("[DAF Writer] WARNING: {} ep={} parameters: {}",
                            context, epIdx, out.problem));
        return out;
    }
    std::string why;
    if (auto name = SafeCString(ep->name, 128, why)) {
        out.epName = *name;
    } else {
        logOnce(std::format("{}:{}:{:#x}:epname", context, epIdx,
                            reinterpret_cast<std::uintptr_t>(ep->name)),
                std::format("[DAF Writer] WARNING: {} ep={} name pointer "
                            "{:#x} rejected ({}) - label dropped, not "
                            "dereferenced",
                            context, epIdx,
                            reinterpret_cast<std::uintptr_t>(ep->name), why));
    }
    out.count = ep->parameters.count;
    out.dataAddr = reinterpret_cast<std::uintptr_t>(ep->parameters.data);
    // Real entry points have 1-3 parameter tabs; 16 is a generous ceiling.
    // Anything above means the count itself is garbage (wrong layout or a
    // corrupt record), so the tab count is unknown: structural failure.
    constexpr std::uint32_t kMaxTabs = 16;
    if (out.count > kMaxTabs) {
        out.problem = std::format(
            "parameters.count={} above sane ceiling {} (data={:#x})",
            out.count, kMaxTabs, out.dataAddr);
        logOnce(std::format("{}:{}:count{}", context, epIdx, out.count),
                std::format("[DAF Writer] WARNING: {} ep={} '{}' {} - tab "
                            "count unknown, parameters ignored",
                            context, epIdx, out.epName, out.problem));
        return out;
    }
    if (out.count == 0) {
        // No tabs: data is never dereferenced, whatever it holds.
        out.structuralOk = true;
        if (out.dataAddr != 0)
            logOnce(std::format("{}:{}:count0data{:#x}", context, epIdx,
                                out.dataAddr),
                    std::format("[DAF Writer] {} ep={} '{}' parameters."
                                "count=0 data={:#x} (not dereferenced)",
                                context, epIdx, out.epName, out.dataAddr));
        return out;
    }
    using Param = std::remove_pointer_t<decltype(ep->parameters.data)>;
    if (out.dataAddr % alignof(Param) != 0 ||
        !IsReadableRange(ep->parameters.data,
                         static_cast<std::size_t>(out.count) * sizeof(Param))) {
        out.problem = std::format(
            "parameters.data={:#x} count={} ({} bytes) misaligned or not "
            "committed/readable",
            out.dataAddr, out.count,
            static_cast<std::size_t>(out.count) * sizeof(Param));
        logOnce(std::format("{}:{}:data{:#x}count{}", context, epIdx,
                            out.dataAddr, out.count),
                std::format("[DAF Writer] WARNING: {} ep={} '{}' {} - tab "
                            "count unknown, parameters ignored",
                            context, epIdx, out.epName, out.problem));
        return out;
    }
    out.structuralOk = true;
    for (std::uint32_t pi = 0; pi < out.count; ++pi) {
        // data[pi] itself is inside the range proven readable above.
        const auto& param = ep->parameters.data[pi];
        std::string nameWhy;
        if (auto name = SafeCString(param.name, 128, nameWhy)) {
            out.names.push_back(*name);
        } else {
            out.names.push_back("");
            logOnce(std::format("{}:{}:{}:{:#x}:name", context, epIdx, pi,
                                reinterpret_cast<std::uintptr_t>(param.name)),
                    std::format("[DAF Writer] WARNING: {} ep={} '{}' "
                                "parameters count={} data={:#x} tab={} name "
                                "pointer {:#x} rejected ({}) - label dropped, "
                                "not dereferenced",
                                context, epIdx, out.epName, out.count,
                                out.dataAddr, pi,
                                reinterpret_cast<std::uintptr_t>(param.name),
                                nameWhy));
        }
        // Raw byte, not bool: an invalid bool value must not be read as bool.
        unsigned char nonActorByte = 0;
        std::memcpy(&nonActorByte,
                    reinterpret_cast<const unsigned char*>(&param) +
                        sizeof(param.name),
                    1);
        if (nonActorByte > 1) {
            logOnce(std::format("{}:{}:{}:nonactor{}", context, epIdx, pi,
                                nonActorByte),
                    std::format("[DAF Writer] WARNING: {} ep={} '{}' tab={} "
                                "nonActor byte={} not 0/1 - treated as false",
                                context, epIdx, out.epName, pi, nonActorByte));
            out.nonActor.push_back(false);
        } else {
            out.nonActor.push_back(nonActorByte != 0);
        }
    }
    return out;
}
// Entry point by index or by discovered name (case/space-insensitive).
std::string NormEntryName(std::string s) {
    std::string out;
    for (char c : s)
        if (std::isalnum(static_cast<unsigned char>(c)))
            out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}
int ResolveEntryPoint(const std::string& target) {
    std::string t = Trim(target);
    try {
        std::size_t used = 0;
        int idx = std::stoi(t, &used);
        if (used == t.size() && idx >= 0 &&
            idx < static_cast<int>(RE::BGSEntryPoint::ENTRY_POINT::kTotal))
            return idx;
    } catch (...) {
    }
    std::string want = NormEntryName(t);
    if (want.rfind("mod", 0) != 0 && want.rfind("k", 0) == 0) want = want.substr(1);
    for (int i = 0; i < static_cast<int>(RE::BGSEntryPoint::ENTRY_POINT::kTotal); ++i) {
        auto* ep = RE::BGSEntryPoint::GetEntryPoint(
            static_cast<RE::BGSEntryPoint::ENTRY_POINT>(i));
        if (ep) {
            auto info = InspectEntryPointParameters(ep, i, "resolve");
            if (!info.epName.empty() && NormEntryName(info.epName) == want)
                return i;
        }
    }
    // Header enum names (kModBuyPrices) when the game name differs.
    static const char* kNames[] = {
        "CalculateWeaponDamage", "CalculateMyCriticalHitChance",
        "CalculateMyCriticalHitDamage", "CalculateMineExplodeChance",
        "AdjustLimbDamage", "AdjustBookSkillPoints", "ModRecoveredHealth",
        "GetShouldAttack", "ModBuyPrices", "AddLeveledListOnDeath",
        "GetMaxCarryWeight", "ModAddictionChance", "ModAddictionDuration",
        "ModPositiveChemDuration", "Activate", "IgnoreRunningDuringDetection",
        "IgnoreBrokenLock", "ModEnemyCriticalHitChance", "ModSneakAttackMult",
        "ModMaxPlaceableMines", "ModBowZoom", "ModRecoverArrowChance",
        "ModSkillUse", "ModTelekinesisDistance", "ModTelekinesisDamageMult",
        "ModTelekinesisDamage", "ModBashingDamage", "ModPowerAttackStamina",
        "ModPowerAttackDamage", "ModSpellMagnitude", "ModSpellDuration",
        "ModSecondaryValueWeight", "ModArmorWeight", "ModIncomingStagger",
        "ModTargetStagger", "ModAttackDamage", "ModIncomingDamage",
        "ModTargetDamageResistance", "ModSpellCost", "ModPercentBlocked",
        "ModShieldDeflectArrowChance", "ModIncomingSpellMagnitude",
        "ModIncomingSpellDuration", "ModPlayerIntimidation", "ModPlayerReputation",
        "ModFavorPoints", "ModBribeAmount", "ModDetectionLight",
        "ModDetectionMovement", "ModSoulGemRecharge", "SetSweepAttack",
        "ApplyCombatHitSpell", "ApplyBashingSpell", "ApplyReanimateSpell",
        "SetBooleanGraphVariable", "ModSpellCastingSoundEvent",
        "ModPickpocketChance", "ModDetectionSneakSkill", "ModFallingDamage",
        "ModLockpickSweetSpot", "ModSellPrices", "CanPickpocketEquippedItem",
        "ModLockpickLevelAllowed", "SetLockpickStartingArc", "SetProgressionPicking",
        "MakeLockpicksUnbreakable", "ModAlchemyEffectiveness", "ApplyWeaponSwingSpell",
        "ModCommandedActorLimit", "ApplySneakingSpell", "ModPlayerMagicSlowdown",
        "ModWardMagickaAbsorptionPct", "ModInitialIngredientEffectsLearned",
        "PurifyAlchemyIngredients", "FilterActivation", "CanDualCastSpell",
        "ModTemperingHealth", "ModEnchantmentPower", "ModSoulPctCapturedToWeapon",
        "ModSoulGemEnchanting", "ModNumberAppliedEnchantmentsAllowed",
        "SetActivateLabel", "ModShoutOK", "ModPoisonDoseCount",
        "ShouldApplyPlacedItem", "ModArmorRating", "ModLockpickingCrimeChance",
        "ModIngredientsHarvested", "ModSpellRangeTargetLoc", "ModPotionsCreated",
        "ModLockpickingKeyRewardChance", "AllowMountActor"};
    for (int i = 0; i < static_cast<int>(std::size(kNames)); ++i)
        if (NormEntryName(kNames[i]) == want) return i;
    return -1;
}
int EntryFunctionId(const std::string& fn) {
    if (fn == "add") return 2;       // kAddValue
    if (fn == "set") return 1;       // kSetValue
    return 3;                        // kMultiplyValue (default)
}
// Condition function name table (FUNCTION_DATA::FunctionID, k prefix
// dropped). Names are the engine's own enum names; ids are the enum
// values, so a JSON condition can use either.
const char* ConditionFunctionName(int id) {
    static const char* kNames[] = {
        "GetWantBlocking", "GetDistance", "AddItem", "SetEssential",
        "Rotate", "GetLocked", "GetPos", "SetPos",
        "GetAngle", "SetAngle", "GetStartingPos", "GetStartingAngle",
        "GetSecondsPassed", "Activate", "GetActorValue", "SetActorValue",
        "ModActorValue", "SetAtStart", "GetCurrentTime", "PlayGroup",
        "LoopGroup", "SkipAnim", "StartCombat", "StopCombat",
        "GetScale", "IsMoving", "IsTurning", "GetLineOfSight",
        "AddSpell", "RemoveSpell", "Cast", "GetButtonPressed",
        "GetInSameCell", "Enable", "Disable", "GetDisabled",
        "MenuMode", "PlaceAtMe", "PlaySound", "GetDisease",
        "FailAllObjectives", "GetClothingValue", "SameFaction", "SameRace",
        "SameSex", "GetDetected", "GetDead", "GetItemCount",
        "GetGold", "GetSleeping", "GetTalkedToPC", "Say",
        "SayTo", "GetScriptVariable", "StartQuest", "StopQuest",
        "GetQuestRunning", "SetStage", "GetStage", "GetStageDone",
        "GetFactionRankDifference", "GetAlarmed", "IsRaining", "GetAttacked",
        "GetIsCreature", "GetLockLevel", "GetShouldAttack", "GetInCell",
        "GetIsClass", "GetIsRace", "GetIsSex", "GetInFaction",
        "GetIsID", "GetFactionRank", "GetGlobalValue", "IsSnowing",
        "FastTravel", "GetRandomPercent", "RemoveMusic", "GetQuestVariable",
        "GetLevel", "IsRotating", "RemoveItem", "GetLeveledEncounterValue",
        "GetDeadCount", "AddToMap", "StartConversation", "Drop",
        "AddTopic", "ShowMessage", "SetAlert", "GetIsAlerted",
        "Look", "StopLook", "EvaluatePackage", "SendAssaultAlarm",
        "EnablePlayerControls", "DisablePlayerControls", "GetPlayerControlsDisabled", "GetHeadingAngle",
        "PickIdle", "IsWeaponMagicOut", "IsTorchOut", "IsShieldOut",
        "CreateDetectionEvent", "IsActionRef", "IsFacingUp", "GetKnockedState",
        "GetWeaponAnimType", "IsWeaponSkillType", "GetCurrentAIPackage", "IsWaiting",
        "IsIdlePlaying", "CompleteQuest", "Lock", "UnLock",
        "IsIntimidatedByPlayer", "IsPlayerInRegion", "GetActorAggroRadiusViolated", "GetCrimeKnown",
        "SetEnemy", "SetAlly", "GetCrime", "IsGreetingPlayer",
        "StartMisterSandMan", "IsGuard", "StartCannibal", "HasBeenEaten",
        "GetStaminaPercentage", "GetPCIsClass", "GetPCIsRace", "GetPCIsSex",
        "GetPCInFaction", "SameFactionAsPC", "SameRaceAsPC", "SameSexAsPC",
        "GetIsReference", "SetFactionRank", "ModFactionRank", "KillActor",
        "ResurrectActor", "IsTalking", "GetWalkSpeed", "GetCurrentAIProcedure",
        "GetTrespassWarningLevel", "IsTrespassing", "IsInMyOwnedCell", "GetWindSpeed",
        "GetCurrentWeatherPercent", "GetIsCurrentWeather", "IsContinuingPackagePCNear", "SetCrimeFaction",
        "GetIsCrimeFaction", "CanHaveFlames", "HasFlames", "AddFlames",
        "RemoveFlames", "GetOpenState", "MoveToMarker", "GetSitting",
        "GetFurnitureMarkerID", "GetIsCurrentPackage", "IsCurrentFurnitureRef", "IsCurrentFurnitureObj",
        "SetSize", "RemoveMe", "DropMe", "GetFactionReaction",
        "SetFactionReaction", "ModFactionReaction", "GetDayOfWeek", "IgnoreCrime",
        "GetTalkedToPCParam", "RemoveAllItems", "WakeUpPC", "IsPCSleeping",
        "IsPCAMurderer", "SetCombatStyle", "PlaySound3D", "SelectPlayerSpell",
        "HasSameEditorLocAsRef", "HasSameEditorLocAsRefAlias", "GetEquipped", "Wait",
        "StopWaiting", "IsSwimming", "ScriptEffectElapsedSeconds", "SetCellPublicFlag",
        "GetPCSleepHours", "SetPCSleepHours", "GetAmountSoldStolen", "ModAmountSoldStolen",
        "GetIgnoreCrime", "GetPCExpelled", "SetPCExpelled", "GetPCFactionMurder",
        "SetPCFactionMurder", "GetPCEnemyofFaction", "SetPCEnemyofFaction", "GetPCFactionAttack",
        "SetPCFactionAttack", "StartScene", "StopScene", "GetDestroyed",
        "SetDestroyed", "GetActionRef", "GetSelf", "GetContainer",
        "GetForceRun", "SetForceRun", "GetForceSneak", "SetForceSneak",
        "AdvancePCSkill", "AdvancePCLevel", "HasMagicEffect", "GetDefaultOpen",
        "SetDefaultOpen", "ShowClassMenu", "ShowRaceMenu", "GetAnimAction",
        "ShowNameMenu", "SetOpenState", "ResetReference", "IsSpellTarget",
        "GetVATSMode", "GetPersuasionNumber", "GetVampireFeed", "GetCannibal",
        "GetIsClassDefault", "GetClassDefaultMatch", "GetInCellParam", "UnusedFunction1",
        "GetCombatTarget", "GetPackageTarget", "ShowSpellMaking", "GetVatsTargetHeight",
        "SetGhost", "GetIsGhost", "EquipItem", "UnequipItem",
        "SetClass", "SetUnconscious", "GetUnconscious", "SetRestrained",
        "GetRestrained", "ForceFlee", "GetIsUsedItem", "GetIsUsedItemType",
        "IsScenePlaying", "IsInDialogueWithPlayer", "GetLocationCleared", "SetLocationCleared",
        "ForceRefIntoAlias", "EmptyRefAlias", "GetIsPlayableRace", "GetOffersServicesNow",
        "GetGameSetting", "StopCombatAlarmOnActor", "HasAssociationType", "HasFamilyRelationship",
        "SetWeather", "HasParentRelationship", "IsWarningAbout", "IsWeaponOut",
        "HasSpell", "IsTimePassing", "IsPleasant", "IsCloudy",
        "TrapUpdate", "ShowQuestObjectives", "ForceActorValue", "IncrementPCSkill",
        "DoTrap", "EnableFastTravel", "IsSmallBump", "GetParentRef",
        "PlayBink", "GetBaseActorValue", "IsOwner", "SetOwnership",
        "IsCellOwner", "SetCellOwnership", "IsHorseStolen", "SetCellFullName",
        "SetActorFullName", "IsLeftUp", "IsSneaking", "IsRunning",
        "GetFriendHit", "IsInCombat", "SetPackDuration", "PlayMagicShaderVisuals",
        "PlayMagicEffectVisuals", "StopMagicShaderVisuals", "StopMagicEffectVisuals", "ResetInterior",
        "IsAnimPlaying", "SetActorAlpha", "EnableLinkedPathPoints", "DisableLinkedPathPoints",
        "IsInInterior", "ForceWeather", "ToggleActorsAI", "IsActorsAIOff",
        "IsWaterObject", "GetPlayerAction", "IsActorUsingATorch", "SetLevel",
        "ResetFallDamageTimer", "IsXBox", "GetInWorldspace", "ModPCMiscStat",
        "GetPCMiscStat", "GetPairedAnimation", "IsActorAVictim", "GetTotalPersuasionNumber",
        "SetScale", "ModScale", "GetIdleDoneOnce", "KillAllActors",
        "GetNoRumors", "SetNoRumors", "Dispel", "GetCombatState",
        "TriggerHitShader", "GetWithinPackageLocation", "Reset3DState", "IsRidingMount",
        "DispelAllSpells", "IsFleeing", "AddAchievement", "DuplicateAllItems",
        "IsInDangerousWater", "EssentialDeathReload", "SetShowQuestItems", "DuplicateNPCStats",
        "ResetHealth", "SetIgnoreFriendlyHits", "GetIgnoreFriendlyHits", "IsPlayersLastRiddenMount",
        "SetActorRefraction", "SetItemValue", "SetRigidBodyMass", "ShowViewerStrings",
        "ReleaseWeatherOverride", "SetAllReachable", "SetAllVisible", "SetNoAvoidance",
        "SendTrespassAlarm", "SetSceneIsComplex", "Autosave", "StartMasterFileSeekData",
        "DumpMasterFileSeekData", "IsActor", "IsEssential", "PreloadMagicEffect",
        "ShowDialogSubtitles", "SetPlayerResistingArrest", "IsPlayerMovingIntoNewSpace", "GetInCurrentLoc",
        "GetInCurrentLocAlias", "GetTimeDead", "HasLinkedRef", "GetLinkedRef",
        "DamageObject", "IsChild", "GetStolenItemValueNoCrime", "GetLastPlayerAction",
        "IsPlayerActionActive", "SetTalkingActivatorActor", "IsTalkingActivatorActor", "ShowBarterMenu",
        "IsInList", "GetStolenItemValue", "AddPerk", "GetCrimeGoldViolent",
        "GetCrimeGoldNonviolent", "ShowRepairMenu", "HasShout", "AddNote",
        "RemoveNote", "GetHasNote", "AddToFaction", "RemoveFromFaction",
        "DamageActorValue", "RestoreActorValue", "TriggerHUDShudder", "GetObjectiveFailed",
        "SetObjectiveFailed", "SetGlobalTimeMultiplier", "GetHitLocation", "IsPC1stPerson",
        "PurgeCellBuffers", "PushActorAway", "SetActorsAI", "ClearOwnership",
        "GetCauseofDeath", "IsLimbGone", "IsWeaponInList", "PlayIdle",
        "ApplyImageSpaceModifier", "RemoveImageSpaceModifier", "IsBribedbyPlayer", "GetRelationshipRank",
        "SetRelationshipRank", "SetCellImageSpace", "ShowChargenMenu", "GetVATSValue",
        "IsKiller", "IsKillerObject", "GetFactionCombatReaction", "UseWeapon",
        "EvaluateSpellConditions", "ToggleMotionBlur", "Exists", "GetGroupMemberCount",
        "GetGroupTargetCount", "SetObjectiveCompleted", "SetObjectiveDisplayed", "GetObjectiveCompleted",
        "GetObjectiveDisplayed", "SetImageSpace", "PipboyRadio", "RemovePerk",
        "DisableAllActors", "GetIsFormType", "GetIsVoiceType", "GetPlantedExplosive",
        "CompleteAllObjectives", "IsScenePackageRunning", "GetHealthPercentage", "SetAudioMultithreading",
        "GetIsObjectType", "ShowChargenMenuParams", "GetDialogueEmotion", "GetDialogueEmotionValue",
        "ExitGame", "GetIsCreatureType", "PlayerCreatePotion", "PlayerEnchantObject",
        "ShowWarning", "EnterTrigger", "MarkForDelete", "SetPlayerAIDriven",
        "GetInCurrentLocFormList", "GetInZone", "GetVelocity", "GetGraphVariableFloat",
        "HasPerk", "GetFactionRelation", "IsLastIdlePlayed", "SetNPCRadio",
        "SetPlayerTeammate", "GetPlayerTeammate", "GetPlayerTeammateCount", "OpenActorContainer",
        "ClearFactionPlayerEnemyFlag", "ClearActorsFactionsPlayerEnemyFlag", "GetActorCrimePlayerEnemy", "GetCrimeGold",
        "SetCrimeGold", "ModCrimeGold", "GetPlayerGrabbedRef", "IsPlayerGrabbedRef",
        "PlaceLeveledActorAtMe", "GetKeywordItemCount", "ShowLockpickMenu", "GetBroadcastState",
        "SetBroadcastState", "StartRadioConversation", "GetDestructionStage", "ClearDestruction",
        "CastImmediateOnSelf", "GetIsAlignment", "ResetQuest", "SetQuestDelay",
        "IsProtected", "GetThreatRatio", "MatchFaceGeometry", "GetIsUsedItemEquipType",
        "GetPlayerName", "FireWeapon", "PayCrimeGold", "UnusedFunction2",
        "MatchRace", "SetPCYoung", "SexChange", "IsCarryable",
        "GetConcussed", "SetZoneRespawns", "SetVATSTarget", "GetMapMarkerVisible",
        "ResetInventory", "PlayerKnows", "GetPermanentActorValue", "GetKillingBlowLimb",
        "GoToJail", "CanPayCrimeGold", "ServeTime", "GetDaysInJail",
        "EPAlchemyGetMakingPoison", "EPAlchemyEffectHasKeyword", "ShowAllMapMarkers", "GetAllowWorldInteractions",
        "ResetAI", "SetRumble", "SetNoActivationSound", "ClearNoActivationSound",
        "GetLastHitCritical", "AddMusic", "UnusedFunction3", "UnusedFunction4",
        "SetPCToddler", "IsCombatTarget", "TriggerScreenBlood", "GetVATSRightAreaFree",
        "GetVATSLeftAreaFree", "GetVATSBackAreaFree", "GetVATSFrontAreaFree", "GetIsLockBroken",
        "IsPS3", "IsWin32", "GetVATSRightTargetVisible", "GetVATSLeftTargetVisible",
        "GetVATSBackTargetVisible", "GetVATSFrontTargetVisible", "AttachAshPile", "SetCriticalStage",
        "IsInCriticalStage", "RemoveFromAllFactions", "GetXPForNextLevel", "ShowLockpickMenuDebug",
        "ForceSave", "GetInfamy", "GetInfamyViolent", "GetInfamyNonViolent",
        "UnusedFunction5", "Sin", "Cos", "Tan",
        "Sqrt", "Log", "Abs", "GetQuestCompleted",
        "UnusedFunction6", "PipBoyRadioOff", "AutoDisplayObjectives", "IsGoreDisabled",
        "FadeSFX", "SetMinimalUse", "IsSceneActionComplete", "ShowQuestStages",
        "GetSpellUsageNum", "ForceRadioStationUpdate", "GetActorsInHigh", "HasLoaded3D",
        "DisableAllMines", "SetLastExtDoorActivated", "KillQuestUpdates", "IsImageSpaceActive",
        "HasKeyword", "HasRefType", "LocationHasKeyword", "LocationHasRefType",
        "CreateEvent", "GetIsEditorLocation", "GetIsAliasRef", "GetIsEditorLocAlias",
        "IsSprinting", "IsBlocking", "HasEquippedSpell", "GetCurrentCastingType",
        "GetCurrentDeliveryType", "EquipSpell", "GetAttackState", "GetAliasedRef",
        "GetEventData", "IsCloserToAThanB", "EquipShout", "GetEquippedShout",
        "IsBleedingOut", "UnlockWord", "TeachWord", "AddToContainer",
        "GetRelativeAngle", "SendAnimEvent", "Shout", "AddShout",
        "RemoveShout", "GetMovementDirection", "IsInScene", "GetRefTypeDeadCount",
        "GetRefTypeAliveCount", "ApplyHavokImpulse", "GetIsFlying", "IsCurrentSpell",
        "SpellHasKeyword", "GetEquippedItemType", "GetLocationAliasCleared", "SetLocationAliasCleared",
        "GetLocAliasRefTypeDeadCount", "GetLocAliasRefTypeAliveCount", "IsWardState", "IsInSameCurrentLocAsRef",
        "IsInSameCurrentLocAsRefAlias", "LocAliasIsLocation", "GetKeywordDataForLocation", "SetKeywordDataForLocation",
        "GetKeywordDataForAlias", "SetKeywordDataForAlias", "LocAliasHasKeyword", "IsNullPackageData",
        "GetNumericPackageData", "IsFurnitureAnimType", "IsFurnitureEntryType", "GetHighestRelationshipRank",
        "GetLowestRelationshipRank", "HasAssociationTypeAny", "HasFamilyRelationshipAny", "GetPathingTargetOffset",
        "GetPathingTargetAngleOffset", "GetPathingTargetSpeed", "GetPathingTargetSpeedAngle", "GetMovementSpeed",
        "GetInContainer", "IsLocationLoaded", "IsLocAliasLoaded", "IsDualCasting",
        "DualCast", "GetVMQuestVariable", "GetVMScriptVariable", "IsEnteringInteractionQuick",
        "IsCasting", "GetFlyingState", "SetFavorState", "IsInFavorState",
        "HasTwoHandedWeaponEquipped", "IsExitingInstant", "IsInFriendStateWithPlayer", "GetWithinDistance",
        "GetActorValuePercent", "IsUnique", "GetLastBumpDirection", "CameraShake",
        "IsInFurnitureState", "GetIsInjured", "GetIsCrashLandRequest", "GetIsHastyLandRequest",
        "UpdateQuestInstanceGlobal", "SetAllowFlying", "IsLinkedTo", "GetKeywordDataForCurrentLocation",
        "GetInSharedCrimeFaction", "GetBribeAmount", "GetBribeSuccess", "GetIntimidateSuccess",
        "GetArrestedState", "GetArrestingActor", "ClearArrestState", "EPTemperingItemIsEnchanted",
        "EPTemperingItemHasKeyword", "GetReceivedGiftValue", "GetGiftGivenValue", "ForceLocIntoAlias",
        "GetReplacedItemType", "SetHorseActor", "PlayReferenceEffect", "StopReferenceEffect",
        "PlayShaderParticleGeometry", "StopShaderParticleGeometry", "ApplyImageSpaceModifierCrossFade", "RemoveImageSpaceModifierCrossFade",
        "IsAttacking", "IsPowerAttacking", "IsLastHostileActor", "GetGraphVariableInt",
        "GetCurrentShoutVariation", "PlayImpactEffect", "ShouldAttackKill", "SendStealAlarm",
        "GetActivationHeight", "EPModSkillUsage_IsAdvanceSkill", "WornHasKeyword", "GetPathingCurrentSpeed",
        "GetPathingCurrentSpeedAngle", "KnockAreaEffect", "InterruptCast", "AddFormToFormList",
        "RevertFormList", "AddFormToLeveledList", "RevertLeveledList", "EPModSkillUsage_AdvanceObjectHasKeyword",
        "EPModSkillUsage_IsAdvanceAction", "EPMagic_SpellHasKeyword", "GetNoBleedoutRecovery", "SetNoBleedoutRecovery",
        "EPMagic_SpellHasSkill", "IsAttackType", "IsAllowedToFly", "HasMagicEffectKeyword",
        "IsCommandedActor", "IsStaggered", "IsRecoiling", "IsExitingInteractionQuick",
        "IsPathing", "GetShouldHelp", "HasBoundWeaponEquipped", "GetCombatTargetHasKeyword",
        "UpdateLevel", "GetCombatGroupMemberCount", "IsIgnoringCombat", "GetLightLevel",
        "SavePCFace", "SpellHasCastingPerk", "IsBeingRidden", "IsUndead",
        "GetRealHoursPassed", "UnequipAll", "IsUnlockedDoor", "IsHostileToActor",
        "GetTargetHeight", "IsPoison", "WornApparelHasKeywordCount", "GetItemHealthPercent",
        "EffectWasDualCast", "GetKnockStateEnum", "DoesNotExist", "UnequipItemSlot",
        "MountActor", "DismountActor", "IsOnFlyingMount", "CanFlyHere",
        "IsFlyingMountPatrolQueued", "IsFlyingMountFastTravelling", "IsOverEncumbered", "GetActorWarmth",
    };
    if (id < 0 || id >= static_cast<int>(std::size(kNames))) return "?";
    return kNames[id];
}
int ResolveConditionFunction(const std::string& name) {
    std::string t = Trim(name);
    try {
        std::size_t used = 0;
        int idx = std::stoi(t, &used);
        if (used == t.size() && idx >= 0 &&
            idx < static_cast<int>(RE::FUNCTION_DATA::FunctionID::kTotal))
            return idx;
    } catch (...) {
    }
    std::string want = NormEntryName(t);
    if (want.rfind("k", 0) == 0 && want.size() > 1) {
        // Accept the header spelling (kHasKeyword) too, but only when the
        // stripped form actually matches, so names starting with K
        // (KnockAreaEffect) still resolve unstripped below.
        std::string stripped = want.substr(1);
        for (int i = 0; i < static_cast<int>(RE::FUNCTION_DATA::FunctionID::kTotal); ++i)
            if (NormEntryName(ConditionFunctionName(i)) == stripped) return i;
    }
    for (int i = 0; i < static_cast<int>(RE::FUNCTION_DATA::FunctionID::kTotal); ++i)
        if (NormEntryName(ConditionFunctionName(i)) == want) return i;
    return -1;
}
// Resolve one condition parameter to the void* the engine stores:
// a form pointer for EditorIDs, the integer itself for actor values /
// ints (the DPF condition writer proved both shapes in game).
bool ResolveConditionParam(const std::string& param, const std::string& paramType,
                           void*& out, std::string& desc, std::string& error) {
    out = nullptr;
    desc = "-";
    if (param.empty()) return true;
    auto asForm = [&]() -> bool {
        auto* form = RE::TESForm::LookupByEditorID(param);
        if (!form) return false;
        out = form;
        desc = std::format("form:{}", param);
        return true;
    };
    auto asActorValue = [&]() -> bool {
        std::int32_t av = DerivedSourceAV(param);
        if (av < 0) return false;
        out = reinterpret_cast<void*>(static_cast<std::uintptr_t>(av));
        desc = std::format("actorValue:{}({})", param, av);
        return true;
    };
    auto asInt = [&]() -> bool {
        try {
            std::size_t used = 0;
            long long v = std::stoll(param, &used);
            if (used != param.size()) return false;
            out = reinterpret_cast<void*>(static_cast<std::uintptr_t>(v));
            desc = std::format("int:{}", v);
            return true;
        } catch (...) {
            return false;
        }
    };
    bool ok = false;
    if (paramType == "form") ok = asForm();
    else if (paramType == "actorValue") ok = asActorValue();
    else if (paramType == "int") ok = asInt();
    else ok = asForm() || asActorValue() || asInt();
    if (!ok)
        error = std::format("condition param '{}' ({}) not resolved in the load order",
                            param, paramType);
    return ok;
}
int ConditionOpCode(const std::string& op) {
    if (op == "!=") return 1;
    if (op == ">") return 2;
    if (op == ">=") return 3;
    if (op == "<") return 4;
    if (op == "<=") return 5;
    return 0;  // ==
}
std::string EffectPerkSignature(const Attribute::Effect& e) {
    std::string sig = std::format("{}|{}", e.target, e.entryFunction);
    for (auto& c : e.conditions)
        sig += std::format("|{}:{}:{}:{}:{}:{}:{}:{:.4f}", c.tab, c.function, c.param,
                           c.param2, c.paramType, c.orFlag, c.op, c.value);
    return sig;
}
// Hidden perk carrying one entry-point entry. Preferred shape: clone a
// real donor entry (same entry point + function + OneValue) with its
// conditions cleared. No donor in the load order: synthesize the entry
// from the enum + function + conditions (raw game-heap allocation with
// the real vtables, the technique the DPF entry writer proved), so an
// entry point nobody else uses still works. Declarative conditions[]
// are then built on the parameter tabs; any unresolved piece fails the
// whole effect with a logged error, never an unfiltered apply.
bool EnsureEntryPointPerk(const Attribute& a, const Attribute::Effect& e,
                          EffectState& st, std::string& error) {
    std::string signature = EffectPerkSignature(e);
    if (st.perk && st.perkData && st.perkSignature == signature) return true;
    int epIdx = ResolveEntryPoint(e.target);
    if (epIdx < 0) {
        error = std::format("entry point '{}' not discovered", e.target);
        return false;
    }
    auto* epInfo = RE::BGSEntryPoint::GetEntryPoint(
        static_cast<RE::BGSEntryPoint::ENTRY_POINT>(epIdx));
    // Never trust epInfo->parameters raw (CTD 19 Dec: a parameter name
    // pointer of 1). Structural failure = tab count unknown = effect
    // error, never a guessed tab count or an unfiltered apply. A merely
    // illegible tab label is logged inside and does not block the effect.
    auto epParams = InspectEntryPointParameters(epInfo, epIdx, "ensure");
    if (!epParams.structuralOk) {
        error = std::format("entry point {} '{}' parameters unusable: {}",
                            epIdx, epParams.epName, epParams.problem);
        Log(std::format("[DAF Writer] WARNING: effect {}/{} not applied: {}",
                        a.id, e.id, error),
            true);
        return false;
    }
    int tabCount = static_cast<int>(epParams.count);
    // Validate every condition before touching the player: tab range
    // against the discovered parameters, function and params resolved.
    struct Built { const Attribute::Effect::Condition* c; int fn; void* p1; void* p2; std::string desc; };
    std::vector<Built> built;
    for (auto& c : e.conditions) {
        if (c.tab >= tabCount) {
            std::string tabs;
            for (std::uint32_t i = 0; i < epParams.count; ++i)
                tabs += std::format(" {}:{}", i,
                                    epParams.names[i].empty()
                                        ? "?"
                                        : epParams.names[i]);
            error = std::format("condition tab {} out of range for entry point {} "
                                "({} tabs:{})", c.tab, e.target, tabCount, tabs);
            return false;
        }
        int fn = ResolveConditionFunction(c.function);
        if (fn < 0) {
            error = std::format("condition function '{}' unknown", c.function);
            return false;
        }
        void* p1 = nullptr;
        void* p2 = nullptr;
        std::string d1, d2;
        if (!ResolveConditionParam(c.param, c.paramType, p1, d1, error)) return false;
        if (!c.param2.empty() &&
            !ResolveConditionParam(c.param2, c.paramType, p2, d2, error))
            return false;
        built.push_back({&c, fn, p1, p2,
                         std::format("tab{} {}({}){}{:.3f}{}", c.tab,
                                     ConditionFunctionName(fn), d1, c.op, c.value,
                                     c.orFlag ? " OR" : "")});
    }
    int fnId = EntryFunctionId(e.entryFunction);
    RE::BGSEntryPointPerkEntry* donor = nullptr;
    std::string donorPerk;
    if (auto* handler = RE::TESDataHandler::GetSingleton()) {
        for (auto* perk : handler->GetFormArray<RE::BGSPerk>()) {
            if (!perk || donor) continue;
            for (auto* entry : perk->perkEntries) {
                if (!entry || entry->GetType() != RE::PERK_ENTRY_TYPE::kEntryPoint)
                    continue;
                auto* ep = static_cast<RE::BGSEntryPointPerkEntry*>(entry);
                if (static_cast<int>(ep->entryData.entryPoint.get()) != epIdx) continue;
                if (static_cast<int>(ep->entryData.function.get()) != fnId) continue;
                if (!ep->functionData ||
                    ep->functionData->GetType() !=
                        RE::BGSEntryPointFunctionData::ENTRY_POINT_FUNCTION_DATA::kOneValue)
                    continue;
                donor = ep;
                donorPerk = perk->GetFormEditorID() ? perk->GetFormEditorID() : "?";
                break;
            }
        }
    }
    auto* factory = RE::IFormFactory::GetFormFactoryByType(RE::FormType::Perk);
    auto* form = factory ? factory->Create() : nullptr;
    auto* perk = form ? form->As<RE::BGSPerk>() : nullptr;
    if (!perk) {
        error = "perk factory failed";
        return false;
    }
    perk->InitializeData();
    perk->data.trait = false;
    perk->data.level = 0;
    perk->data.numRanks = 1;
    perk->data.playable = false;
    perk->data.hidden = true;
    perk->SetFullName(std::format("DAF Effect {}/{}", a.id, e.id).c_str());
    auto* entry = static_cast<RE::BGSEntryPointPerkEntry*>(
        RE::malloc(sizeof(RE::BGSEntryPointPerkEntry)));
    auto* data = static_cast<RE::BGSEntryPointFunctionDataOneValue*>(
        RE::malloc(sizeof(RE::BGSEntryPointFunctionDataOneValue)));
    if (!entry || !data) {
        error = "allocation failed for perk entry";
        return false;
    }
    bool synthesized = donor == nullptr;
    if (donor) {
        std::memcpy(entry, donor, sizeof(RE::BGSEntryPointPerkEntry));
        std::memcpy(data, donor->functionData,
                    sizeof(RE::BGSEntryPointFunctionDataOneValue));
    } else {
        std::memset(entry, 0, sizeof(RE::BGSEntryPointPerkEntry));
        std::memset(data, 0, sizeof(RE::BGSEntryPointFunctionDataOneValue));
        *reinterpret_cast<std::uintptr_t*>(entry) =
            RE::VTABLE_BGSEntryPointPerkEntry[0].address();
        *reinterpret_cast<std::uintptr_t*>(data) =
            RE::VTABLE_BGSEntryPointFunctionDataOneValue[0].address();
        entry->header.rank = 0;
        entry->header.priority = 0;
        entry->entryData.entryPoint =
            static_cast<RE::BGSEntryPointPerkEntry::EntryPoint>(epIdx);
        entry->entryData.function =
            static_cast<RE::BGSEntryPointPerkEntry::Function>(fnId);
        entry->entryData.numArgs = static_cast<std::uint8_t>(tabCount);
    }
    entry->functionData = data;
    entry->entryData.numArgs = static_cast<std::uint8_t>(tabCount);
    // SimpleArray is a single pointer (size lives in the allocation
    // head); start empty, then grow from zero to the tab count, which
    // the DPF condition writer proved safe (resizing a non-empty
    // SimpleArray<TESCondition> destroys the chains, never done here).
    // ALWAYS size it to the tab count, even with no declarative
    // conditions: real donor entries carry one (possibly empty)
    // TESCondition chain per parameter tab, and the engine indexes
    // conditions[tab] when evaluating the entry point. An empty array
    // here CTD'd on coc Riverwood 19 Dec 2026 (NPC detection evaluating
    // ModDetectionLight/Movement with no conditions: null TESCondition
    // deref in condition evaluation via Lexicon's hook).
    std::memset(&entry->conditions, 0, sizeof(entry->conditions));
    entry->conditions.resize(static_cast<std::size_t>(tabCount));
    for (int tab = 0; tab < tabCount; ++tab)
        entry->conditions[static_cast<std::size_t>(tab)].head = nullptr;
    {
        for (auto& b : built) {
            auto* item = new RE::TESConditionItem();  // game heap
            item->data.functionData.function =
                static_cast<RE::FUNCTION_DATA::FunctionID>(b.fn);
            item->data.functionData.params[0] = b.p1;
            item->data.functionData.params[1] = b.p2;
            item->data.comparisonValue.f = static_cast<float>(b.c->value);
            item->data.flags.isOR = b.c->orFlag;
            item->data.flags.opCode =
                static_cast<RE::CONDITION_ITEM_DATA::OpCode>(
                    ConditionOpCode(b.c->op));
            item->data.object = RE::CONDITIONITEMOBJECT::kSelf;
            item->next = nullptr;
            auto& chain = entry->conditions[static_cast<std::size_t>(b.c->tab)];
            if (!chain.head) {
                chain.head = item;
            } else {
                auto* tail = chain.head;
                while (tail->next) tail = tail->next;
                tail->next = item;
            }
        }
    }
    entry->perk = perk;
    entry->header.rank = 0;
    perk->perkEntries.push_back(entry);
    // Config changed under a live perk: take the old one off the player
    // (kept allocated for the session, like every hidden perk here) and
    // swap in the rebuilt one; the caller re-adds it.
    if (st.perk && st.perkAdded) {
        if (auto* player = RE::PlayerCharacter::GetSingleton())
            player->RemovePerk(st.perk);
        st.perkAdded = false;
        Log(std::format("[DAF Writer] effect {}/{} entry-point perk rebuilt "
                        "(target/function/conditions changed)", a.id, e.id), true);
    }
    st.perk = perk;
    st.perkData = data;
    st.perkSignature = signature;
    std::string condDesc;
    for (auto& b : built) condDesc += " [" + b.desc + "]";
    Log(std::format("[DAF Writer] effect {}/{} entry-point perk created ep={} fn={} "
                    "{} donorValue={:.4f} tabs={} condTabs={} numArgs={} conditions:{}",
                    a.id, e.id, epIdx, e.entryFunction,
                    synthesized ? "synthesized (no donor in load order)"
                                : std::format("donorPerk={}", donorPerk),
                    data->data, tabCount, entry->conditions.size(),
                    static_cast<int>(entry->entryData.numArgs),
                    condDesc.empty() ? " none" : condDesc),
        true);
    return true;
}
void EffectLogOnce(EffectState& st, const std::string& key, const std::string& msg) {
    if (st.lastLogKey == key) return;
    st.lastLogKey = key;
    Log(msg, true);
}
// Remove whatever this effect applied (delta and/or perk). Ledger entry
// is erased after the subtraction, so removal is exact.
void RemoveEffectApplied(const std::string& key, EffectState& st,
                         RE::ActorValueOwner* owner, const char* why) {
    auto led = g_effectLedger.find(key);
    double applied = led != g_effectLedger.end() ? led->second.contribution
                                                 : st.appliedDelta;
    std::int32_t av = led != g_effectLedger.end() ? led->second.av : st.appliedAV;
    if (owner && av >= 0 && std::fabs(applied) > 0.0001) {
        owner->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kPermanent,
                             static_cast<RE::ActorValue>(av),
                             static_cast<float>(-applied));
        Log(std::format("[DAF Writer] effect {} avDelta {:+.2f} removed from av={} ({})",
                        key, applied, av, why),
            true);
    }
    g_effectLedger.erase(key);
    st.appliedDelta = 0.0;
    st.appliedAV = -1;
    // globalDelta: subtract the exact ledger contribution from the
    // global it was applied to. An unresolved global keeps its ledger
    // entry (denounced) so the subtraction is never silently lost.
    if (auto git = g_globalLedger.find(key); git != g_globalLedger.end()) {
        auto* g = RE::TESForm::LookupByEditorID<RE::TESGlobal>(git->second.editorID);
        if (g) {
            if (std::fabs(git->second.contribution) > 0.0001f)
                g->value -= git->second.contribution;
            Log(std::format("[DAF Writer] effect {} globalDelta {:+.3f} removed "
                            "from global {} (now {:.3f}, {})",
                            key, git->second.contribution, git->second.editorID,
                            g->value, why), true);
            g_globalLedger.erase(git);
        } else {
            Log(std::format("[DAF Writer] WARNING: effect {} globalDelta ledger "
                            "kept, global '{}' unresolved at removal ({})",
                            key, git->second.editorID, why), true);
        }
    }
    if (st.perk && st.perkAdded) {
        if (auto* player = RE::PlayerCharacter::GetSingleton())
            player->RemovePerk(st.perk);
        st.perkAdded = false;
        Log(std::format("[DAF Writer] effect {} entry-point perk removed ({})", key, why),
            true);
    }
    // Shout consumer release: hand the vanilla cooldown back. A blocked
    // pin is ours, so it clears; a charged shout restores whatever
    // vanilla recovery was still owed, so deactivating never stacks a
    // free shout on top of the pool-paid one.
    if (st.shoutInit) {
        if (auto* player = RE::PlayerCharacter::GetSingleton()) {
            if (auto* high = player->GetHighProcess()) {
                double remaining = st.shoutRecovery > 0.0
                                       ? st.shoutRecovery -
                                             (EffectNowSeconds() - st.shoutLastAt)
                                       : 0.0;
                if (remaining > 0.05) {
                    if (high->voiceRecoveryTime < remaining)
                        high->voiceRecoveryTime =
                            static_cast<float>(remaining);
                    Log(std::format("[DAF Writer] effect {} shout consumer "
                                    "released ({}): vanilla "
                                    "voiceRecoveryTime restored to {:.2f}s",
                                    key, why, high->voiceRecoveryTime),
                        true);
                } else if (st.shoutPinOurs) {
                    high->voiceRecoveryTime = 0.0f;
                    Log(std::format("[DAF Writer] effect {} shout consumer "
                                    "released ({}): blocked pin cleared",
                                    key, why),
                        true);
                }
            }
        }
        st.shoutInit = false;
        st.shoutBlocked = false;
        st.shoutTimerOurs = false;
        st.shoutPinOurs = false;
        g_shoutMeterSuppressed.store(false);
        if (g_shoutGate.effect == key) g_shoutGate = ShoutGateInfo{};
    }
    // Gate pin release: hand the consumer value back.
    if (st.gateClosed && owner && st.consumerAV >= 0) {
        auto v = static_cast<RE::ActorValue>(st.consumerAV);
        float cur = owner->GetActorValue(v);
        if (st.gateSaved > cur) owner->RestoreActorValue(v, st.gateSaved - cur);
        st.gateClosed = false;
    }
    st.syncInit = false;
}
bool EffectCompute(const Attribute& a, const Attribute::Effect& e,
                   RE::ActorValueOwner* owner, EffectState& st, double& out,
                   std::string& error) {
    std::int32_t srcAV = EffectResolveAV(a, e.source);
    st.sourceAV = srcAV;
    double aVal = 0.0;
    if (!EffectReadAV(owner, srcAV, e.read, aVal)) {
        error = std::format("source '{}' unresolved (av={})",
                            e.source.empty() ? a.id : e.source, srcAV);
        return false;
    }
    st.sourceValue = aVal;
    st.hasSourceValue = true;
    DerivedExpr::Vars vars;
    vars["a"] = aVal;
    double cur = 0, perm = 0, pct = 0;
    EffectReadAV(owner, srcAV, "current", cur);
    EffectReadAV(owner, srcAV, "permanent", perm);
    EffectReadAV(owner, srcAV, "percent", pct);
    vars["cur"] = cur;
    vars["perm"] = perm;
    vars["maxv"] = perm;
    vars["pct"] = pct;
    {
        const Attribute* srcAttr = FindAttrByIdOrAvg(e.source.empty() ? a.id : e.source);
        AddNamespaceVars(vars, owner, srcAttr ? *srcAttr : a, srcAV);
        vars["a"] = aVal;  // the read stays the primary variable
    }
    for (auto& ds : e.sources) {
        std::int32_t av = EffectResolveAV(a, ds.source);
        double v = 0.0;
        if (!EffectReadAV(owner, av, ds.read, v)) {
            error = std::format("source '{}' for variable '{}' unresolved", ds.source,
                                ds.var);
            return false;
        }
        vars[ds.var] = v;
    }
    std::string formula = e.formula.empty() ? "a" : e.formula;
    if (!DerivedExpr::Eval(formula, vars, out, error)) return false;
    if (e.roundMode == "floor") out = std::floor(out);
    else if (e.roundMode == "ceil") out = std::ceil(out);
    else if (e.roundMode == "round") out = std::round(out);
    st.computed = out;
    st.hasComputed = true;
    return true;
}
// Apply a computed value as avDelta or entry-point value, reconciled.
void ApplyEffectValue(const Attribute& a, const Attribute::Effect& e,
                      RE::ActorValueOwner* owner, EffectState& st, double value,
                      bool active) {
    std::string key = EffectKey(a, e);
    if (e.targetType == "entryPoint") {
        std::string error;
        if (!active) {
            RemoveEffectApplied(key, st, owner, "threshold inactive");
            st.status = "inactive";
            return;
        }
        if (!EnsureEntryPointPerk(a, e, st, error)) {
            // Never leave a previous (possibly unfiltered) perk applied
            // when the current config cannot be built as declared.
            RemoveEffectApplied(key, st, owner, "entry-point build error");
            st.status = "error";
            st.error = error;
            EffectLogOnce(st, "ep:" + error,
                          std::format("[DAF Writer] WARNING: effect {} {}", key, error));
            return;
        }
        st.perkData->data = static_cast<float>(value);
        if (!st.perkAdded) {
            if (auto* player = RE::PlayerCharacter::GetSingleton()) {
                player->AddPerk(st.perk);
                st.perkAdded = true;
            }
        }
        st.status = "applied";
        st.error.clear();
        EffectLogOnce(st, std::format("epval:{:.4f}", value),
                      std::format("[DAF Writer] effect {} entryPoint {} {}={:.4f} "
                                  "(source {}={:.2f})",
                                  key, e.target, e.entryFunction, value,
                                  e.source.empty() ? a.id : e.source, st.sourceValue));
        return;
    }
    if (e.targetType == "globalDelta") {
        // Delta on a TESGlobal by EditorID (e.g. a persuasion difficulty
        // global with no entry point), ledger-reconciled like avDelta:
        // value moves by desired-applied only, target changes subtract
        // from the old global first, removal is exact.
        auto* g = RE::TESForm::LookupByEditorID<RE::TESGlobal>(e.target);
        if (!g) {
            RemoveEffectApplied(key, st, owner, "global unresolved");
            st.status = "error";
            st.error = std::format("global '{}' not discovered in the load order",
                                   e.target);
            EffectLogOnce(st, "glob:" + st.error,
                          std::format("[DAF Writer] WARNING: effect {} {}", key,
                                      st.error));
            return;
        }
        double desired = active ? value : 0.0;
        auto led = g_globalLedger.find(key);
        double applied = led != g_globalLedger.end() ? led->second.contribution : 0.0;
        std::string appliedID = led != g_globalLedger.end() ? led->second.editorID
                                                            : e.target;
        if (appliedID != e.target && std::fabs(applied) > 0.0001) {
            auto* old = RE::TESForm::LookupByEditorID<RE::TESGlobal>(appliedID);
            if (!old) {
                st.status = "error";
                st.error = std::format("previous global '{}' unresolved, "
                                       "delta not moved", appliedID);
                EffectLogOnce(st, "globmove:" + appliedID,
                              std::format("[DAF Writer] WARNING: effect {} {}",
                                          key, st.error));
                return;
            }
            old->value -= static_cast<float>(applied);
            Log(std::format("[DAF Writer] effect {} globalDelta target moved "
                            "{} -> {}, old delta {:+.3f} subtracted (now {:.3f})",
                            key, appliedID, e.target, applied, old->value), true);
            applied = 0.0;
        }
        double diff = desired - applied;
        if (std::fabs(diff) > 0.0001) {
            g->value += static_cast<float>(diff);
            Log(std::format("[DAF Writer] effect {} globalDelta target={} "
                            "{:+.3f} -> {:+.3f} (global now {:.3f}{}, source "
                            "{} {}={:.2f} formula='{}')",
                            key, e.target, applied, desired, g->value,
                            (g->formFlags & static_cast<std::uint32_t>(
                                 RE::TESGlobal::RecordFlags::kConstant))
                                ? ", constant global"
                                : "",
                            e.source.empty() ? a.id : e.source, e.read,
                            st.sourceValue, e.formula.empty() ? "a" : e.formula),
                true);
        }
        if (std::fabs(desired) > 0.0001)
            g_globalLedger[key] = {static_cast<float>(desired), e.target};
        else
            g_globalLedger.erase(key);
        st.appliedDelta = desired;
        st.status = active ? "applied" : "inactive";
        st.error.clear();
        return;
    }
    std::int32_t targetAV = EffectResolveAV(a, e.target);
    if (targetAV < 0) {
        st.status = "error";
        st.error = std::format("target '{}' unresolved", e.target);
        EffectLogOnce(st, "tgt:" + st.error,
                      std::format("[DAF Writer] WARNING: effect {} {}", key, st.error));
        return;
    }
    if (targetAV == st.sourceAV && e.read == "permanent") {
        st.status = "error";
        st.error = "target is the permanent source itself (feedback loop)";
        EffectLogOnce(st, "loop",
                      std::format("[DAF Writer] WARNING: effect {} {}", key, st.error));
        return;
    }
    double desired = active ? value : 0.0;
    auto led = g_effectLedger.find(key);
    double applied = led != g_effectLedger.end() ? led->second.contribution : 0.0;
    std::int32_t appliedAV = led != g_effectLedger.end() ? led->second.av : targetAV;
    if (appliedAV != targetAV && std::fabs(applied) > 0.0001) {
        // Target changed in config: subtract from the old AV first.
        owner->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kPermanent,
                             static_cast<RE::ActorValue>(appliedAV),
                             static_cast<float>(-applied));
        Log(std::format("[DAF Writer] effect {} target moved av={} -> av={}, "
                        "old delta {:+.2f} subtracted",
                        key, appliedAV, targetAV, applied),
            true);
        applied = 0.0;
    }
    double diff = desired - applied;
    if (std::fabs(diff) > 0.0001) {
        owner->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kPermanent,
                             static_cast<RE::ActorValue>(targetAV),
                             static_cast<float>(diff));
        Log(std::format("[DAF Writer] effect {} avDelta target={} av={} {:+.2f} -> "
                        "{:+.2f} (source {} {}={:.2f} formula='{}')",
                        key, e.target, targetAV, applied, desired,
                        e.source.empty() ? a.id : e.source, e.read, st.sourceValue,
                        e.formula.empty() ? "a" : e.formula),
            true);
    }
    if (std::fabs(desired) > 0.0001)
        g_effectLedger[key] = {static_cast<float>(desired), targetAV};
    else
        g_effectLedger.erase(key);
    st.appliedDelta = desired;
    st.appliedAV = targetAV;
    st.status = active ? "applied" : "inactive";
    st.error.clear();
}
// Vanilla regen suppression for a spend consumer, ledger-reconciled.
void SuppressConsumerRegen(std::int32_t consumerAV, RE::ActorValueOwner* owner,
                           bool suppress) {
    std::int32_t regenAV = VanillaRegenAV(consumerAV);
    if (regenAV < 0 || !owner) return;
    auto v = static_cast<RE::ActorValue>(regenAV);
    auto it = g_effectRegenApplied.find(regenAV);
    if (!suppress) {
        if (it != g_effectRegenApplied.end()) {
            owner->ModBaseActorValue(v, -it->second);
            Log(std::format("[DAF Writer] effects consumer regen av={} restored "
                            "(contribution {:+.2f} subtracted)",
                            regenAV, it->second),
                true);
            g_effectRegenApplied.erase(it);
        }
        return;
    }
    float perm = owner->GetPermanentActorValue(v);
    float diff = -perm;  // drive permanent regen rate to 0
    if (std::fabs(diff) > 0.0001f) {
        owner->ModBaseActorValue(v, diff);
        g_effectRegenApplied[regenAV] =
            (it != g_effectRegenApplied.end() ? it->second : 0.0f) + diff;
        Log(std::format("[DAF Writer] effects consumer regen av={} suppressed to 0 "
                        "(was {:.2f}, ledger contribution {:+.2f})",
                        regenAV, perm, g_effectRegenApplied[regenAV]),
            true);
    } else if (it == g_effectRegenApplied.end()) {
        g_effectRegenApplied[regenAV] = 0.0f;
    }
}
void AdjustCurrent(RE::ActorValueOwner* owner, std::int32_t av, float target) {
    auto v = static_cast<RE::ActorValue>(av);
    float cur = owner->GetActorValue(v);
    float perm = owner->GetPermanentActorValue(v);
    target = std::clamp(target, 0.0f, std::max(perm, 0.0f));
    if (target > cur + 0.001f) owner->RestoreActorValue(v, target - cur);
    else if (target < cur - 0.001f) owner->DamageActorValue(v, cur - target);
}
// Shout consumer sync (consumer == "shout"). The pool is any attribute;
// nothing is preset. Cost of a word is discovered from the equipped
// TESShout variations: recoveryTime * ShoutRecoveryMult * costScale
// (costScale = source points per second of vanilla recovery, so a pool
// of 100 with scale 1 pays 15 for one word of Unrelenting Force and its
// own configured regen is the refill).
//
// The vanilla gate is HighProcessData.voiceRecoveryTime: remaining
// seconds, counted down by the game, returned verbatim by
// Actor::GetVoiceRecoveryTime and read by ShoutMeter::GetFillPct (both
// disassembled). Actor.voiceTimer is a different field; pinning or
// clearing it never blocked or freed a shout, which is why the vanilla
// top meter kept recharging and an under-funded shout still fired once
// vanilla recovery expired. So, while a shout is equipped:
//   spend + funded:  voiceRecoveryTime = 0 every tick. The next shout
//                    only waits for the pool, even inside what would
//                    have been the vanilla recovery, and the top meter
//                    reads full and fades (plus the GetFillPct hook).
//   spend/gate + under-funded: voiceRecoveryTime pinned at 1.0 s and
//                    refreshed every tick, so the cast check never sees
//                    a ready voice; a Shout press flashes the source
//                    bar via feedback.json. No shout, no vanilla
//                    cooldown started by the attempt.
// A fired shout is the game raising voiceRecoveryTime from our zero to
// the word recovery; currentShoutVariation then names the word count,
// with nearest-recovery as fallback. VoicePoints/VoiceRate are read and
// published for discovery; they are obsolete in vanilla.
void SyncShout(const Attribute& a, const Attribute::Effect& e,
               RE::ActorValueOwner* owner, EffectState& st) {
    std::string key = EffectKey(a, e);
    std::int32_t sourceAV = EffectResolveAV(a, e.source);
    st.consumerAV = kShoutConsumerAV;
    st.sourceAV = sourceAV;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || sourceAV < 0) {
        st.status = "error";
        st.error = std::format("shout consumer source '{}' av={} unresolved",
                               e.source.empty() ? a.id : e.source, sourceAV);
        EffectLogOnce(st, "shout:" + st.error,
                      std::format("[DAF Writer] WARNING: effect {} {}",
                                  key, st.error));
        return;
    }
    auto sv = static_cast<RE::ActorValue>(sourceAV);
    float sourceCur = owner->GetActorValue(sv);
    double srcRead = 0.0;
    EffectReadAV(owner, sourceAV, e.read, srcRead);
    st.sourceValue = srcRead;
    st.hasSourceValue = true;
    double scale = e.costScale > 0.0 ? e.costScale : 1.0;
    auto* high = player->GetHighProcess();
    float actorVoiceTimer = player->GetActorRuntimeData().voiceTimer;
    RE::TESShout* shout = player->GetCurrentShout();
    if (!shout) {
        auto* power = player->GetActorRuntimeData().selectedPower;
        if (power && power->GetFormType() == RE::FormType::Shout)
            shout = static_cast<RE::TESShout*>(power);
    }
    std::int32_t levelApi = player->GetCurrentShoutLevel();
    double mult = std::max(
        0.0, static_cast<double>(owner->GetActorValue(
                 RE::ActorValue::kShoutRecoveryMult)));
    st.shoutMult = mult;
    st.voicePoints = owner->GetActorValue(RE::ActorValue::kVoicePoints);
    st.voiceRate = owner->GetActorValue(RE::ActorValue::kVoiceRate);
    double recovery[3] = {0.0, 0.0, 0.0};
    double cost[3] = {0.0, 0.0, 0.0};
    bool hasVar[3] = {false, false, false};
    std::string shoutName;
    if (shout) {
        if (const char* n = shout->GetFullName()) shoutName = n;
        if (shoutName.empty() && shout->GetFormEditorID())
            shoutName = shout->GetFormEditorID();
        for (int i = 0; i < 3; ++i) {
            auto& v = shout->variations[i];
            hasVar[i] = v.word != nullptr || v.spell != nullptr ||
                        v.recoveryTime > 0.0f;
            recovery[i] = std::max(0.0, static_cast<double>(v.recoveryTime));
            cost[i] = recovery[i] * mult * scale;
        }
    }
    float remaining = high ? high->voiceRecoveryTime : 0.0f;
    float elapsed = high ? high->voiceTimeElapsed : 0.0f;
    int voiceState = high ? static_cast<int>(
                                *reinterpret_cast<const std::uint32_t*>(
                                    &high->voiceState))
                          : -1;
    int variation = high ? static_cast<int>(high->currentShoutVariation)
                         : -1;
    if (shoutName != st.shoutName) g_shoutEffectiveDirty = true;
    if (shoutName != st.shoutName && st.shoutInit)
        Log(std::format("[DAF Writer] effect {} shout equipped '{}' "
                        "levelApi={} recovery=[{:.1f},{:.1f},{:.1f}] "
                        "nextCost={:.2f} voiceRecoveryTime={:.2f} "
                        "voiceState={} variation={}",
                        key, shoutName, levelApi, recovery[0], recovery[1],
                        recovery[2], shout && hasVar[0] ? cost[0] : 0.0,
                        remaining, voiceState, variation),
            true);
    st.shoutName = shoutName;
    st.shoutNextCost = shout && hasVar[0] ? cost[0] : 0.0;
    if (!st.shoutInit) {
        st.shoutInit = true;
        st.shoutLastRecovery = remaining;
        st.shoutLastVoiceState = voiceState;
        Log(std::format("[DAF Writer] effect {} shout consumer init kind={} "
                        "source={} av={} {:.2f} costScale={:.3f} shout='{}' "
                        "levelApi={} recovery=[{:.1f},{:.1f},{:.1f}] "
                        "mult={:.3f} nextCost={:.2f} "
                        "voiceRecoveryTime={:.2f} voiceState={} "
                        "variation={} elapsed={:.2f} actorVoiceTimer={:.2f} "
                        "voicePoints={:.1f} voiceRate={:.1f}",
                        key, e.kind, e.source.empty() ? a.id : e.source,
                        sourceAV, sourceCur, scale, shoutName, levelApi,
                        recovery[0], recovery[1], recovery[2], mult,
                        st.shoutNextCost, remaining, voiceState, variation,
                        elapsed, actorVoiceTimer, st.voicePoints,
                        st.voiceRate),
            true);
    }
    // Voice-state transitions are the cast lifecycle (request/start/
    // precast/postcast/fail). Log them while a shout is equipped: they
    // prove whether a press became a cast, independently of charging.
    if (shout && voiceState != st.shoutLastVoiceState)
        Log(std::format("[DAF Writer] effect {} voiceState {} -> {} "
                        "shout='{}' variation={} elapsed={:.2f} "
                        "voiceRecoveryTime={:.2f} source={:.2f}",
                        key, st.shoutLastVoiceState, voiceState, shoutName,
                        variation, elapsed, remaining, sourceCur),
            true);
    st.shoutLastVoiceState = voiceState;
    // A fired shout: the game raised the remaining recovery well above
    // what we last wrote (zero while funded, the 1.0 pin while blocked).
    // A rise while blocked means the pin was beaten; it is charged with
    // clamp + shortfall feedback and logged as such, never silent.
    bool fired = shout && high && remaining > 0.6f &&
                 remaining > st.shoutLastRecovery + 0.5f;
    if (!shout && high && remaining > 0.6f &&
        remaining > st.shoutLastRecovery + 0.5f)
        Log(std::format("[DAF Writer] effect {} voiceRecoveryTime jump "
                        "{:.2f} with no equipped shout seen (power or "
                        "unseen shout), not charged",
                        key, remaining),
            true);
    if (fired && e.kind == "spend") {
        int level = -1;
        if (variation >= 0 && variation < 3 && hasVar[variation])
            level = variation;
        else if (levelApi >= 0 && levelApi < 3 && hasVar[levelApi])
            level = levelApi;
        if (level < 0) {
            double best = 1e18;
            level = 0;
            for (int i = 0; i < 3; ++i) {
                if (!hasVar[i]) continue;
                double d = std::fabs(recovery[i] * mult - remaining);
                if (d < best - 0.001) {
                    best = d;
                    level = i;
                }
            }
        }
        double due = cost[level];
        float pay = static_cast<float>(
            std::min(due, static_cast<double>(std::max(sourceCur, 0.0f))));
        if (pay > 0.001f) owner->DamageActorValue(sv, pay);
        st.totalSpent += pay;
        st.shoutLevel = level;
        st.shoutRecovery = recovery[level] * mult;
        st.shoutLastAt = EffectNowSeconds();
        Log(std::format("[DAF Writer] effect {} shout fired '{}' words={} "
                        "variation={} levelApi={} voiceState={} "
                        "recovery={:.2f}s mult={:.3f} cost={:.2f} "
                        "charged={:.2f} source now {:.2f} total {:.2f} "
                        "voiceRecoveryTime {:.2f} cleared{}",
                        key, shoutName, level + 1, variation, levelApi,
                        voiceState, recovery[level], mult, due, pay,
                        owner->GetActorValue(sv), st.totalSpent, remaining,
                        st.shoutBlocked ? " (was BLOCKED: pin beaten)" : ""),
            true);
        high->voiceRecoveryTime = 0.0f;
        remaining = 0.0f;
        st.shoutPinOurs = false;
        sourceCur = owner->GetActorValue(sv);
        if (due - pay > 0.001) {
            g_shoutGate = {true, e.source.empty() ? a.id : e.source, key,
                           due, sourceCur};
            WriteShoutFeedback("shortfall");
        }
    } else if (fired && e.kind == "gate") {
        Log(std::format("[DAF Writer] effect {} shout fired '{}' under "
                        "gate, vanilla voiceRecoveryTime {:.2f} kept",
                        key, shoutName, remaining),
            true);
    }
    // Block / substitute. Only while a shout is equipped: a power in the
    // same slot keeps its vanilla timer untouched, and our pin (if any)
    // is handed back ready instead of taxing the power.
    bool blocked = false;
    if (shout && e.kind == "spend")
        blocked = hasVar[0] &&
                  static_cast<double>(sourceCur) + 0.0001 < st.shoutNextCost;
    else if (shout && e.kind == "gate")
        blocked = srcRead < e.gateMin;
    if (high && blocked) {
        if (high->voiceRecoveryTime < 1.0f)
            high->voiceRecoveryTime = 1.0f;  // pin; refreshed each tick
        st.shoutPinOurs = true;
    } else if (high && shout && e.kind == "spend") {
        if (high->voiceRecoveryTime > 0.0f && !fired)
            Log(std::format("[DAF Writer] effect {} shout vanilla "
                            "voiceRecoveryTime {:.2f} substituted by "
                            "pool (source {:.2f} nextCost {:.2f})",
                            key, high->voiceRecoveryTime, sourceCur,
                            st.shoutNextCost),
                true);
        high->voiceRecoveryTime = 0.0f;
        st.shoutPinOurs = false;
    } else if (high && st.shoutPinOurs) {
        high->voiceRecoveryTime = 0.0f;
        st.shoutPinOurs = false;
    }
    // Top vanilla meter: suppressed only while this spend consumer owns
    // the equipped shout. Gate keeps the vanilla meter (its cooldown is
    // the refill); unequipping to a power restores it.
    g_shoutMeterSuppressed.store(shout && e.kind == "spend");
    if (blocked != st.shoutBlocked) g_shoutEffectiveDirty = true;
    if (fired) g_shoutEffectiveDirty = true;
    if (blocked != st.shoutBlocked)
        Log(std::format("[DAF Writer] effect {} shout {} shout='{}' "
                        "source {:.2f} nextCost {:.2f} gateMin {:.2f} "
                        "voiceRecoveryTime {:.2f} voiceState={}",
                        key, blocked ? "BLOCKED" : "OPEN", shoutName,
                        sourceCur, st.shoutNextCost, e.gateMin,
                        high ? high->voiceRecoveryTime : 0.0f, voiceState),
            true);
    st.shoutBlocked = blocked;
    st.shoutLastRecovery = high ? high->voiceRecoveryTime : 0.0f;
    st.voiceTimer = actorVoiceTimer;
    st.voiceRecovery = st.shoutLastRecovery;
    st.voiceElapsed = elapsed;
    st.voiceState = voiceState;
    st.shoutVariation = variation;
    g_shoutGate = {blocked, e.source.empty() ? a.id : e.source, key,
                   e.kind == "gate" ? e.gateMin : st.shoutNextCost,
                   e.kind == "gate" ? srcRead
                                    : static_cast<double>(sourceCur)};
    st.status = blocked ? "active" : "applied";
    st.computed = st.shoutNextCost;
    st.hasComputed = true;
    st.error.clear();
}
// One spend/gate sync step. Called from ApplyAll and the watcher tick.
void SyncSpendGate(const Attribute& a, const Attribute::Effect& e,
                   RE::ActorValueOwner* owner, EffectState& st) {
    if (IsShoutConsumer(e.consumer)) {
        SyncShout(a, e, owner, st);
        return;
    }
    std::string key = EffectKey(a, e);
    std::int32_t consumerAV = EffectResolveAV(a, e.consumer);
    std::int32_t sourceAV = EffectResolveAV(a, e.source);
    st.consumerAV = consumerAV;
    st.sourceAV = sourceAV;
    if (consumerAV < 0 || sourceAV < 0 || consumerAV == sourceAV) {
        st.status = "error";
        st.error = std::format("consumer '{}' av={} source '{}' av={} unresolved or same",
                               e.consumer, consumerAV,
                               e.source.empty() ? a.id : e.source, sourceAV);
        EffectLogOnce(st, "sync:" + st.error,
                      std::format("[DAF Writer] WARNING: effect {} {}", key, st.error));
        return;
    }
    auto cv = static_cast<RE::ActorValue>(consumerAV);
    auto sv = static_cast<RE::ActorValue>(sourceAV);
    float consumerCur = owner->GetActorValue(cv);
    float consumerPerm = owner->GetPermanentActorValue(cv);
    float sourceCur = owner->GetActorValue(sv);
    float sourcePerm = owner->GetPermanentActorValue(sv);
    double srcRead = 0.0;
    EffectReadAV(owner, sourceAV, e.read, srcRead);
    st.sourceValue = srcRead;
    st.hasSourceValue = true;
    double scale = e.costScale > 0.0 ? e.costScale : 1.0;

    if (e.kind == "gate") {
        bool open = srcRead >= e.gateMin;
        if (!open && !st.gateClosed) {
            st.gateSaved = consumerCur;
            st.gateClosed = true;
            AdjustCurrent(owner, consumerAV, 0.0f);
            Log(std::format("[DAF Writer] effect {} gate CLOSED consumer={} av={} "
                            "pinned 0 (saved {:.2f}, source {} {}={:.2f} < min {:.2f})",
                            key, e.consumer, consumerAV, st.gateSaved,
                            e.source.empty() ? a.id : e.source, e.read, srcRead,
                            e.gateMin),
                true);
        } else if (!open && st.gateClosed) {
            if (consumerCur > 0.001f) AdjustCurrent(owner, consumerAV, 0.0f);
        } else if (open && st.gateClosed) {
            st.gateClosed = false;
            AdjustCurrent(owner, consumerAV, st.gateSaved);
            Log(std::format("[DAF Writer] effect {} gate OPEN consumer={} av={} "
                            "restored to {:.2f} (source {}={:.2f} >= min {:.2f})",
                            key, e.consumer, consumerAV, st.gateSaved,
                            e.source.empty() ? a.id : e.source, srcRead, e.gateMin),
                true);
        }
        st.status = open ? "applied" : "active";
        st.computed = open ? 1.0 : 0.0;
        st.hasComputed = true;
        st.error.clear();
        return;
    }

    // spend
    if (e.suppressRegen) SuppressConsumerRegen(consumerAV, owner, true);
    if (!st.syncInit) {
        float pin = static_cast<float>(
            std::clamp(sourceCur / scale, 0.0, static_cast<double>(consumerPerm)));
        AdjustCurrent(owner, consumerAV, pin);
        st.lastPinned = owner->GetActorValue(cv);
        st.syncInit = true;
        Log(std::format("[DAF Writer] effect {} spend sync init consumer={} av={} "
                        "pinned {:.2f}/{:.2f} source={} av={} {:.2f}/{:.2f} costScale={:.3f}",
                        key, e.consumer, consumerAV, st.lastPinned, consumerPerm,
                        e.source.empty() ? a.id : e.source, sourceAV, sourceCur,
                        sourcePerm, scale),
            true);
    } else {
        float deltaV = consumerCur - st.lastPinned;
        if (std::fabs(deltaV) > 0.001f) {
            // Negative: the game spent the consumer. Positive: refund,
            // potion, restore (vanilla regen is suppressed above).
            double charge = -static_cast<double>(deltaV) * scale;
            if (charge > 0.0) {
                float pay = static_cast<float>(std::min(charge, (double)sourceCur));
                if (pay > 0.001f) owner->DamageActorValue(sv, pay);
                st.totalSpent += pay;
                Log(std::format("[DAF Writer] effect {} spend consumer={} delta={:+.2f} "
                                "charged source {} {:.2f} (source now {:.2f}, total {:.2f})",
                                key, e.consumer, deltaV,
                                e.source.empty() ? a.id : e.source, pay,
                                owner->GetActorValue(sv), st.totalSpent),
                    true);
            } else if (charge < 0.0) {
                float room = std::max(sourcePerm - sourceCur, 0.0f);
                float credit = static_cast<float>(std::min(-charge, (double)room));
                if (credit > 0.001f) owner->RestoreActorValue(sv, credit);
                st.totalSpent = std::max(0.0, st.totalSpent - credit);
                Log(std::format("[DAF Writer] effect {} spend consumer={} delta={:+.2f} "
                                "credited source {} {:.2f} (source now {:.2f})",
                                key, e.consumer, deltaV,
                                e.source.empty() ? a.id : e.source, credit,
                                owner->GetActorValue(sv)),
                    true);
            }
            sourceCur = owner->GetActorValue(sv);
        }
        float pin = static_cast<float>(
            std::clamp(sourceCur / scale, 0.0, static_cast<double>(consumerPerm)));
        AdjustCurrent(owner, consumerAV, pin);
        st.lastPinned = owner->GetActorValue(cv);
    }
    st.status = "applied";
    st.computed = st.lastPinned;
    st.hasComputed = true;
    st.error.clear();
}
// Full effects pass: cleanup of removed/disabled/conflicting effects,
// then passive/threshold application and spend/gate sync. Idempotent;
// the watcher calls it on a tick, ApplyAll calls it after attributes.
void ApplyEffects(RE::ActorValueOwner* owner, const char* reason) {
    if (!owner) return;
    ScanConsumers();
    // Desired keys + consumer ownership (one spend/gate owner each).
    std::set<std::string> desired;
    std::map<std::int32_t, std::string> consumerOwner;
    std::set<std::string> conflictKeys;
    for (auto& a : g_attrs)
        for (auto& e : a.effects) {
            if (!e.enabled || !e.parseError.empty()) continue;
            std::string key = EffectKey(a, e);
            desired.insert(key);
            if (e.kind == "spend" || e.kind == "gate") {
                std::int32_t cav = IsShoutConsumer(e.consumer)
                                       ? kShoutConsumerAV
                                       : EffectResolveAV(a, e.consumer);
                if (cav >= 0 || cav == kShoutConsumerAV) {
                    auto it = consumerOwner.find(cav);
                    if (it != consumerOwner.end() && it->second != key)
                        conflictKeys.insert(key);
                    else
                        consumerOwner[cav] = key;
                }
            }
        }
    // Cleanup: state or ledger entries no longer desired.
    std::set<std::string> known;
    for (auto& [key, st] : g_effectState) known.insert(key);
    for (auto& [key, led] : g_effectLedger) known.insert(key);
    for (auto& [key, led] : g_globalLedger) known.insert(key);
    for (auto& key : known) {
        if (desired.count(key) && !conflictKeys.count(key)) continue;
        auto& st = g_effectState[key];
        RemoveEffectApplied(key, st, owner,
                            conflictKeys.count(key) ? "consumer conflict"
                                                    : "removed/disabled");
        if (conflictKeys.count(key)) {
            st.status = "error";
            st.error = "another spend/gate effect already owns this consumer";
            EffectLogOnce(st, "conflict",
                          std::format("[DAF Writer] WARNING: effect {} {}", key,
                                      st.error));
        } else {
            g_effectState.erase(key);
        }
    }
    // Regen suppression release when no spend owns that consumer anymore.
    {
        std::set<std::int32_t> suppressed;
        for (auto& a : g_attrs)
            for (auto& e : a.effects)
                if (e.enabled && e.parseError.empty() && e.kind == "spend" &&
                    e.suppressRegen && !conflictKeys.count(EffectKey(a, e))) {
                    std::int32_t cav = IsShoutConsumer(e.consumer)
                                           ? kShoutConsumerAV
                                           : EffectResolveAV(a, e.consumer);
                    std::int32_t rav = VanillaRegenAV(cav);
                    if (rav >= 0) suppressed.insert(rav);
                }
        std::vector<std::int32_t> release;
        for (auto& [rav, contrib] : g_effectRegenApplied)
            if (!suppressed.count(rav)) release.push_back(rav);
        for (auto rav : release) {
            // SuppressConsumerRegen keys by consumer AV; find it back.
            SuppressConsumerRegen(rav - 3, owner, false);
        }
    }
    bool anySpendGate = false;
    for (auto& a : g_attrs) {
        for (auto& e : a.effects) {
            std::string key = EffectKey(a, e);
            auto& st = g_effectState[key];
            if (!e.parseError.empty()) {
                st.status = "error";
                st.error = e.parseError;
                EffectLogOnce(st, "parse:" + e.parseError,
                              std::format("[DAF Writer] WARNING: effect {} ignored: {}",
                                          key, e.parseError));
                continue;
            }
            if (!e.enabled) continue;  // cleaned above
            if (conflictKeys.count(key)) continue;
            if (e.scope != "player") {
                RemoveEffectApplied(key, st, owner, "scope not implemented");
                st.status = "error";
                st.error = std::format("scope '{}' not implemented (player only)",
                                       e.scope);
                EffectLogOnce(st, "scope",
                              std::format("[DAF Writer] WARNING: effect {} {}", key,
                                          st.error));
                continue;
            }
            if (e.kind == "spend" || e.kind == "gate") {
                anySpendGate = true;
                SyncSpendGate(a, e, owner, st);
            } else if (e.kind == "passive" || e.kind == "threshold") {
                double value = 0.0;
                std::string error;
                if (!EffectCompute(a, e, owner, st, value, error)) {
                    RemoveEffectApplied(key, st, owner, "compute error");
                    st.status = "error";
                    st.error = error;
                    EffectLogOnce(st, "compute:" + error,
                                  std::format("[DAF Writer] WARNING: effect {} {}",
                                              key, error));
                    continue;
                }
                bool active = true;
                if (e.kind == "threshold") {
                    double readVal = st.sourceValue;
                    bool want = st.thresholdActive;
                    if (e.enterBelow && readVal < *e.enterBelow) want = true;
                    else if (e.exitAbove && readVal > *e.exitAbove) want = false;
                    else if (e.enterAbove && readVal > *e.enterAbove) want = true;
                    else if (e.exitBelow && readVal < *e.exitBelow) want = false;
                    double now = EffectNowSeconds();
                    if (want != st.thresholdActive) {
                        if (st.thresholdSince == 0.0 ||
                            now - st.thresholdSince >= e.minSeconds) {
                            st.thresholdActive = want;
                            st.thresholdSince = now;
                            Log(std::format("[DAF Writer] effect {} threshold {} "
                                            "(source {} {}={:.2f} enterBelow={} "
                                            "exitAbove={} enterAbove={} exitBelow={})",
                                            key, want ? "ENTER" : "EXIT",
                                            e.source.empty() ? a.id : e.source, e.read,
                                            readVal,
                                            e.enterBelow ? std::format("{:.1f}", *e.enterBelow) : "-",
                                            e.exitAbove ? std::format("{:.1f}", *e.exitAbove) : "-",
                                            e.enterAbove ? std::format("{:.1f}", *e.enterAbove) : "-",
                                            e.exitBelow ? std::format("{:.1f}", *e.exitBelow) : "-"),
                                true);
                        }
                    }
                    active = st.thresholdActive;
                }
                ApplyEffectValue(a, e, owner, st, value, active);
                if (e.kind == "threshold" && active && st.status == "applied")
                    st.status = "active";
            }
        }
    }
    g_hasSpendGate.store(anySpendGate);
    (void)reason;
}

bool g_numericApplied = false;  // base/regen overrides applied to a live player
void ApplyAll(const char* reason) {
    auto t0 = std::chrono::steady_clock::now();
    Log(std::format("[DAF Writer] apply ({}) attrs={}", reason, g_attrs.size()));
    // kDataLoaded defers numeric overrides (pre-save player),
    // but entering by coc never fires post load, so the base was never
    // applied in that session (Vigor --/--, measured 17 Dec 09:27). A
    // player present in a cell is a live player: apply then.
    auto* livePlayer = RE::PlayerCharacter::GetSingleton();
    const bool numericReady = std::string(reason) != "kDataLoaded" ||
                              (livePlayer && livePlayer->GetParentCell());
    if (!numericReady)
        Log("[DAF Writer] kDataLoaded: numeric overrides deferred until post load game (player is pre-save)");
    ResolveSlots();
    auto* player = RE::PlayerCharacter::GetSingleton();
    // AsActorValueOwner: direct player->GetBaseActorValue uses the wrong
    // subobject in this CommonLib layout and crashed at call [rax+0x18]
    // with rax=0 (crash 2026-12-13 10:59, av=165). DPF uses this accessor.
    auto* owner = player ? player->AsActorValueOwner() : nullptr;
    for (const Attribute* attrPtr : DerivedApplyOrder()) {
        const Attribute& a = *attrPtr;
        if (a.kind == "avg") {
            auto it = g_adopted.find(a.avgName);
            if (it == g_adopted.end()) {
                Log(std::format("[DAF Writer] WARNING: {} ({}) not resolved, skipping apply", a.id, a.avgName), true);
                continue;
            }
            std::uint32_t av = it->second;
            EnsureOwnAVI(av, a.avgName, a.displayName.value_or(a.avgName));
            Log(std::format("[DAF Writer] {} displayName {} ('{}') regen {} (AVG TOML, next game start)",
                            a.id, a.displayName ? "override" : "herdado",
                            a.displayName.value_or(a.avgName),
                            a.regenRatePercent ? "override" : "herdado"));
            if (!owner) { Log("[DAF Writer] WARNING: no player/owner yet, base not applied", true); continue; }
            auto actorValue = static_cast<RE::ActorValue>(av);
            float curBase = owner->GetBaseActorValue(actorValue);
            float cur = owner->GetActorValue(actorValue);
            if (numericReady) {
                bool hadEntry = g_baseApplied.count(a.id) > 0;
                AbsorbDerivedDrift(a, static_cast<std::int32_t>(av), owner);
                std::optional<float> target = BaseTarget(a, owner);
                ReconcileOverride(g_baseApplied, a, "base", target, owner,
                                  static_cast<std::int32_t>(av), curBase,
                                  !g_baseOverrideRemoved.count(a.id));
                NoteDerivedApplied(a, static_cast<std::int32_t>(av), owner);
                if (!target && hadEntry) g_baseOverrideRemoved.insert(a.id);
            }
            Log(std::format("[DAF Writer] {} index={} base {:.2f}->{:.2f} current {:.2f}->{:.2f} permanent={:.2f} (player only)",
                            a.avgName, av, curBase, owner->GetBaseActorValue(actorValue), cur,
                            owner->GetActorValue(actorValue), owner->GetPermanentActorValue(actorValue)), true);
        } else if (a.kind == "vanilla" && a.vanillaIndex >= 0 &&
                   a.vanillaIndex < static_cast<int>(RE::ActorValue::kTotal)) {
            auto* avi = InfoSafe(static_cast<std::uint32_t>(a.vanillaIndex));
            if (!avi) { Log(std::format("[DAF Writer] WARNING: vanilla {} AVI null", a.id), true); continue; }
            const char* old = avi->GetFullName();
            std::string currentName = old ? old : "";
            if (!g_originalFullName.count(a.vanillaIndex) &&
                (!g_appliedDisplayName.count(a.id) || currentName != g_appliedDisplayName[a.id]))
                g_originalFullName[a.vanillaIndex] = currentName;
            if (a.displayName) {
                if (*a.displayName != currentName) {
                    avi->SetFullName(a.displayName->c_str());
                    Log(std::format("[DAF Writer] vanilla rename index={} enumName={} fullName '{}' -> '{}' override (enumName untouched)",
                                    a.vanillaIndex, avi->enumName ? avi->enumName : "?", currentName, *a.displayName), true);
                } else {
                    Log(std::format("[DAF Writer] vanilla {} displayName override '{}' already in place",
                                    a.id, *a.displayName));
                }
                g_appliedDisplayName[a.id] = *a.displayName;
            } else if (g_appliedDisplayName.count(a.id) && currentName == g_appliedDisplayName[a.id] &&
                       g_originalFullName.count(a.vanillaIndex)) {
                avi->SetFullName(g_originalFullName[a.vanillaIndex].c_str());
                Log(std::format("[DAF Writer] vanilla {} displayName override removed -> herdado, fullName '{}' -> '{}' restored",
                                a.id, currentName, g_originalFullName[a.vanillaIndex]), true);
                g_appliedDisplayName.erase(a.id);
            } else {
                Log(std::format("[DAF Writer] vanilla {} index={} enumName={} fullName='{}' herdado, kept",
                                a.id, a.vanillaIndex, avi->enumName ? avi->enumName : "?", currentName));
            }
            if (!owner) {
                Log(std::format("[DAF Writer] WARNING: no player/owner yet, vanilla {} base/regen not applied", a.id), true);
                continue;
            }
            if (!numericReady) continue;
            auto actorValue = static_cast<RE::ActorValue>(a.vanillaIndex);
            bool hadEntry = g_baseApplied.count(a.id) > 0;
            AbsorbDerivedDrift(a, a.vanillaIndex, owner);
            std::optional<float> target = BaseTarget(a, owner);
            ReconcileOverride(g_baseApplied, a, "base", target, owner, a.vanillaIndex,
                              owner->GetBaseActorValue(actorValue), false);
            NoteDerivedApplied(a, a.vanillaIndex, owner);
            if (!target && hadEntry) g_baseOverrideRemoved.insert(a.id);
            // Regen: rate override targets the permanent HealRate /
            // MagickaRate / StaminaRate value, applied as a base
            // contribution on that AV. Vanilla has no per-pool delay or
            // fixed-amount regen, so those overrides cannot apply here;
            // the Editor should not offer them for vanilla attributes.
            std::int32_t regenAV = VanillaRegenAV(a.vanillaIndex);
            std::optional<float> regenOverride;
            if (a.regenRatePercent) regenOverride = static_cast<float>(*a.regenRatePercent);
            if (regenAV >= 0) {
                ReconcileOverride(g_regenApplied, a, "regenRate", regenOverride, owner, regenAV,
                                  owner->GetPermanentActorValue(static_cast<RE::ActorValue>(regenAV)), false);
            } else if (regenOverride) {
                Log(std::format("[DAF Writer] WARNING: vanilla {} index={} has no regen AV, regenRate override not applied",
                                a.id, a.vanillaIndex), true);
            }
            if (a.regenDelay || (a.regenFixed && *a.regenFixed))
                Log(std::format("[DAF Writer] WARNING: vanilla {} regen delay/fixed override not applicable (no vanilla per-pool delay/fixed regen), rate only",
                                a.id), true);
        }
    }
    // Own AVI for spare slots without an attribute definition yet.
    for (auto& [name, av] : g_adopted) {
        bool hasAttr = false;
        for (auto& a : g_attrs) if (a.avgName == name) hasAttr = true;
        if (!hasAttr) EnsureOwnAVI(av, name, name);
    }
    if (numericReady && owner) {
        g_numericApplied = true;
        ApplyEffects(owner, reason);
    }
    EnsureDerivedWatcher();
    WriteEffectiveSnapshot(reason);
    double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t0).count();
    Log(std::format("[DAF Writer] perf apply ({}) {:.1f}ms numericReady={}", reason, ms, numericReady), true);
}


// Source-change watcher: one light thread sleeping 500 ms; it only posts a
// main-thread task (all ActorValue reads stay on the main thread), and only
// while a derived attribute exists. The task reapplies only when a source
// permanent value actually moved, so an unchanged game pays a few reads
// twice a second and no log lines.
void DerivedSourceCheck() {
    if (!g_hasDerived.load() && !g_hasEffects.load()) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* owner = player ? player->AsActorValueOwner() : nullptr;
    if (!owner || !player->GetParentCell()) return;
    // AVG slots resolve after kDataLoaded (the extended ActorValueList
    // is not present yet there), and a coc session may never fire post
    // load or a forcing menu reload. Retry here: once a slot adopts,
    // reapply everything so base/effects land without a menu reopen.
    {
        bool unresolved = false;
        for (auto& a : g_attrs)
            if (a.kind == "avg" && !g_adopted.count(a.avgName))
                unresolved = true;
        if (unresolved) {
            std::size_t before = g_adopted.size();
            ResolveSlots();
            if (g_adopted.size() > before) {
                Log("[DAF Writer] AVG slots resolved in watcher, "
                    "reapplying",
                    true);
                ApplyAll("avg slots resolved");
                return;
            }
        }
    }
    if (g_hasEffects.load()) ApplyEffects(owner, "watcher tick");
    if (g_shoutEffectiveDirty) {
        g_shoutEffectiveDirty = false;
        WriteEffectiveSnapshot("shout state");
    }
    if (!g_hasDerived.load()) return;
    if (player) {
        double lvl = player->GetLevel();
        for (auto& [id, vars] : g_derivedLastVars) {
            auto it = vars.find("level");
            if (it != vars.end() && std::fabs(it->second - lvl) > 0.001) {
                Log(std::format("[DAF Writer] character level {:.0f} -> {:.0f}, "
                                "recalculating derived {}", it->second, lvl, id), true);
                ApplyAll("character level changed");
                return;
            }
        }
    }
    for (auto& a : g_attrs) {
        if (!a.derived || g_derivedCycleIds.count(a.id)) continue;
        for (auto& ds : a.derived->sources) {
            std::int32_t srcAV = DerivedSourceAV(ds.source);
            if (srcAV < 0) continue;
            double v = owner->GetPermanentActorValue(static_cast<RE::ActorValue>(srcAV));
            auto last = g_derivedLastVars.find(a.id);
            auto lastVar = last == g_derivedLastVars.end()
                               ? std::map<std::string, double>::iterator{}
                               : last->second.find(ds.var);
            bool known = last != g_derivedLastVars.end() && lastVar != last->second.end();
            if (!known || std::fabs(lastVar->second - v) > 0.001) {
                Log(std::format("[DAF Writer] derived source changed: {} {}={} {:.2f} -> {:.2f}, recalculating without menu reopen",
                                a.id, ds.var, ds.source, known ? lastVar->second : 0.0, v),
                    true);
                ApplyAll("derived source changed");
                return;
            }
        }
    }
}
void EnsureDerivedWatcher() {
    if (!g_hasDerived.load() && !g_hasEffects.load()) return;
    if (g_derivedWatcherStarted.exchange(true)) return;
    std::thread([]() {
        Log("[DAF Writer] derived/effects watcher thread started (100 ms spend/gate, "
            "500 ms derived/passive main-thread check)", true);
        int tick = 0;
        while (true) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            ++tick;
            if (!g_hasDerived.load() && !g_hasEffects.load()) continue;
            // Spend/gate sync wants the fast tick; passive/threshold and
            // derived sources are fine at 500 ms.
            if (!g_hasSpendGate.load() && (tick % 5) != 0) continue;
            if (g_derivedCheckPending.exchange(true)) continue;
            auto* task = SKSE::GetTaskInterface();
            if (!task) {
                g_derivedCheckPending.store(false);
                continue;
            }
            task->AddTask([]() {
                g_derivedCheckPending.store(false);
                DerivedSourceCheck();
            });
        }
    }).detach();
}

void ReloadAndApply(const char* reason, bool force) {
    LoadIni();
    if (!force && FileSignature() == g_signature && !g_attrs.empty()) return;
    Log(std::format("[DAF Writer] reload ({})", reason), true);
    LoadAttributes();
    GenerateAvgToml();
    ApplyAll(reason);
}


// ---- Level up (Phase 3) --------------------------------------------------
// Native levelupmenu.swf expanded in place: Accept hook registers our
// GameDelegate callbacks, AdvanceMovie hook injects a cloned native button per
// new attribute (label = displayName, vanilla buttons renamed/hidden per JSON),
// press -> native MessageBox confirmation -> exact configured gain on the
// chosen AV only -> AdvanceLevel(false) -> native close -> queue reopen.
// Vanilla choices pass through the ConfirmLevelUpAttributeCallback::Run hook,
// which measures the applied gain, adjusts it to the configured gain when it
// differs, and records the ledger. Perk point is never granted by us.
Attribute* FindAttr(const std::string& id) {
    for (auto& a : g_attrs) if (a.id == id) return &a;
    return nullptr;
}
std::int32_t AttrAV(const Attribute& a) {
    if (a.kind == "vanilla") return a.vanillaIndex;
    auto it = g_adopted.find(a.avgName);
    return it == g_adopted.end() ? -1 : static_cast<std::int32_t>(it->second);
}
std::string AttrDisplay(const Attribute& a) {
    if (a.displayName) return *a.displayName;
    std::int32_t av = AttrAV(a);
    if (av >= 0) if (auto* avi = InfoSafe(static_cast<std::uint32_t>(av)))
        if (avi->GetFullName()) return avi->GetFullName();
    return a.id;
}
// ---- Effective snapshot for the Editor -----------------------------------
// Data/SKSE/Plugins/DynamicAttributes/effective.json, written on load and
// reload (ApplyAll), after a level-up choice and on menu open, but only
// when the payload changes. Per attribute: live effective displayName (AVI
// fullName), player base/current/permanent, effective regen (vanilla: the
// permanent HealRate/MagickaRate/StaminaRate AV 27/28/29, delay/fixed null
// because vanilla has no such source; avg: the configured AVG formula when
// it is an override, otherwise null/unknown), effective level-up gain
// (override or iAVDhmsLevelUp) and which fields are overrides in the JSON.
// The Editor shows effective values as herdado and only writes back fields
// the user actually edited; returning a field to herdado writes null.
std::string g_lastEffectivePayload;
void WriteEffectiveSnapshot(const char* reason) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* owner = player ? player->AsActorValueOwner() : nullptr;
    nlohmann::json root;
    root["schemaVersion"] = 2;
    root["generatedBy"] = "DynamicAttributeWriter";
    root["characterLevel"] = player ? player->GetLevel() : 0;
    root["attributes"] = nlohmann::json::array();
    for (auto& a : g_attrs) {
        std::int32_t av = AttrAV(a);
        nlohmann::json entry;
        entry["id"] = a.id;
        entry["kind"] = a.kind;
        entry["type"] = a.type;  // pool | flat (DPF contract, )
        entry["configRevision"] = a.revision;
        entry["configSchemaVersion"] = a.schemaVersion;
        entry["file"] = a.file;
        entry["actorValue"] = av >= 0 ? nlohmann::json(av) : nlohmann::json(nullptr);
        entry["vanillaIndex"] = a.kind == "vanilla" ? nlohmann::json(a.vanillaIndex) : nlohmann::json(nullptr);
        entry["avgName"] = a.kind == "avg" ? nlohmann::json(a.avgName) : nlohmann::json(nullptr);
        entry["levelUpAppears"] = a.levelUpAppears;
        nlohmann::json eff;
        std::string liveName;
        if (av >= 0) if (auto* avi = InfoSafe(static_cast<std::uint32_t>(av)))
            if (avi->GetFullName()) liveName = avi->GetFullName();
        if (liveName.empty()) liveName = AttrDisplay(a);
        eff["displayName"] = liveName;
        if (owner && av >= 0) {
            auto v = static_cast<RE::ActorValue>(av);
            eff["base"] = owner->GetBaseActorValue(v);
            eff["current"] = owner->GetActorValue(v);
            eff["permanent"] = owner->GetPermanentActorValue(v);
        } else {
            eff["base"] = nullptr;
            eff["current"] = nullptr;
            eff["permanent"] = nullptr;
        }
        nlohmann::json regen;
        if (a.kind == "vanilla") {
            std::int32_t regenAV = VanillaRegenAV(a.vanillaIndex);
            if (owner && regenAV >= 0) {
                auto rv = static_cast<RE::ActorValue>(regenAV);
                regen["ratePercentOfMaxPerSecond"] = owner->GetPermanentActorValue(rv);
                regen["baseRate"] = owner->GetBaseActorValue(rv);
                regen["source"] = std::format("actorValue:{}", regenAV);
            } else {
                regen["ratePercentOfMaxPerSecond"] = nullptr;
                regen["baseRate"] = nullptr;
                regen["source"] = "unknown";
            }
            regen["delaySeconds"] = nullptr;  // no vanilla source
            regen["fixed"] = nullptr;         // vanilla regen is percent-of-max
        } else {
            // AVG formula is only known when we generated it from an
            // override; another mod's TOML formula is not read here.
            regen["ratePercentOfMaxPerSecond"] = a.regenRatePercent
                ? nlohmann::json(*a.regenRatePercent) : nlohmann::json(nullptr);
            regen["delaySeconds"] = a.regenDelay
                ? nlohmann::json(*a.regenDelay) : nlohmann::json(nullptr);
            regen["fixed"] = a.regenFixed
                ? nlohmann::json(*a.regenFixed) : nlohmann::json(nullptr);
            regen["baseRate"] = nullptr;
            regen["source"] = a.regenRatePercent ? "config:avgToml" : "unknown";
        }
        eff["regen"] = regen;
        const char* gainSource = nullptr;
        eff["levelUpGain"] = EffectiveGain(a, &gainSource);
        eff["levelUpGainSource"] = gainSource ? gainSource : "unknown";
        eff["levelUpGainFormula"] = a.gainFormula.empty()
                                        ? nlohmann::json(nullptr)
                                        : nlohmann::json(a.gainFormula);
        eff["levelUpGainEvaluated"] =
            owner && av >= 0 ? nlohmann::json(EffectiveGainValue(a, owner, av))
                             : nlohmann::json(nullptr);
        entry["effective"] = eff;
        // Derived state for the Editor preview: sources with live values,
        // formula and the formula target right now. source/x mirror the
        // first source for older readers.
        if (a.derived) {
            nlohmann::json d;
            d["formula"] = a.derived->formula;
            d["sources"] = nlohmann::json::array();
            DerivedExpr::Vars vars;
            std::string error;
            bool allResolved = owner != nullptr;
            for (auto& ds : a.derived->sources) {
                std::int32_t srcAV = DerivedSourceAV(ds.source);
                nlohmann::json item;
                item["var"] = ds.var;
                item["source"] = ds.source;
                item["actorValue"] = srcAV >= 0 ? nlohmann::json(srcAV)
                                                : nlohmann::json(nullptr);
                if (owner && srcAV >= 0) {
                    double v = owner->GetPermanentActorValue(
                        static_cast<RE::ActorValue>(srcAV));
                    vars[ds.var] = v;
                    item["value"] = v;
                } else {
                    allResolved = false;
                    item["value"] = nullptr;
                    if (error.empty())
                        error = std::format("source '{}' for variable '{}' unresolved "
                                            "or no player yet", ds.source, ds.var);
                }
                d["sources"].push_back(item);
            }
            if (!a.derived->sources.empty()) {
                auto& first = a.derived->sources.front();
                d["source"] = first.source;
                d["sourceActorValue"] = d["sources"][0]["actorValue"];
                d["x"] = d["sources"][0]["value"];
            }
            {
                std::int32_t selfAV = a.kind == "vanilla"
                                          ? a.vanillaIndex
                                          : (g_adopted.count(a.avgName)
                                                 ? static_cast<std::int32_t>(g_adopted[a.avgName])
                                                 : -1);
                auto led = g_baseApplied.find(a.id);
                double exclude = led != g_baseApplied.end() ? led->second.contribution : 0.0;
                AddNamespaceVars(vars, owner, a, selfAV, exclude);
            }
            double target = 0.0;
            bool ok = allResolved &&
                      DerivedExpr::Eval(a.derived->formula, vars, target, error) &&
                      target >= 0.0;
            if (allResolved && !ok && error.empty()) error = "negative result";
            float bonus = g_derivedBonus.count(a.id) ? g_derivedBonus[a.id] : 0.0f;
            d["levelUpBonus"] = bonus;
            if (ok) target += bonus;
            d["target"] = ok ? nlohmann::json(target) : nlohmann::json(nullptr);
            d["error"] = ok ? nlohmann::json(nullptr) : nlohmann::json(error);
            entry["derived"] = d;
        } else {
            entry["derived"] = nullptr;
        }
        {
            nlohmann::json fx = nlohmann::json::array();
            for (auto& e : a.effects) {
                nlohmann::json item;
                item["id"] = e.id;
                item["kind"] = e.kind;
                item["enabled"] = e.enabled;
                item["source"] = e.source.empty() ? a.id : e.source;
                item["read"] = e.read;
                item["formula"] = e.formula;
                item["target"] = e.target;
                item["targetType"] = e.targetType;
                item["entryFunction"] = e.entryFunction;
                item["consumer"] = e.consumer;
                {
                    nlohmann::json conds = nlohmann::json::array();
                    for (auto& c : e.conditions) {
                        nlohmann::json ci;
                        ci["tab"] = c.tab;
                        ci["function"] = c.function;
                        ci["param"] = c.param;
                        ci["param2"] = c.param2;
                        ci["paramType"] = c.paramType;
                        ci["or"] = c.orFlag;
                        ci["op"] = c.op;
                        ci["value"] = c.value;
                        conds.push_back(ci);
                    }
                    item["conditions"] = conds;
                }
                auto it = g_effectState.find(a.id + "/" + e.id);
                if (it != g_effectState.end()) {
                    auto& st = it->second;
                    item["status"] = st.status;
                    item["error"] = st.error.empty() ? nlohmann::json(nullptr)
                                                     : nlohmann::json(st.error);
                    item["sourceValue"] = st.hasSourceValue
                                              ? nlohmann::json(st.sourceValue)
                                              : nlohmann::json(nullptr);
                    item["computed"] = st.hasComputed ? nlohmann::json(st.computed)
                                                      : nlohmann::json(nullptr);
                    item["appliedDelta"] = st.appliedDelta;
                    item["targetActorValue"] = st.appliedAV >= 0
                                                   ? nlohmann::json(st.appliedAV)
                                                   : nlohmann::json(nullptr);
                    item["consumerActorValue"] = st.consumerAV >= 0
                                                     ? nlohmann::json(st.consumerAV)
                                                     : nlohmann::json(nullptr);
                    item["sourceActorValue"] = st.sourceAV >= 0
                                                   ? nlohmann::json(st.sourceAV)
                                                   : nlohmann::json(nullptr);
                    item["thresholdActive"] = st.thresholdActive;
                    item["totalSpent"] = st.totalSpent;
                    if (IsShoutConsumer(e.consumer)) {
                        item["shoutName"] = st.shoutName;
                        item["shoutLevel"] = st.shoutLevel;
                        item["shoutBlocked"] = st.shoutBlocked;
                        item["nextShoutCost"] = st.shoutNextCost;
                        item["shoutRecoveryMult"] = st.shoutMult;
                        item["voiceTimer"] = st.voiceTimer;
                        item["voiceRecoveryTime"] = st.voiceRecovery;
                        item["voiceTimeElapsed"] = st.voiceElapsed;
                        item["voiceState"] = st.voiceState;
                        item["shoutVariation"] = st.shoutVariation;
                        item["voicePoints"] = st.voicePoints;
                        item["voiceRate"] = st.voiceRate;
                    }
                } else {
                    item["status"] = e.parseError.empty() ? "pending" : "error";
                    item["error"] = e.parseError.empty()
                                        ? nlohmann::json(nullptr)
                                        : nlohmann::json(e.parseError);
                }
                fx.push_back(item);
            }
            entry["effects"] = fx;
        }
        nlohmann::json overrides;
        overrides["displayName"] = a.displayName.has_value();
        overrides["base"] = a.base.has_value();
        overrides["derived"] = a.derived.has_value();
        overrides["regenRate"] = a.regenRatePercent.has_value();
        overrides["regenDelay"] = a.regenDelay.has_value();
        overrides["regenFixed"] = a.regenFixed.has_value();
        overrides["levelUpGain"] = a.gain.has_value();
        entry["overrides"] = overrides;
        root["attributes"].push_back(entry);
    }
    {
        // Discovery for the Editor Effects tab: every ActorValue the game
        // names (vanilla + AVG-declared, ours and other mods'), entry
        // points with donor counts, magic-effect consumers per AV, and
        // AVG TOML declarations found in the load order.
        ScanConsumers();
        nlohmann::json avs = nlohmann::json::array();
        const auto total = static_cast<std::uint32_t>(RE::ActorValue::kTotal);
        for (std::uint32_t av = 0; av < total + 64; ++av) {
            const char* name =
                RE::ActorValueList::GetActorValueName(static_cast<RE::ActorValue>(av));
            if (!name || !name[0]) continue;
            nlohmann::json item;
            item["index"] = av;
            item["name"] = name;
            std::string full;
            if (auto* avi = InfoSafe(av))
                if (avi->GetFullName()) full = avi->GetFullName();
            item["fullName"] = full.empty() ? nlohmann::json(nullptr)
                                            : nlohmann::json(full);
            auto cit = g_consumers.find(static_cast<std::int32_t>(av));
            item["effectSettings"] =
                cit != g_consumers.end() ? cit->second.effectSettings : 0;
            avs.push_back(item);
        }
        root["actorValues"] = avs;
        nlohmann::json eps = nlohmann::json::array();
        for (int i = 0; i < static_cast<int>(RE::BGSEntryPoint::ENTRY_POINT::kTotal);
             ++i) {
            auto* ep = RE::BGSEntryPoint::GetEntryPoint(
                static_cast<RE::BGSEntryPoint::ENTRY_POINT>(i));
            nlohmann::json item;
            item["index"] = i;
            // Guarded inspection only (CTD 19 Dec, this loop: a parameter
            // name pointer of 1 reached strlen via nlohmann). Raw ep
            // pointers never reach the JSON writer; an unusable EP is
            // published with parameters=[] + parametersError and logged.
            auto epParams = InspectEntryPointParameters(ep, i, "snapshot");
            item["name"] = epParams.epName;
            auto dit = g_entryPointDonors.find(i);
            item["donorEntries"] = dit != g_entryPointDonors.end() ? dit->second : 0;
            nlohmann::json params = nlohmann::json::array();
            if (epParams.structuralOk)
                for (std::uint32_t pi = 0; pi < epParams.count; ++pi) {
                    nlohmann::json prm;
                    prm["name"] = epParams.names[pi];
                    prm["nameValid"] = !epParams.names[pi].empty();
                    prm["nonActor"] = epParams.nonActor[pi];
                    params.push_back(prm);
                }
            item["parameters"] = params;
            item["parametersError"] =
                epParams.structuralOk ? nlohmann::json(nullptr)
                                      : nlohmann::json(epParams.problem);
            eps.push_back(item);
        }
        root["entryPoints"] = eps;
        {
            nlohmann::json cfs = nlohmann::json::array();
            for (int i = 0;
                 i < static_cast<int>(RE::FUNCTION_DATA::FunctionID::kTotal); ++i) {
                nlohmann::json item;
                item["index"] = i;
                item["name"] = ConditionFunctionName(i);
                auto uit = g_conditionFunctionUses.find(i);
                item["donorUses"] = uit != g_conditionFunctionUses.end()
                                        ? uit->second
                                        : 0;
                cfs.push_back(item);
            }
            root["conditionFunctions"] = cfs;
            nlohmann::json globs = nlohmann::json::array();
            for (auto& g : g_globals) {
                nlohmann::json item;
                item["editorID"] = g.editorID;
                // Live value (not the scan-time one) so a globalDelta
                // target shows its current number in the Editor/proof.
                auto* live = RE::TESForm::LookupByEditorID<RE::TESGlobal>(g.editorID);
                item["value"] = live ? live->value : g.value;
                item["constant"] = g.constant;
                globs.push_back(item);
            }
            root["globals"] = globs;
            // Compact [editorID, name, formID] tuples per category.
            nlohmann::json cforms = nlohmann::json::object();
            for (auto& [cat, forms] : g_conditionForms) {
                nlohmann::json arr = nlohmann::json::array();
                for (auto& f : forms)
                    arr.push_back({f.editorID, f.name, f.formID});
                cforms[cat] = arr;
            }
            root["conditionForms"] = cforms;
        }
        nlohmann::json cons = nlohmann::json::array();
        for (auto& [av, info] : g_consumers) {
            nlohmann::json item;
            item["actorValue"] = av;
            item["effectSettings"] = info.effectSettings;
            item["sample"] = info.sample;
            cons.push_back(item);
        }
        root["consumers"] = cons;
        nlohmann::json avgDecl = nlohmann::json::array();
        {
            std::error_code dec;
            for (auto& de : std::filesystem::directory_iterator(kAvgDir, dec)) {
                if (de.path().extension() != ".toml") continue;
                for (auto& n : DeclaredNamesIn(de.path())) {
                    nlohmann::json item;
                    item["name"] = n;
                    item["file"] = de.path().filename().string();
                    avgDecl.push_back(item);
                }
            }
        }
        root["avgDeclared"] = avgDecl;
        // The generic shout consumer, discovered live: equipped shout,
        // per-word recovery and the AVs that scale it.
        {
            nlohmann::json sc;
            sc["consumer"] = "shout";
            auto* player = RE::PlayerCharacter::GetSingleton();
            RE::TESShout* shout = player ? player->GetCurrentShout() : nullptr;
            sc["equippedShout"] =
                shout && shout->GetFullName()
                    ? nlohmann::json(shout->GetFullName())
                    : nlohmann::json(nullptr);
            sc["currentShoutLevel"] =
                player ? player->GetCurrentShoutLevel() : -1;
            nlohmann::json vars = nlohmann::json::array();
            if (shout)
                for (int i = 0; i < 3; ++i) {
                    nlohmann::json v;
                    v["words"] = i + 1;
                    v["recoveryTime"] = shout->variations[i].recoveryTime;
                    vars.push_back(v);
                }
            sc["variations"] = vars;
            if (owner) {
                sc["shoutRecoveryMult"] =
                    owner->GetActorValue(RE::ActorValue::kShoutRecoveryMult);
                sc["voicePoints"] =
                    owner->GetActorValue(RE::ActorValue::kVoicePoints);
                sc["voiceRate"] =
                    owner->GetActorValue(RE::ActorValue::kVoiceRate);
            }
            sc["voiceTimer"] =
                player ? player->GetActorRuntimeData().voiceTimer : 0.0f;
            sc["voiceRecoveryTime"] =
                player ? player->GetVoiceRecoveryTime() : 0.0f;
            if (auto* high = player ? player->GetHighProcess() : nullptr) {
                sc["voiceTimeElapsed"] = high->voiceTimeElapsed;
                sc["voiceState"] = static_cast<int>(
                    *reinterpret_cast<const std::uint32_t*>(
                        &high->voiceState));
                sc["shoutVariation"] =
                    static_cast<int>(high->currentShoutVariation);
            }
            root["shoutConsumer"] = sc;
        }
    }
    std::string payload = root.dump(2);
    if (payload == g_lastEffectivePayload) return;
    std::string existing;
    { std::ifstream f(kEffectivePath); existing.assign(std::istreambuf_iterator<char>(f), {}); }
    g_lastEffectivePayload = payload;
    if (existing == payload) {
        Log(std::format("[DAF Writer] effective.json unchanged on disk ({}), not rewriting", reason));
        return;
    }
    std::error_code ec;
    std::filesystem::create_directories("Data/SKSE/Plugins/DynamicAttributes", ec);
    std::ofstream f(kEffectivePath, std::ios::trunc);
    if (!f.is_open()) {
        Log(std::format("[DAF Writer] WARNING: cannot write {}", kEffectivePath), true);
        g_lastEffectivePayload.clear();  // retry on the next trigger
        return;
    }
    f << payload;
    Log(std::format("[DAF Writer] effective.json written ({}) attrs={}", reason, g_attrs.size()), true);
}
void Snapshot(const char* when) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) { Log(std::format("[DAF Writer] snapshot {}: no player", when), true); return; }
    auto* owner = player->AsActorValueOwner();
    auto* skills = player->GetInfoRuntimeData().skills;
    std::string line = std::format(
        "[DAF Writer] snapshot {}: level={} perkCount={} xp={:.2f} threshold={:.2f} canLevelUp={}",
        when, player->GetLevel(), player->GetGameStatsData().perkCount,
        skills && skills->data ? skills->data->xp : -1.0f,
        skills && skills->data ? skills->data->levelThreshold : -1.0f,
        skills ? skills->CanLevelUp() : false);
    auto addAV = [&](const char* name, std::int32_t av) {
        if (av < 0 || !owner) return;
        auto v = static_cast<RE::ActorValue>(av);
        line += std::format(" {}[{}] base={:.2f} cur={:.2f} perm={:.2f}", name, av,
                            owner->GetBaseActorValue(v), owner->GetActorValue(v),
                            owner->GetPermanentActorValue(v));
    };
    addAV("Health", 24); addAV("Magicka", 25); addAV("Stamina", 26);
    for (auto& a : g_attrs) if (a.kind == "avg") addAV(a.id.c_str(), AttrAV(a));
    Log(line, true);
}
void ScheduleQueueCheckNow(const char* after);
void ScheduleQueueCheck(const char* after) {
    // Delay so a synthetic/stuck click cannot click through the reopened
    // menu and confirmation in a loop (measured 12:43, 10 choices/1 click).
    std::thread([after]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
        if (auto* task = SKSE::GetTaskInterface())
            task->AddTask([after]() { ScheduleQueueCheckNow(after); });
    }).detach();
}
void ScheduleQueueCheckNow(const char* after) {
    if (auto* task = SKSE::GetTaskInterface())
        task->AddTask([after]() {
            if (auto* task2 = SKSE::GetTaskInterface())
                task2->AddTask([after]() {
                    auto* player = RE::PlayerCharacter::GetSingleton();
                    auto* skills = player ? player->GetInfoRuntimeData().skills : nullptr;
                    bool can = skills && skills->CanLevelUp();
                    auto* ui = RE::UI::GetSingleton();
                    bool menuOpen = ui && ui->GetMenu<RE::LevelUpMenu>() != nullptr;
                    Log(std::format("[DAF Writer] queue check after {}: canLevelUp={} levelUpMenuOpen={}",
                                    after, can, menuOpen), true);
                    Snapshot("queue check");
                    if (can && !menuOpen) {
                        RE::UIMessageQueue::GetSingleton()->AddMessage(
                            RE::LevelUpMenu::MENU_NAME, RE::UI_MESSAGE_TYPE::kShow, nullptr);
                        Log("[DAF Writer] queue: reopening LevelUpMenu for the next pending level", true);
                    }
                });
        });
}
std::string g_pendingChoice;
void ApplyChoice(const std::string& id) {
    Attribute* a = FindAttr(id);
    if (!a) { Log(std::format("[DAF Writer] WARNING: choice {} not in config", id), true); return; }
    ResolveSlots();
    std::int32_t av = AttrAV(*a);
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* owner = player ? player->AsActorValueOwner() : nullptr;
    if (av < 0 || !owner) {
        Log(std::format("[DAF Writer] WARNING: choice {} av={} owner={} - not applying", id, av, owner != nullptr), true);
        return;
    }
    Snapshot("before custom gain");
    auto v = static_cast<RE::ActorValue>(av);
    float baseBefore = owner->GetBaseActorValue(v);
    std::string gainDesc;
    float gain = EffectiveGainValue(*a, owner, av, &gainDesc);
    owner->ModBaseActorValue(v, gain);
    float baseAfter = owner->GetBaseActorValue(v);
    if (a->type == "pool") owner->RestoreActorValue(v, 100000.0f);  // vanilla pools refill on level up
    g_ledger.push_back({a->id, player->GetLevel(), gain});
    Log(std::format("[DAF Writer] choice applied id={} av={} gain={:+.2f} ({}) base {:.2f}->{:.2f} ledgerSize={}",
                    a->id, av, gain, gainDesc, baseBefore, baseAfter, g_ledger.size()), true);
    Snapshot("after custom gain, before AdvanceLevel");
    if (auto* skills = player->GetInfoRuntimeData().skills) skills->AdvanceLevel(false);
    Snapshot("after AdvanceLevel(false)");
    RE::UIMessageQueue::GetSingleton()->AddMessage(
        RE::LevelUpMenu::MENU_NAME, RE::UI_MESSAGE_TYPE::kHide, nullptr);
    Log("[DAF Writer] LevelUpMenu hide sent (native close)", true);
    WriteEffectiveSnapshot("custom choice");
    // Derived target: the gain becomes level-up bonus on top of the
    // formula. Derived source: the watcher recalculates the target.
    if (auto* task = SKSE::GetTaskInterface())
        task->AddTask([]() { ApplyAll("level-up choice"); });
    ScheduleQueueCheck("custom choice");
}
// queued Enter consumed late accepted the confirmation
// with no separate input (23s later). Accept (button=0)
// now only counts with a FRESH input edge after the confirmation
// opened: a press of an accept input (Enter/Space/mouse-left/gamepad)
// that either was not involved in opening, or was released after the
// opening and pressed again. A callback with no fresh edge is vetoed,
// denounced in the log, and the confirmation reopens without
// consuming anything. Cancel (button!=0, incl. Esc) always counts.
struct ConfirmInputState {
    std::set<std::string> held;              // accept inputs currently down
    std::map<std::string, std::chrono::steady_clock::time_point> lastDown;
    std::set<std::string> tainted;           // involved in opening this box
    std::set<std::string> releasedAfterOpen;
    bool freshEdge = false;
    // A real accept-input down landed while this box was open (even a
    // too-soon/tainted one that got vetoed). Distinguishes a deliberate
    // press the guard rejected from a queued callback with no press at
    // all; the veto reopen preserves openedAt only in the first case.
    bool sawPressAfterOpen = false;
    std::string freshWhat;
    std::chrono::steady_clock::time_point openedAt{};
};
ConfirmInputState g_confirmInput;
std::string ConfirmInputKey(RE::INPUT_DEVICE device, std::uint32_t code) {
    if (device == RE::INPUT_DEVICE::kKeyboard) {
        if (code == 0x1C || code == 0x9C) return "key:enter";
        if (code == 0x39) return "key:space";
        // E is Skyrim's activate/accept key and the MessageBox Ok
        // button answers it; without tracking it, every E accept was
        // vetoed as "no fresh edge" and the box reopened forever.
        if (code == 0x12) return "key:e";
        return "";
    }
    if (device == RE::INPUT_DEVICE::kMouse) {
        if (code == 0) return "mouse:left";
        return "";
    }
    if (device == RE::INPUT_DEVICE::kGamepad)
        return std::format("pad:{}", code);
    return "";
}
// Called from the input sink for every button event. Only accept
// inputs matter; everything else is ignored here.
void NoteConfirmInput(RE::INPUT_DEVICE device, std::uint32_t code, bool down, bool up) {
    std::string key = ConfirmInputKey(device, code);
    if (key.empty()) return;
    auto now = std::chrono::steady_clock::time_point::clock::now();
    if (down) {
        bool wasHeld = g_confirmInput.held.count(key) != 0;
        g_confirmInput.held.insert(key);
        g_confirmInput.lastDown[key] = now;
        if (!g_pendingChoice.empty() && !wasHeld) g_confirmInput.sawPressAfterOpen = true;
        if (!g_pendingChoice.empty() && !wasHeld && !g_confirmInput.freshEdge) {
            bool tainted = g_confirmInput.tainted.count(key) != 0;
            bool released = g_confirmInput.releasedAfterOpen.count(key) != 0;
            // A press landing in the first 600ms after opening is the
            // click-through/queued duplicate shape, not a deliberate
            // confirmation read-and-accept; it never counts as fresh.
            bool tooSoon = std::chrono::duration_cast<std::chrono::milliseconds>(
                               now - g_confirmInput.openedAt).count() < 600;
            if (tooSoon) {
                Log(std::format("[DAF Writer] confirmation press {} NOT fresh "
                                "(within 600ms of opening, queued/click-through guard) for {}",
                                key, g_pendingChoice), true);
            } else if (!tainted || released) {
                g_confirmInput.freshEdge = true;
                g_confirmInput.freshWhat = key;
                Log(std::format("[DAF Writer] confirmation fresh input edge {} "
                                "(tainted={} releasedAfterOpen={}) for {}",
                                key, tainted, released, g_pendingChoice), true);
            } else {
                Log(std::format("[DAF Writer] confirmation press {} NOT fresh "
                                "(involved in opening, no release after open yet) for {}",
                                key, g_pendingChoice), true);
            }
        }
    }
    if (up) {
        g_confirmInput.held.erase(key);
        if (!g_pendingChoice.empty()) {
            g_confirmInput.releasedAfterOpen.insert(key);
            Log(std::format("[DAF Writer] confirmation input released after open: {} for {}",
                            key, g_pendingChoice), true);
        }
    }
}
void ShowConfirmation(const std::string& id, bool reopened);
void ConfirmButton(std::uint8_t button) {
    std::string id = g_pendingChoice;
    Log(std::format("[DAF Writer] confirmation button={} for choice {} (0=Ok) freshEdge={} freshWhat={}",
                    button, id, g_confirmInput.freshEdge,
                    g_confirmInput.freshWhat.empty() ? "-" : g_confirmInput.freshWhat), true);
    if (id.empty()) return;
    if (button != 0) {
        g_pendingChoice.clear();
        Snapshot("confirmation cancelled, nothing consumed");
        return;
    }
    if (!g_confirmInput.freshEdge) {
        // Queued/late input (or click-through) reached Ok with no
        // separate deliberate press after opening. Veto: consume
        // nothing, denounce, reopen the same confirmation.
        Log(std::format("[DAF Writer] WARNING: confirmation accept for {} VETOED, "
                        "no fresh input edge after opening (queued/late input?); "
                        "nothing consumed, reopening confirmation", id), true);
        Snapshot("confirmation accept vetoed, nothing consumed");
        g_pendingChoice.clear();
        if (auto* task = SKSE::GetTaskInterface())
            task->AddTask([id]() {
                if (auto* task2 = SKSE::GetTaskInterface())
                    task2->AddTask([id]() {
                        if (g_pendingChoice.empty()) ShowConfirmation(id, true);
                    });
            });
        return;
    }
    g_pendingChoice.clear();
    ApplyChoice(id);
}
void ShowConfirmation(const std::string& id, bool reopened) {
    Attribute* a = FindAttr(id);
    if (!a) { Log(std::format("[DAF Writer] WARNING: confirmation for unknown {}", id), true); return; }
    std::string body = FormatUIString("IncreaseConfirm", AttrDisplay(*a));
    g_pendingChoice = id;
    // Fresh-edge state for this opening: inputs held now or pressed in
    // the last 2s are tainted (they opened, or may be queued behind,
    // this box) and must be released after opening before a new press
    // of the same input counts as deliberate.
    auto now = std::chrono::steady_clock::now();
    // Veto reopen after a REAL press (sawPressAfterOpen): keep the
    // original openedAt and the releases seen since, or the 600 ms
    // too-soon window and the taint restart on every veto and a user
    // pressing E/clicking at a normal pace livelocks (each press lands
    // inside the fresh window, vetoes, reopens). The next deliberate
    // press then counts as fresh. A veto with NO press after open
    // (queued/late callback, double-enter, click-through) still gets
    // the full reset below, so those shapes keep being vetoed.
    bool preserve = reopened && g_confirmInput.sawPressAfterOpen;
    auto keptOpenedAt = g_confirmInput.openedAt;
    auto keptReleased = g_confirmInput.releasedAfterOpen;
    g_confirmInput.tainted.clear();
    g_confirmInput.releasedAfterOpen.clear();
    g_confirmInput.freshEdge = false;
    g_confirmInput.freshWhat.clear();
    g_confirmInput.sawPressAfterOpen = false;
    g_confirmInput.openedAt = preserve ? keptOpenedAt : now;
    if (preserve) g_confirmInput.releasedAfterOpen = keptReleased;
    for (auto& k : g_confirmInput.held) g_confirmInput.tainted.insert(k);
    if (!preserve)
        for (auto& [k, t] : g_confirmInput.lastDown)
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - t).count() < 2000)
                g_confirmInput.tainted.insert(k);
    bool ok = RE::MessageBoxMenu::Create(body.c_str(), &ConfirmButton, 0, 0, 10, "$OK", "$Cancel");
    std::string tainted;
    for (auto& k : g_confirmInput.tainted) tainted += (tainted.empty() ? "" : ",") + k;
    Log(std::format("[DAF Writer] confirmation shown '{}' ok={} reopened={} preservedOpen={} taintedInputs={} "
                    "(accept needs a fresh input edge after opening)",
                    body, ok, reopened, preserve, tainted.empty() ? "-" : tainted), true);
    if (!ok) g_pendingChoice.clear();
}

// Vanilla press sound: the SWF calls GameDelegate PlaySound("UIMenuOK"), which
// the C++ side resolves by editor ID. movie->Invoke("PlaySound") was measured
// ok=false (no such AS2 method on the movie); play the same descriptor
// natively instead.
void PlayUiSound(const char* editorID) {
    auto* mgr = RE::BSAudioManager::GetSingleton();
    if (!mgr) { Log("[DAF Writer] WARNING: no BSAudioManager for UI sound", true); return; }
    RE::BSSoundHandle handle;
    mgr->GetSoundHandleByName(handle, editorID, 0x1A);
    bool played = handle.IsValid() && handle.Play();
    Log(std::format("[DAF Writer] PlaySound {} valid={} played={}", editorID, handle.IsValid(), played), true);
}
// Esc on our replicated confirmation: the vanilla confirmation cancels on Esc,
// the replicated MessageBoxMenu did not (measured). Answer it as Cancel
// through the menu's own SelectOption so the callback path stays identical.
bool HandleEscConfirm() {
    if (g_pendingChoice.empty()) return false;
    auto* ui = RE::UI::GetSingleton();
    if (!ui || !ui->GetMenu<RE::MessageBoxMenu>()) return false;
    Log(std::format("[DAF Writer] Esc during confirmation for {} -> SelectOption(1) cancel", g_pendingChoice), true);
    RE::MessageBoxMenu::SelectOption(1);
    return true;
}
void ChooseAttr(const std::string& id) {
    auto perfT0 = std::chrono::steady_clock::now();
    struct PerfLog {
        std::chrono::steady_clock::time_point t0; std::string id;
        ~PerfLog() {
            double ms = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - t0).count();
            Log(std::format("[DAF Writer] perf choose {} {:.1f}ms", id, ms), true);
        }
    } perfLog{perfT0, id};
    Attribute* a = FindAttr(id);
    if (!a) { Log(std::format("[DAF Writer] WARNING: press for unknown attribute {}", id), true); return; }
    if (!a->levelUpAppears) {
        Log(std::format("[DAF Writer] press {} ignored, levelUp.appears=false (hidden option)", id), true);
        return;
    }
    static std::chrono::steady_clock::time_point lastChoice{};
    auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - lastChoice).count() < 900) {
        Log(std::format("[DAF Writer] press {} ignored (anti click-through guard)", id), true);
        return;
    }
    if (!g_pendingChoice.empty()) {
        // Not armed: a press swallowed by the pending confirmation must
        // not start the anti-click-through window for the next choice.
        Log(std::format("[DAF Writer] press {} ignored, confirmation pending for {}", id, g_pendingChoice), true);
        return;
    }
    lastChoice = now;
    ResolveSlots();
    Snapshot("choice requested");
    ShowConfirmation(id, false);
}
void OnAddAttribute(const RE::FxDelegateArgs& args) {
    std::string id;
    if (args.GetArgCount() > 0) {
        const RE::GFxValue& v = args[0];
        if (v.IsString() && v.GetString()) id = v.GetString();
        else if (v.IsNumber()) {
            auto idx = static_cast<std::size_t>(v.GetNumber());
            if (idx < g_attrs.size()) id = g_attrs[idx].id;
        }
    }
    Log(std::format("[DAF Writer] GameDelegate addAttribute argCount={} id='{}'", args.GetArgCount(), id), true);
    if (!id.empty()) ChooseAttr(id);
}
// Stable press slots so GFx userData survives JSON reloads/reordering.
std::vector<std::string> g_pressSlotIds;
std::uintptr_t PressSlot(const std::string& id) {
    for (std::size_t i = 0; i < g_pressSlotIds.size(); ++i)
        if (g_pressSlotIds[i] == id) return i + 1;
    g_pressSlotIds.push_back(id);
    return g_pressSlotIds.size();
}
extern std::vector<std::string> g_focusIds;
extern int g_focusedIdx;
struct PressHandler : RE::GFxFunctionHandler {
    void Call(Params& params) override {
        auto slot = reinterpret_cast<std::uintptr_t>(params.userData);
        std::string id = (slot >= 1 && slot <= g_pressSlotIds.size()) ? g_pressSlotIds[slot - 1] : "";
        Log(std::format("[DAF Writer] GFx press listener fired id='{}' argCount={}", id, params.argCount), true);
        PlayUiSound("UIMenuOK");  // same descriptor the vanilla SWF requests
        // A mouse press is also a focus move: keep the tracked index on
        // the pressed clone so a following Enter/Space/E chooses the
        // same option the user just clicked, not the stale keyboard one.
        for (int i = 0; i < static_cast<int>(g_focusIds.size()); ++i)
            if (g_focusIds[i] == id) { g_focusedIdx = i; break; }
        if (!id.empty()) ChooseAttr(id);
    }
};
// Crash-fechamento 17 Dec 2026: GFxFunctionHandler/FxDelegateHandler are
// GRefCountBase objects and CreateFunction/RegisterHandler take ownership
// of the initial reference: when the movie/delegate dies, Release() drops
// it to zero and GFx deletes the handler through its own heap allocator.
// A static handler therefore gets freed into the Scaleform heap (and
// re-registered after that), corrupting GSysAllocPaged segment state.
// The corruption only surfaced at shutdown (SkyrimSE+10EA550/559,
// GSysAllocPaged::ShutdownHeapEngine 84559) when the Skill Tree Patch
// addon was also allocating in the StatsMenu GFx heap; without it the
// same sessions closed clean. Fix: heap-allocate a fresh, stateless
// handler per registration and let GFx own/delete it. Never static.
// Diagnostic only: proves in the log whether GFx hit/focus ever reaches a
// clone (rollOver = mouse hit, focusIn = FocusHandler accepted it). The
// vanilla buttons get the same events through playFocusSound; clones also
// keep that listener, this one only logs and never touches the choice.
std::vector<std::string> g_focusIds;
int g_focusedIdx = -1;
// Focus grid of the currently injected movie, in reading order. The input
// sink computes EVERY directional move itself (measured 15 Dec 01:04,
// N=6: native spatial CLIK focus took D from Vigor to Health and A from
// Teste2 to Mana, skipping the same-row clone, so Teste2/Teste3 were
// unreachable by D and Vigor unreachable by A). The computed target is
// asserted a few frames later, after the game consumed the same key
// spatially, so the native move never wins. Mouse rollOver schedules the
// same assert for the hovered button, so tracked index, focused member
// and visual arrows cannot desync (before, rollOver set the index and
// the per-frame cache readback reverted it to the old focused button).
std::vector<std::string> g_focusNames;
int g_focusRows = 0, g_focusCols = 0;
std::string g_pendingFocusName;
std::string g_pendingFocusWhy;
int g_pendingFocusDelay = 0;
// Single-selection enforcement : two buttons
// showed selection arrows at once (Health+Vigor, Mana+Test1) and keyboard
// moves flickered to the other row before returning. Causes: mouse hover
// puts a vanilla button in "over" without moving tracked focus (vanilla
// buttons have no hover listener here, by the crash-fechamento rule), the
// native spatial CLIK move lands on a diagonal/other-row button, and the
// sink assert waited 3 frames. Fix in LevelUpFrameTick: assert on the
// first tick, track real mouse movement over the grid (hover becomes the
// tracked selection, stationary mouse never steals keyboard focus), and
// enforce exactly one focused/over button per frame before render.
double g_lastMouseX = -99999.0, g_lastMouseY = -99999.0;
int g_enforceTarget = -1, g_enforceStreak = 0;
struct HoverHandler : RE::GFxFunctionHandler {
    void Call(Params& params) override {
        auto slot = reinterpret_cast<std::uintptr_t>(params.userData);
        std::string id = (slot >= 1 && slot <= g_pressSlotIds.size()) ? g_pressSlotIds[slot - 1] : "";
        std::string ev = "?";
        if (params.argCount > 0 && params.args) {
            RE::GFxValue t;
            if (params.args[0].GetMember("type", &t) && t.IsString() && t.GetString()) ev = t.GetString();
        }
        Log(std::format("[DAF Writer] clone event {} id='{}'", ev, id), true);
        if (ev == "rollOver" || ev == "focusIn")
            for (int i = 0; i < static_cast<int>(g_focusIds.size()); ++i)
                if (g_focusIds[i] == id) {
                    // While a sink-computed move is pending, a focusIn for
                    // any other button is the native spatial side effect
                    // of that same keypress; it must not steal the index
                    // back before the assert lands.
                    if (ev == "focusIn" && !g_pendingFocusName.empty() &&
                        i < static_cast<int>(g_focusNames.size()) &&
                        g_pendingFocusName != g_focusNames[i])
                        break;
                    g_focusedIdx = i;
                    if (ev == "rollOver" && g_pendingChoice.empty() &&
                        i < static_cast<int>(g_focusNames.size())) {
                        g_pendingFocusName = g_focusNames[i];
                        g_pendingFocusWhy = "mouse rollOver asserts focus";
                        g_pendingFocusDelay = 1;
                    }
                    break;
                }
    }
};
// (HoverHandler: heap-allocated per registration, see PressHandler note.)

bool ChildOf(const RE::GFxValue& v, const char* name, RE::GFxValue& out) {
    return v.GetMember(name, &out) && (out.IsDisplayObject() || out.IsObject()) && !out.IsUndefined();
}
double MemberNumW(const RE::GFxValue& v, const char* name, double fallback = 0.0) {
    RE::GFxValue m;
    if (v.GetMember(name, &m) && m.IsNumber()) return m.GetNumber();
    return fallback;
}

// ---- Growing level-up window (second cut) ---------------------------------
// Measured geometry of the live levelupmenu.swf (SkyUI/vanilla, parsed
// offline from the BSA; runtime values are re-measured and logged below):
//   LevelUpMenu_mc at stage (640,423); unnamed background clip at depth 1,
//   _x=-213.9 _y=-152.3, shape bounds 0.6..428.45 x 0.25..153.65, so the
//   frame spans mc x[-213.3,214.6] y[-152.1,1.4] (428x153).
//   ItemTextField _x=-203.5 _y=-111.5, 411x46; divider inside the frame
//   shape at shape y~73 (mc y~-79).
//   Buttons _y=-65.5; textField widths Health 87 / Magicka 112 / Stamina
//   110. The selection arrows (over state, shape 106.2..227.5 x 27..41.6
//   placed at button x-120.5/-105.8/-108) span 121.4 px around the label:
//   clone (HealthButton) arrows sit at button _x[-14.4,107.0]. With the old
//   spacing 108 the last clone's right arrow reached mc x=225.9, outside
//   the frame right edge 214.6 - the reported bug.
// Layout is parametric in the option count: rows = ceil(n/4), cols =
// ceil(n/rows) (3:1x3, 4:1x4, 5:2 rows 3+2, 6:3+3, 8:4+4, 10:4+4+2).
// The frame grows sideways to fit the widest row (background clip scaled in
// _width, title widened/recentred) and downwards by one row pitch per extra
// row: the original background keeps its height (so the divider and title
// stay put) and masked duplicates of it supply the extended side borders
// and the new bottom border, with a drawn fill rect behind the extra rows.
// If the mask/draw route fails in GFx, fall back to scaling the background
// height and shifting title/rows with the scaled divider.
std::string MemberStr(const RE::GFxValue& v, const char* name) {
    RE::GFxValue m;
    if (v.GetMember(name, &m) && m.IsString() && m.GetString()) return m.GetString();
    return "";
}
bool InvokeNum(RE::GFxValue& v, const char* method, double& out) {
    RE::GFxValue r;
    if (v.Invoke(method, &r) && r.IsNumber()) { out = r.GetNumber(); return true; }
    return false;
}
std::string BoundsStr(RE::GFxValue& v, RE::GFxValue& space) {
    RE::GFxValue r;
    std::array<RE::GFxValue, 1> args{space};
    if (v.Invoke("getBounds", &r, args.data(), 1) && r.IsObject())
        return std::format("[{:.1f},{:.1f}..{:.1f},{:.1f}]", MemberNumW(r, "xMin"), MemberNumW(r, "yMin"),
                           MemberNumW(r, "xMax"), MemberNumW(r, "yMax"));
    return "[getBounds failed]";
}
bool DrawRect(RE::GFxValue& mc, const char* name, double depth, double x, double y, double w, double h,
              double color, double alpha, RE::GFxValue& out) {
    std::array<RE::GFxValue, 2> ca{RE::GFxValue(name), RE::GFxValue(depth)};
    if (!mc.Invoke("createEmptyMovieClip", &out, ca.data(), 2)) return false;
    if (!out.IsDisplayObject() && !out.IsObject()) return false;
    std::array<RE::GFxValue, 2> fa{RE::GFxValue(color), RE::GFxValue(alpha)};
    bool ok = out.Invoke("beginFill", nullptr, fa.data(), 2);
    auto pt = [&](const char* m, double px, double py) {
        std::array<RE::GFxValue, 2> a{RE::GFxValue(px), RE::GFxValue(py)};
        ok = out.Invoke(m, nullptr, a.data(), 2) && ok;
    };
    pt("moveTo", x, y); pt("lineTo", x + w, y); pt("lineTo", x + w, y + h);
    pt("lineTo", x, y + h); pt("lineTo", x, y);
    ok = out.Invoke("endFill") && ok;
    return ok;
}
bool DrawMultiRect(RE::GFxValue& mc, const char* name, double depth,
                   const std::vector<std::array<double, 4>>& rects, double color, double alpha,
                   RE::GFxValue& out) {
    std::array<RE::GFxValue, 2> ca{RE::GFxValue(name), RE::GFxValue(depth)};
    if (!mc.Invoke("createEmptyMovieClip", &out, ca.data(), 2)) return false;
    if (!out.IsDisplayObject() && !out.IsObject()) return false;
    std::array<RE::GFxValue, 2> fa{RE::GFxValue(color), RE::GFxValue(alpha)};
    bool ok = out.Invoke("beginFill", nullptr, fa.data(), 2);
    for (auto& r : rects) {
        if (r[2] <= 0 || r[3] <= 0) continue;
        auto pt = [&](const char* m, double px, double py) {
            std::array<RE::GFxValue, 2> a{RE::GFxValue(px), RE::GFxValue(py)};
            ok = out.Invoke(m, nullptr, a.data(), 2) && ok;
        };
        pt("moveTo", r[0], r[1]); pt("lineTo", r[0] + r[2], r[1]);
        pt("lineTo", r[0] + r[2], r[1] + r[3]); pt("lineTo", r[0], r[1] + r[3]);
        pt("lineTo", r[0], r[1]);
    }
    ok = out.Invoke("endFill") && ok;
    return ok;
}
// Frame-extension clips must never take mouse or focus: they sit below the
// buttons in depth and additionally declare themselves non-interactive, so
// GFx hit testing falls through to the button cell above them.
void MakeMouseTransparent(RE::GFxValue& clip) {
    clip.SetMember("enabled", RE::GFxValue(false));
    clip.SetMember("mouseEnabled", RE::GFxValue(false));
    clip.SetMember("useHandCursor", RE::GFxValue(false));
    clip.SetMember("tabEnabled", RE::GFxValue(false));
    clip.SetMember("focusEnabled", RE::GFxValue(false));
}
std::string MemberType(const RE::GFxValue& v, const char* name) {
    RE::GFxValue m;
    if (!v.GetMember(name, &m)) return "absent";
    if (m.IsUndefined()) return "undefined";
    if (m.IsNull()) return "null";
    if (m.IsBool()) return m.GetBool() ? "bool1" : "bool0";
    if (m.IsNumber()) return std::format("num{:.0f}", m.GetNumber());
    if (m.IsString()) return std::string("str'") + (m.GetString() ? m.GetString() : "") + "'";
    if (m.IsDisplayObject()) return "display";
    if (m.IsObject()) return "object";
    return "other";
}
double DepthOf(RE::GFxValue& v) {
    double d = -99999;
    InvokeNum(v, "getDepth", d);
    return d;
}
// Explicit cell-sized hit area. The authored button sprite has no
// background shape in the up state, only the textField, so GFx hit testing
// has almost nothing to land on; an alpha-0 rect the size of the grid cell
// (arrows included, neighbours excluded) makes the whole cell clickable
// exactly like a native menu row. Alpha 0 still hit-tests in AS2/GFx,
// _visible=false would not, so the rect stays visible with alpha 0.
bool EnsureHitArea(RE::GFxValue& btn, double cellW, double rowPitch) {
    RE::GFxValue tf;
    double cx = MemberNumW(btn, "_width") / 2.0, cy = 22.5;
    if (ChildOf(btn, "textField", tf)) {
        cx = MemberNumW(tf, "_x") + MemberNumW(tf, "_width") / 2.0;
        double th = MemberNumW(tf, "_height");
        if (th > 4) cy = MemberNumW(tf, "_y") + th / 2.0;
    }
    double w = std::max(40.0, cellW - 8.0), h = std::max(24.0, rowPitch - 4.0);
    RE::GFxValue hit;
    bool ok = DrawRect(btn, "DAFHit", 100, cx - w / 2.0, cy - h / 2.0, w, h, 0.0, 1.0, hit);
    if (ok) {
        hit.SetMember("_visible", RE::GFxValue(true));
        hit.SetMember("mouseEnabled", RE::GFxValue(false));
        hit.SetMember("enabled", RE::GFxValue(false));
        ok = btn.SetMember("hitArea", hit);
    }
    return ok;
}

// Mouse fix (): the artificial hitArea killed GFx mouse
// hit on every button that had one (all buttons at 11:46, clones only
// after the partial fix, clone clicked fine with no hitArea in fases
// 2-3). AS2 hitArea replaces the natural hit shape with the assigned
// clip; our alpha-0 drawn rect never hit-tests in this GFx, so the
// button goes mouse-dead while keyboard focus still works. Clearing
// it restores the authored textField hit area that was proven.
bool ClearHitArea(RE::GFxValue& btn) {
    RE::GFxValue hit;
    if (ChildOf(btn, "DAFHit", hit)) hit.Invoke("removeMovieClip");
    btn.SetMember("hitArea", RE::GFxValue(nullptr));
    return MemberType(btn, "hitArea") != "display";
}
// Diagnostic only, deferred tick: proves whether GFx hit geometry
// reaches the button centre and whether CLIK handlers exist, so a
// missing rollOver log separates geometry from handler dispatch.
void ProbeMouseHit(RE::GFxValue& mc, RE::GFxValue& btn, const std::string& name) {
    RE::GFxValue tf;
    double cx = MemberNumW(btn, "_width") / 2.0, cy = 22.5;
    if (ChildOf(btn, "textField", tf)) {
        cx = MemberNumW(tf, "_x") + MemberNumW(tf, "_width") / 2.0;
        double th = MemberNumW(tf, "_height");
        if (th > 4) cy = MemberNumW(tf, "_y") + th / 2.0;
    }
    double sx = MemberNumW(mc, "_x") + MemberNumW(btn, "_x") + cx;
    double sy = MemberNumW(mc, "_y") + MemberNumW(btn, "_y") + cy;
    auto hitTest = [&](bool shape) {
        std::array<RE::GFxValue, 3> a{RE::GFxValue(sx), RE::GFxValue(sy), RE::GFxValue(shape)};
        RE::GFxValue r;
        if (btn.Invoke("hitTest", &r, a.data(), 3) && r.IsBool()) return r.GetBool() ? "1" : "0";
        return "?";
    };
    Log(std::format("[DAF Writer] mouse probe {} centre stage=({:.1f},{:.1f}) hitTestShape={} hitTestBounds={} "
                    "onPress={} onRollOver={} hitArea={} depth={:.0f} enabled={} mouseEnabled={} "
                    "tabEnabled={} focusEnabled={}",
                    name, sx, sy, hitTest(true), hitTest(false), MemberType(btn, "onPress"),
                    MemberType(btn, "onRollOver"), MemberType(btn, "hitArea"), DepthOf(btn),
                    MemberType(btn, "enabled"), MemberType(btn, "mouseEnabled"),
                    MemberType(btn, "tabEnabled"), MemberType(btn, "focusEnabled")), true);
}

std::uintptr_t g_focusMovie = 0;
double g_cellW = 136.0, g_rowPitch = 48.0;
bool SetFocusButton(RE::LevelUpMenu* menu, const std::string& name, const char* reason) {
    if (!menu || !menu->uiMovie) return false;
    RE::GFxValue root, mc, btn;
    if (!menu->uiMovie->GetVariable(&root, "_root") || !ChildOf(root, "LevelUpMenu_mc", mc) ||
        !ChildOf(mc, name.c_str(), btn)) {
        Log(std::format("[DAF Writer] setFocus {} ({}) WARNING: button not found", name, reason), true);
        return false;
    }
    bool viaHandler = false, viaSelection = false;
    // Authoritative CLIK route: gfx.managers.FocusHandler.setFocus updates
    // the current-focus record and dispatches focusIn/focusOut, which is
    // what makes Enter (handleInput on the focused button) and the focus
    // sound behave exactly as on a vanilla button.
    for (const char* path : {"gfx.managers.FocusHandler", "_global.gfx.managers.FocusHandler"}) {
        RE::GFxValue cls, inst;
        if (!menu->uiMovie->GetVariable(&cls, path)) continue;
        if (!(cls.IsObject() || cls.IsDisplayObject())) continue;
        if (!cls.Invoke("getInstance", &inst)) continue;
        if (!(inst.IsObject() || inst.IsDisplayObject())) continue;
        std::array<RE::GFxValue, 2> args{btn, RE::GFxValue(0.0)};
        RE::GFxValue res;
        viaHandler = inst.Invoke("setFocus", &res, args.data(), 2);
        Log(std::format("[DAF Writer] setFocus {} ({}) FocusHandler via {} ok={}", name, reason, path,
                        viaHandler), true);
        if (viaHandler) break;
    }
    if (!viaHandler) {
        RE::GFxValue sel;
        if (menu->uiMovie->GetVariable(&sel, "Selection") &&
            (sel.IsObject() || sel.IsDisplayObject())) {
            std::array<RE::GFxValue, 1> args{btn};
            RE::GFxValue res;
            viaSelection = sel.Invoke("setFocus", &res, args.data(), 1);
        }
        Log(std::format("[DAF Writer] setFocus {} ({}) Selection.setFocus ok={}", name, reason,
                        viaSelection), true);
    }
    if (!viaHandler && !viaSelection) {
        // Last resort: CLIK visual state only. Logged as such; Enter may not
        // follow, which the proof must then show instead of hiding it.
        btn.SetMember("focused", RE::GFxValue(true));
        std::array<RE::GFxValue, 1> st{RE::GFxValue("over")};
        btn.Invoke("setState", nullptr, st.data(), 1);
        Log(std::format("[DAF Writer] setFocus {} ({}) WARNING: no FocusHandler/Selection, visual state only",
                        name, reason), true);
    }
    // Visual/focused state on every button: Selection.setFocus alone did
    // not move the CLIK visual (measured 11:40, arrows stayed on Health
    // while readback said Mana focused), so assert it directly.
    for (int i = 0; i < static_cast<int>(g_focusNames.size()); ++i) {
        RE::GFxValue b;
        if (!ChildOf(mc, g_focusNames[i].c_str(), b)) continue;
        bool on = g_focusNames[i] == name;
        b.SetMember("focused", RE::GFxValue(on));
        std::array<RE::GFxValue, 1> st{RE::GFxValue(on ? "over" : "up")};
        b.Invoke("setState", nullptr, st.data(), 1);
        if (on) g_focusedIdx = i;
    }
    Log(std::format("[DAF Writer] setFocus {} ({}) readback focused={} handler={} selection={} idx={}", name,
                    reason, MemberType(btn, "focused"), viaHandler, viaSelection, g_focusedIdx), true);
    return true;
}
std::uintptr_t g_injectedMovie = 0;
std::set<std::string> g_listenerDone;
// Per-clone listener token written onto the clone itself. A reopened
// menu can reuse the exact movie address (freshMovie false) with brand
// new clones; keying "listener attached" by clone name alone then left
// the new clones with no press listener at all (dead click). The token
// lives on the display object, so a fresh clone never carries it.
std::map<std::string, double> g_listenerToken;
double g_nextListenerToken = 1.0;
std::string g_injectedSignature;  // config the current movie was injected with
void EnsureLevelUpInjection(RE::LevelUpMenu* menu) {
    if (!menu || !menu->uiMovie) return;
    RE::GFxValue root;
    if (!menu->uiMovie->GetVariable(&root, "_root")) return;
    RE::GFxValue mc;
    if (!ChildOf(root, "LevelUpMenu_mc", mc)) return;
    auto moviePtr = reinterpret_cast<std::uintptr_t>(menu->uiMovie.get());
    bool freshMovie = moviePtr != g_injectedMovie;
    if (freshMovie) {
        g_injectedMovie = moviePtr;
        g_listenerDone.clear();
        g_listenerToken.clear();
        g_injectedSignature.clear();
    }
    // What this injection depends on; a config change (appears toggled,
    // rename) re-runs the injection once instead of leaving a stale clone
    // visible in an already-open menu.
    std::string injectSignature;
    for (auto& a : g_attrs)
        injectSignature += std::format("{}:{}:{}:{};", a.id, a.kind, a.levelUpAppears,
                                       a.displayName.value_or(""));
    if (!freshMovie && injectSignature == g_injectedSignature) {
        // AdvanceMovie calls this every frame; re-setting label/position each
        // frame resets CLIK button state and breaks press/focus (measured
        // 13:08: clicks stopped firing after the vptr Advance hook went live).
        // But clones merely existing is not enough: on a queue reopen the
        // SWF can re-show the vanilla Magicka/Health/Stamina buttons for a
        // frame before the swap . Verify the hidden
        // vanilla buttons are still hidden and the clones still visible;
        // any mismatch falls through and re-runs the injection this frame,
        // before AdvanceMovie renders it.
        bool anyVisibleEarly = false;
        for (std::int32_t av : {24, 25, 26}) {
            bool visible = true;
            for (auto& a : g_attrs)
                if (a.kind == "vanilla" && a.vanillaIndex == av) visible = a.levelUpAppears;
            anyVisibleEarly = anyVisibleEarly || visible;
        }
        for (auto& a : g_attrs) if (a.kind == "avg" && a.levelUpAppears) anyVisibleEarly = true;
        auto memberVisible = [](RE::GFxValue& v) {
            RE::GFxValue m;
            if (!v.GetMember("_visible", &m)) return true;
            if (m.IsBool()) return m.GetBool();
            if (m.IsNumber()) return m.GetNumber() != 0;
            return true;
        };
        bool allPresent = true;
        for (auto& a : g_attrs) {
            if (a.kind != "avg" || !a.levelUpAppears) continue;
            RE::GFxValue c;
            if (!ChildOf(mc, ("DAFButton_" + a.id).c_str(), c) || !memberVisible(c))
                allPresent = false;
        }
        if (allPresent && anyVisibleEarly) {
            const std::pair<const char*, std::int32_t> vanillaEarly[3] = {
                {"MagickaButton", 25}, {"HealthButton", 24}, {"StaminaButton", 26}};
            for (auto& [name, av] : vanillaEarly) {
                bool wantVisible = true;
                for (auto& a : g_attrs)
                    if (a.kind == "vanilla" && a.vanillaIndex == av)
                        wantVisible = a.levelUpAppears;
                RE::GFxValue btn;
                if (ChildOf(mc, name, btn) && memberVisible(btn) != wantVisible)
                    allPresent = false;
            }
        }
        if (allPresent) return;
        Log("[DAF Writer] levelup injection state drifted (vanilla re-shown or clone hidden), re-injecting before render", true);
    }
    g_injectedSignature = injectSignature;
    // levelUp.appears=false only hides/disables that option's button. It
    // never touches AdvanceLevel, the perk point or the pending-level
    // queue (ScheduleQueueCheck reopens the menu while CanLevelUp). The
    // one breaking case is every option hidden: the native menu cannot be
    // closed without a choice, so force the vanilla buttons back on.
    bool anyVisible = false;
    for (std::int32_t av : {24, 25, 26}) {
        bool visible = true;
        for (auto& a : g_attrs)
            if (a.kind == "vanilla" && a.vanillaIndex == av) visible = a.levelUpAppears;
        anyVisible = anyVisible || visible;
    }
    for (auto& a : g_attrs) if (a.kind == "avg" && a.levelUpAppears) anyVisible = true;
    if (!anyVisible)
        Log("[DAF Writer] WARNING: every level-up option hidden (appears=false), forcing vanilla buttons visible to avoid a stuck menu", true);

    struct Btn { RE::GFxValue v; std::string name; bool visible; std::string id; };
    std::vector<Btn> buttons;
    const std::pair<const char*, std::int32_t> vanilla[3] = {
        {"MagickaButton", 25}, {"HealthButton", 24}, {"StaminaButton", 26}};
    for (auto& [name, av] : vanilla) {
        RE::GFxValue btn;
        if (!ChildOf(mc, name, btn)) {
            if (freshMovie) Log(std::format("[DAF Writer] WARNING: {} not found in LevelUpMenu_mc", name), true);
            continue;
        }
        bool visible = true;
        for (auto& a : g_attrs) {
            if (a.kind == "vanilla" && a.vanillaIndex == av) {
                visible = a.levelUpAppears || !anyVisible;
                // Herdado label: leave the SWF label alone (localized
                // default). A rename removed mid-menu shows on next open.
                if (a.displayName) btn.SetMember("label", RE::GFxValue(a.displayName->c_str()));
            }
        }
        btn.SetMember("_visible", RE::GFxValue(visible));
        btn.SetMember("enabled", RE::GFxValue(visible));
        std::string vid;
        for (auto& a : g_attrs) if (a.kind == "vanilla" && a.vanillaIndex == av) vid = a.id;
        buttons.push_back({btn, name, visible, vid});
    }
    // Reference vanilla button for focus-property parity with the clones.
    RE::GFxValue healthBtn;
    ChildOf(mc, "HealthButton", healthBtn);
    for (auto& a : g_attrs) {
        if (a.kind != "avg" || a.levelUpAppears) continue;
        RE::GFxValue stale;
        if (ChildOf(mc, ("DAFButton_" + a.id).c_str(), stale)) {
            stale.SetMember("_visible", RE::GFxValue(false));
            stale.SetMember("enabled", RE::GFxValue(false));
            Log(std::format("[DAF Writer] clone DAFButton_{} hidden (levelUp.appears=false)", a.id), true);
        }
    }
    int cloneIdx = 0;
    for (auto& a : g_attrs) {
        if (a.kind != "avg" || !a.levelUpAppears) continue;
        std::string cloneName = "DAFButton_" + a.id;
        RE::GFxValue clone;
        if (!ChildOf(mc, cloneName.c_str(), clone)) {
            // attachMovie is the proven mouse route (fases 2-3: clone
            // clicked, press fired, gain exact). duplicateMovieClip does
            // not copy addEventListener listeners and does not guarantee
            // CLIK configUI ran, so it is not used for the button clone.
            double depth = 100.0 + 4.0 * cloneIdx;  // fases 2-3 proven mouse depth
            bool ok = mc.AttachMovie(&clone, "HealthButton", cloneName.c_str(),
                                     static_cast<std::int32_t>(depth), nullptr);
            if (!ChildOf(mc, cloneName.c_str(), clone))
                Log(std::format("[DAF Writer] WARNING: attachMovie HealthButton -> {} depth={:.0f} ok={} not in tree",
                                cloneName, depth, ok), true);
            else
                Log(std::format("[DAF Writer] attachMovie HealthButton -> {} depth={:.0f} ok={} present=1",
                                cloneName, depth, ok), true);
            if (!clone.IsDisplayObject() && !clone.IsObject()) continue;
        }
        ++cloneIdx;
        clone.SetMember("label", RE::GFxValue(AttrDisplay(a).c_str()));
        clone.SetMember("_visible", RE::GFxValue(true));
        clone.SetMember("enabled", RE::GFxValue(true));
        // Copy every focus-related scalar from the vanilla button instead of
        // guessing values (tabIndex was 10 while vanilla is unset/-1).
        for (const char* prop : {"focusable", "focusEnabled", "tabEnabled", "tabIndex", "disableFocus",
                                 "mouseEnabled", "useHandCursor", "focusGroup", "group", "toggle",
                                 "selected", "autoSize", "disableConstraints"}) {
            RE::GFxValue v;
            if ((healthBtn.IsDisplayObject() || healthBtn.IsObject()) && healthBtn.GetMember(prop, &v) &&
                (v.IsBool() || v.IsNumber() || v.IsString()))
                clone.SetMember(prop, v);
        }
        // Explicit, not only copied: the focusEnabled setter is what
        // registers a CLIK component with gfx.managers.FocusHandler once
        // initialized, and tabEnabled/disableFocus/mouseEnabled gate the
        // spatial findFocus and the mouse handlers. Re-asserted once more
        // after init in the deferred tick, in case this ran pre-configUI.
        clone.SetMember("focusEnabled", RE::GFxValue(true));
        clone.SetMember("tabEnabled", RE::GFxValue(true));
        clone.SetMember("disableFocus", RE::GFxValue(false));
        clone.SetMember("mouseEnabled", RE::GFxValue(true));
        clone.SetMember("useHandCursor", RE::GFxValue(true));
        double cloneToken = MemberNumW(clone, "dafListenerToken", 0.0);
        auto tokenIt = g_listenerToken.find(cloneName);
        bool listenerAttached = tokenIt != g_listenerToken.end() &&
                                cloneToken == tokenIt->second && cloneToken != 0.0;
        if (!listenerAttached) {
            std::string method = "dafPress_" + a.id;
            RE::GFxValue fn;
            menu->uiMovie->CreateFunction(&fn, new PressHandler(),
                                          reinterpret_cast<void*>(PressSlot(a.id)));
            mc.SetMember(method.c_str(), fn);
            auto listen = [&](const char* ev, RE::GFxValue& scope, const char* meth) {
                std::array<RE::GFxValue, 3> args{RE::GFxValue(ev), scope, RE::GFxValue(meth)};
                RE::GFxValue res;
                return clone.Invoke("addEventListener", &res, args.data(), 3);
            };
            bool ok = listen("press", mc, method.c_str());
            // Same focus sound wiring InitExtensions gives the vanilla buttons.
            bool okRoll = listen("rollOver", mc, "playFocusSound");
            bool okFocus = listen("focusOut", mc, "playFocusSound");
            // Diagnostic hover/focusIn log (see HoverHandler).
            std::string hoverMethod = "dafHover_" + a.id;
            RE::GFxValue hfn;
            menu->uiMovie->CreateFunction(&hfn, new HoverHandler(),
                                          reinterpret_cast<void*>(PressSlot(a.id)));
            mc.SetMember(hoverMethod.c_str(), hfn);
            bool okHover = listen("rollOver", mc, hoverMethod.c_str());
            bool okFocusIn = listen("focusIn", mc, hoverMethod.c_str());
            // No direct onPress/onRollOver: assigning them replaces the
            // CLIK handlers configUI installed (handleMousePress/
            // handleMouseRollOver) and kills over state, sound and the
            // press/rollOver events. Mouse route is the authored button
            // hit shape plus addEventListener, as proven in fases 2-3.
            Log(std::format("[DAF Writer] clone {} label='{}' listeners press={} rollOver={} focusOut={} hoverLog={} focusInLog={} directOnPress=0 mouseEnabled={} hitArea={}",
                            cloneName, AttrDisplay(a), ok, okRoll, okFocus, okHover, okFocusIn,
                            MemberType(clone, "mouseEnabled"), MemberType(clone, "hitArea")), true);
            if (ok) {
                g_listenerDone.insert(cloneName);
                double token = g_nextListenerToken++;
                clone.SetMember("dafListenerToken", RE::GFxValue(token));
                g_listenerToken[cloneName] = token;
                Log(std::format("[DAF Writer] clone {} press listener attached token={:.0f} (fresh clone)", cloneName, token), true);
            }
        }
        buttons.push_back({clone, cloneName, true, a.id});
    }
    // ---- Growing-window layout (parametric, see geometry note above) ----
    std::vector<Btn*> vis;
    for (auto& b : buttons) if (b.visible) vis.push_back(&b);
    if (!vis.empty()) {
        const int n = static_cast<int>(vis.size());
        const int rows = (n + 3) / 4;
        const int cols = (n + rows - 1) / rows;
        // Measure the live frame/title/buttons before touching anything.
        RE::GFxValue bg, title;
        bool haveBg = false;
        if (!haveBg) {
            // Measured 13 Dec: getInstanceAtDepth fails in this GFx movie
            // (layout ran with zeroed geometry, buttons below the frame).
            // Enumerate the mc children and pick the frame clip by shape:
            // a wide, short display object that is not a button/title.
            std::string kids;
            mc.VisitMembers([&](const char* name, const RE::GFxValue& val) {
                if (!val.IsDisplayObject() && !val.IsObject()) return;
                RE::GFxValue v = val;
                double dep = -999; InvokeNum(v, "getDepth", dep);
                double cw = MemberNumW(v, "_width"), ch = MemberNumW(v, "_height");
                kids += std::format(" {}(d={:.0f} x={:.0f} y={:.0f} w={:.0f} h={:.0f})", name ? name : "?",
                                    dep, MemberNumW(v, "_x"), MemberNumW(v, "_y"), cw, ch);
                std::string nm = name ? name : "";
                if (!haveBg && nm.find("Button") == std::string::npos && nm != "ItemTextField" &&
                    nm.rfind("DAF", 0) != 0 &&
                    cw > 300 && cw < 700 && ch > 80 && ch < 300) {
                    bg = val; haveBg = true;
                }
            });
            if (freshMovie)
                Log(std::format("[DAF Writer] levelup mc children:{} bgFound={}", kids, haveBg), true);
        }
        bool haveTitle = ChildOf(mc, "ItemTextField", title);
        struct Orig { std::uintptr_t movie = 0; double bgX, bgY, bgW, bgH, titleX, titleY, titleW, btnY; };
        static Orig orig;
        if (orig.movie != moviePtr) {
            if (!haveBg) {
                // No frame clip reachable: vanilla geometry constants (SWF
                // measured) so title/buttons still land inside the frame;
                // the frame itself cannot grow, which is logged.
                orig = {moviePtr, -213.9, -152.3, 427.9, 153.4, -203.5, -111.5, 411.0, -65.5};
                Log("[DAF Writer] WARNING: frame clip not found, vanilla geometry constants, frame will not grow", true);
            } else {
            orig = {moviePtr, MemberNumW(bg, "_x"), MemberNumW(bg, "_y"), MemberNumW(bg, "_width"),
                    MemberNumW(bg, "_height"), haveTitle ? MemberNumW(title, "_x") : -203.5,
                    haveTitle ? MemberNumW(title, "_y") : -111.5,
                    haveTitle ? MemberNumW(title, "_width") : 411.0,
                    MemberNumW(vis[0]->v, "_y", -65.5)};
            if (orig.bgW < 200 || orig.bgH < 80) {  // unexpected surface: vanilla constants
                Log(std::format("[DAF Writer] WARNING: bg measured {:.1f}x{:.1f} at ({:.1f},{:.1f}), using vanilla geometry",
                                orig.bgW, orig.bgH, orig.bgX, orig.bgY), true);
                orig.bgX = -213.9; orig.bgY = -152.3; orig.bgW = 427.9; orig.bgH = 153.4;
            }
            Log(std::format("[DAF Writer] levelup geometry measured: bg name='{}' x={:.1f} y={:.1f} w={:.1f} h={:.1f} bounds={} "
                            "title x={:.1f} y={:.1f} w={:.1f} btnY={:.1f} mc x={:.1f} y={:.1f}",
                            MemberStr(bg, "_name"), orig.bgX, orig.bgY, orig.bgW, orig.bgH, BoundsStr(bg, mc),
                            orig.titleX, orig.titleY, orig.titleW, orig.btnY,
                            MemberNumW(mc, "_x"), MemberNumW(mc, "_y")), true);
            }
            // Guard absurd reads (zeroed _y seen when geometry was poisoned).
            if (orig.titleY == 0) orig.titleY = -111.5;
            if (orig.btnY == 0) orig.btnY = -65.5;
            if (orig.titleW < 100) orig.titleW = 411.0;
        }
        const double frameCentreX = orig.bgX + orig.bgW / 2.0;
        const double rowPitch = 48.0;
        double maxBtnW = 0;
        for (auto* b : vis) maxBtnW = std::max(maxBtnW, MemberNumW(b->v, "_width"));
        // Cell must clear the 121.4px selection-arrow span plus a gap.
        const double cellW = std::max({136.0, maxBtnW + 24.0});
        const double frameW = std::max(orig.bgW, cols * cellW + 36.0);
        const double extraH = (rows - 1) * rowPitch;
        const double frameLeft = frameCentreX - frameW / 2.0;
        const double frameRight = frameCentreX + frameW / 2.0;
        const double lift = extraH / 2.0;  // centre expansion: half up, half down, so the box does not cover the skill name behind it
        const double topY = orig.bgY - lift;
        const double origBottom = topY + orig.bgH;
        const double newBottom = origBottom + extraH;
        bool grewDown = rows == 1;
        if (haveBg) {
            bg.SetMember("_width", RE::GFxValue(frameW));
            bg.SetMember("_x", RE::GFxValue(frameLeft - 0.6));
            bg.SetMember("_y", RE::GFxValue(topY));
            bg.SetMember("_height", RE::GFxValue(orig.bgH));
            if (rows == 1) {
                // No extension needed; remove any left by a config change in
                // this same movie and unmask the original frame.
                for (const char* nm : {"DAFFrameExt", "DAFFrameExtMask", "DAFFrameOrigMask",
                                       "DAFFrameFill", "DAFFrameLeft", "DAFFrameRight",
                                       "DAFFrameBottom", "DAFFrameLeftMask", "DAFFrameRightMask",
                                       "DAFFrameBottomMask"}) {
                    RE::GFxValue stale;
                    if (ChildOf(mc, nm, stale)) stale.Invoke("removeMovieClip");
                }
                std::array<RE::GFxValue, 1> nullArg{RE::GFxValue(nullptr)};
                bg.Invoke("setMask", nullptr, nullArg.data(), 1);
            } else {
                // Single expanded frame, partitioned at cutY just above the
                // original bottom border/corners: the original background is
                // masked to everything above cutY (top corners, title area,
                // divider, upper side borders), one duplicate shifted down
                // by extraH is masked to everything below cutY (lower side
                // borders, fill, the only bottom border and bottom
                // corners). No original bottom line crosses the extra rows
                // and no corner is drawn twice. The duplicate's own divider
                // (shape y~73) is excluded from its mask whenever the shift
                // would bring it below cutY (rows>=3). Extension clips use
                // authored-depth gaps below every button (bg -16383, title
                // -16381, buttons -16380/-16376/-16372, clones 16+) and are
                // mouse/focus transparent, so they cannot eat the click or
                // the focus meant for a row-2 clone; the old positive-depth
                // fill/strips (2/4/6/8) sat above the vanilla buttons and
                // covered the row-2 click point.
                const double cutY = origBottom - 22.0;
                const double divY = topY + extraH + 73.0 * (orig.bgH / 153.4);
                RE::GFxValue ext;
                std::array<RE::GFxValue, 2> da{RE::GFxValue("DAFFrameExt"), RE::GFxValue(-16382.0)};
                bool okDup = bg.Invoke("duplicateMovieClip", &ext, da.data(), 2) &&
                             (ext.IsDisplayObject() || ext.IsObject());
                if (!okDup) okDup = ChildOf(mc, "DAFFrameExt", ext);
                if (okDup) {
                    ext.SetMember("_x", RE::GFxValue(frameLeft - 0.6));
                    ext.SetMember("_y", RE::GFxValue(topY + extraH));
                    // Escala herdada do fundo vivo, nao _width/_height: o duplicado
                    // ja nasce com a transformacao do fundo; re-setar tamanho faz o
                    // GFx recalcular a partir dos bounds e pode encolher o interior.
                    ext.SetMember("_xscale", RE::GFxValue(MemberNumW(bg, "_xscale", 100.0)));
                    ext.SetMember("_yscale", RE::GFxValue(MemberNumW(bg, "_yscale", 100.0)));
                    // Alpha 100 explicito: o interior do shape ja e ~0.60, igual ao
                    // de cima. _alpha menor so clareia a linha 2, nao fecha a banda.
                    ext.SetMember("_alpha", RE::GFxValue(60.0));
                    ext.SetMember("_visible", RE::GFxValue(true));
                    ext.SetMember("_alpha", RE::GFxValue(60.0));
                    MakeMouseTransparent(ext);
                }
                std::vector<std::array<double, 4>> extRects;
                double segTopEnd = std::min(newBottom + 4, divY - 3);
                if (segTopEnd > cutY)
                    extRects.push_back({frameLeft - 4, cutY, frameW + 8, segTopEnd - cutY});
                double segBotStart = std::max(cutY, divY + 3);
                if (newBottom + 4 > segBotStart)
                    extRects.push_back({frameLeft - 4, segBotStart, frameW + 8,
                                        newBottom + 4 - segBotStart});
                // Tiras laterais SO no vao do divisor, sem sobrepor os segmentos:
                // retangulo sobreposto no mesmo beginFill vira furo na mascara do
                // GFx e recortava as bordas laterais do duplicado (a banda). Em
                // rows==2 nao ha vao e a mascara e um retangulo unico.
                double gapY = std::max(cutY, segTopEnd);
                double gapEnd = std::min(newBottom + 4, segBotStart);
                if (gapEnd > gapY) {
                    extRects.push_back({frameLeft - 4, gapY, 18, gapEnd - gapY});
                    extRects.push_back({frameRight - 14, gapY, 18, gapEnd - gapY});
                }
                RE::GFxValue extMask, origMask;
                bool okExtMask = DrawMultiRect(mc, "DAFFrameExtMask", -16379, extRects, 16777215.0,
                                               100.0, extMask);
                if (okExtMask) MakeMouseTransparent(extMask);
                bool okOrigMask = DrawRect(mc, "DAFFrameOrigMask", -16378, frameLeft - 4,
                                           topY - 4, frameW + 8, cutY - (topY - 4),
                                           16777215.0, 100.0, origMask);
                if (okOrigMask) MakeMouseTransparent(origMask);
                bool okSetExt = false, okSetOrig = false;
                if (okDup && okExtMask) {
                    std::array<RE::GFxValue, 1> ma{extMask};
                    okSetExt = ext.Invoke("setMask", nullptr, ma.data(), 1);
                }
                if (okOrigMask) {
                    std::array<RE::GFxValue, 1> ma{origMask};
                    okSetOrig = bg.Invoke("setMask", nullptr, ma.data(), 1);
                }
                Log(std::format("[DAF Writer] frame ext cutY={:.1f} divY={:.1f} dup={}(d={:.0f}) extMask={}(d={:.0f}) origMask={}(d={:.0f}) setMaskExt={} setMaskOrig={}",
                                cutY, divY, okDup,
                                okDup ? DepthOf(ext) : -99999, okExtMask,
                                okExtMask ? DepthOf(extMask) : -99999, okOrigMask,
                                okOrigMask ? DepthOf(origMask) : -99999, okSetExt, okSetOrig), true);
                Log(std::format("[DAF Writer] frame ext bounds bg={} ext={} extMask={} "
                                "extAlpha={:.0f} extXscale={:.1f} bgXscale={:.1f} rects={}",
                                BoundsStr(bg, mc),
                                okDup ? BoundsStr(ext, mc) : std::string("none"),
                                okExtMask ? BoundsStr(extMask, mc) : std::string("none"),
                                okDup ? MemberNumW(ext, "_alpha", -1) : -1,
                                okDup ? MemberNumW(ext, "_xscale") : -1,
                                MemberNumW(bg, "_xscale"), extRects.size()), true);
                grewDown = okDup && okExtMask && okOrigMask && okSetExt && okSetOrig;
                if (!grewDown) {
                    // Fallback: stretch the whole frame; title/rows shift
                    // with the divider (shape y~73 of 153.65) below. Remove
                    // the half-built extension first so nothing duplicates.
                    for (const char* nm : {"DAFFrameExt", "DAFFrameExtMask", "DAFFrameOrigMask",
                                           "DAFFrameFill"}) {
                        RE::GFxValue stale;
                        if (ChildOf(mc, nm, stale)) stale.Invoke("removeMovieClip");
                    }
                    std::array<RE::GFxValue, 1> nullArg{RE::GFxValue(nullptr)};
                    bg.Invoke("setMask", nullptr, nullArg.data(), 1);
                    bg.SetMember("_height", RE::GFxValue(orig.bgH + extraH + 30));
                    Log("[DAF Writer] WARNING: masked frame extension failed, stretched background instead", true);
                }
            }
        }
        double titleY = orig.titleY - lift, row0Y = orig.btnY - lift;
        if (rows > 1 && !grewDown) {
            double scaleY = (orig.bgH + extraH + 30) / orig.bgH;
            double dividerY = topY + 73.0 * scaleY;
            titleY = dividerY - 32.0;
            row0Y = dividerY + 14.0;
        }
        if (haveTitle) {
            double tw = std::max(orig.titleW, frameW - 24.0);
            title.SetMember("_width", RE::GFxValue(tw));
            title.SetMember("_x", RE::GFxValue(frameCentreX - tw / 2.0 + 2.0));
            title.SetMember("_y", RE::GFxValue(titleY));
        }
        // Place buttons on the grid by visual (text) centre, rows centred.
        for (int i = 0; i < n; ++i) {
            int row = i / cols;
            int inRow = std::min(cols, n - row * cols);
            int col = i - row * cols;
            double cx = frameCentreX + (col - (inRow - 1) / 2.0) * cellW;
            RE::GFxValue tf;
            double textCentre = MemberNumW(vis[i]->v, "_width") / 2.0;
            if (ChildOf(vis[i]->v, "textField", tf))
                textCentre = MemberNumW(tf, "_x") + MemberNumW(tf, "_width") / 2.0;
            vis[i]->v.SetMember("_x", RE::GFxValue(cx - textCentre));
            vis[i]->v.SetMember("_y", RE::GFxValue(row0Y + row * rowPitch));
            // Reading-order tab index for the whole grid (vanilla all had
            // tabIndex 0, clones copied 0): Tab and any tab-order focus
            // walk now follow the visual grid, row 2 included.
            vis[i]->v.SetMember("tabIndex", RE::GFxValue(0.0));
            // No artificial hitArea on any button: it killed GFx mouse
            // hit on every button that had one (all at 11:46, clones only
            // after the partial fix; clone clicked fine with none in
            // fases 2-3). ClearHitArea also removes any DAFHit child.
            bool hitOk = ClearHitArea(vis[i]->v);  // mouse fix: no artificial hitArea
            if (freshMovie)
                Log(std::format("[DAF Writer] button {} cell centre x={:.1f} row={} col={} tabIndex={} hitArea={} onPress={} onRollOver={}",
                                vis[i]->name, cx, row, col, 0, hitOk,
                                MemberType(vis[i]->v, "onPress"),
                                MemberType(vis[i]->v, "onRollOver")), true);
        }
        g_focusNames.clear(); g_focusIds.clear();
        for (auto* b : vis) { g_focusNames.push_back(b->name); g_focusIds.push_back(b->id); }
        g_focusRows = rows;
        g_focusCols = cols;
        g_cellW = cellW;
        g_rowPitch = rowPitch;
        g_focusMovie = moviePtr;
        Log(std::format("[DAF Writer] levelup layout n={} rows={} cols={} cellW={:.1f} frame x[{:.1f},{:.1f}] "
                        "y[{:.1f},{:.1f}] grewDown={} row0Y={:.1f} lift={:.1f} newBottom={:.1f}",
                        n, rows, cols, cellW, frameLeft, frameRight, topY,
                        rows > 1 && !grewDown ? topY + orig.bgH + extraH + 30 : newBottom,
                        grewDown, row0Y, lift, newBottom), true);
        if (freshMovie) {
            std::string line = "[DAF Writer] levelup buttons:";
            for (auto* b : vis) {
                RE::GFxValue tf; std::string tfText;
                if (ChildOf(b->v, "textField", tf)) tfText = MemberStr(tf, "text");
                double dep = -999; InvokeNum(b->v, "getDepth", dep);
                auto prop = [&](const char* nm) {
                    RE::GFxValue m;
                    if (!b->v.GetMember(nm, &m)) return std::string("?");
                    if (m.IsBool()) return std::string(m.GetBool() ? "1" : "0");
                    if (m.IsNumber()) return std::format("{:.0f}", m.GetNumber());
                    if (m.IsString() && m.GetString()) return std::string(m.GetString());
                    return std::string("x");
                };
                line += std::format(" {} x={:.1f} y={:.1f} w={:.1f} bounds={} label='{}' text='{}' depth={:.0f} "
                                    "focused={} focusable={} focusEnabled={} tabEnabled={} tabIndex={} disableFocus={} enabled={} visible={};",
                                    b->name, MemberNumW(b->v, "_x"), MemberNumW(b->v, "_y"),
                                    MemberNumW(b->v, "_width"), BoundsStr(b->v, mc),
                                    MemberStr(b->v, "label"), tfText, dep,
                                    prop("focused"), prop("focusable"), prop("focusEnabled"),
                                    prop("tabEnabled"), prop("tabIndex"), prop("disableFocus"),
                                    prop("enabled"), prop("_visible"));
            }
            Log(line, true);
            if (haveBg)
                Log(std::format("[DAF Writer] frame after: bg x={:.1f} y={:.1f} w={:.1f} h={:.1f} bounds={} title bounds={}",
                                MemberNumW(bg, "_x"), MemberNumW(bg, "_y"), MemberNumW(bg, "_width"),
                                MemberNumW(bg, "_height"), BoundsStr(bg, mc),
                                haveTitle ? BoundsStr(title, mc) : std::string("none")), true);
        }
    }
}

// Runs from AdvanceMovie after injection. Two jobs: (1) once, a few frames
// after attachMovie, verify each clone actually initialized as a CLIK
// Button (onPress/onRollOver assigned by configUI, label applied to the
// textField, hitArea still ours) and self-heal only what is missing, since
// injection can run before the clone's onLoad/configUI; (2) keep the
// focused-button cache fresh for the input sink's edge-wrap decision.
std::uintptr_t g_tickMovie = 0;
int g_tickCount = 0;
std::uintptr_t g_deferredMovie = 0;
void LevelUpFrameTick(RE::LevelUpMenu* menu) {
    if (!menu || !menu->uiMovie || g_focusNames.empty()) return;
    auto moviePtr = reinterpret_cast<std::uintptr_t>(menu->uiMovie.get());
    if (moviePtr != g_focusMovie) return;
    if (moviePtr != g_tickMovie) { g_tickMovie = moviePtr; g_tickCount = 0; }
    ++g_tickCount;
    if (!g_pendingFocusName.empty() && --g_pendingFocusDelay <= 0) {
        std::string nm = g_pendingFocusName, why = g_pendingFocusWhy;
        g_pendingFocusName.clear();
        SetFocusButton(menu, nm, why.c_str());
    }
    RE::GFxValue root, mc;
    if (!menu->uiMovie->GetVariable(&root, "_root") || !ChildOf(root, "LevelUpMenu_mc", mc)) return;
    int focused = -1;
    for (int i = 0; i < static_cast<int>(g_focusNames.size()); ++i) {
        RE::GFxValue btn, f;
        if (focused < 0 && ChildOf(mc, g_focusNames[i].c_str(), btn) &&
            btn.GetMember("focused", &f) &&
            ((f.IsBool() && f.GetBool()) || (f.IsNumber() && f.GetNumber() != 0)))
            focused = i;
    }
    // Adopt the game's initial focus only. Later focused-flag changes are
    // the native spatial move or a hover side effect; adopting them is
    // what let tracked index, focused member and arrows desync into two
    // selections. The sink/mouse tracking below owns the index now.
    if (g_focusedIdx < 0 && focused >= 0 && g_pendingFocusName.empty()) {
        Log(std::format("[DAF Writer] focus cache initial -> {} ({})", focused,
                        g_focusNames[focused]), true);
        g_focusedIdx = focused;
    }
    if (g_tickCount >= 8 && g_pendingChoice.empty() && g_pendingFocusName.empty()) {
        // Mouse hover becomes the selection, but only on real movement:
        // a stationary cursor over another button must not steal the
        // keyboard focus back every frame.
        double mx = MemberNumW(root, "_xmouse", -99999.0);
        double my = MemberNumW(root, "_ymouse", -99999.0);
        if (mx > -90000.0 && my > -90000.0) {
            if (g_lastMouseX < -90000.0) {
                g_lastMouseX = mx; g_lastMouseY = my;
            } else if (std::fabs(mx - g_lastMouseX) + std::fabs(my - g_lastMouseY) >= 2.0) {
                g_lastMouseX = mx; g_lastMouseY = my;
                double lx = mx - MemberNumW(mc, "_x"), ly = my - MemberNumW(mc, "_y");
                int hovered = -1;
                for (int i = 0; i < static_cast<int>(g_focusNames.size()) && hovered < 0; ++i) {
                    RE::GFxValue btn, r;
                    std::array<RE::GFxValue, 1> ba{mc};
                    if (ChildOf(mc, g_focusNames[i].c_str(), btn) &&
                        btn.Invoke("getBounds", &r, ba.data(), 1) && r.IsObject() &&
                        lx >= MemberNumW(r, "xMin") && lx <= MemberNumW(r, "xMax") &&
                        ly >= MemberNumW(r, "yMin") && ly <= MemberNumW(r, "yMax"))
                        hovered = i;
                }
                if (hovered >= 0 && hovered != g_focusedIdx) {
                    Log(std::format("[DAF Writer] mouse hover moved -> {} ({}) at stage ({:.0f},{:.0f})",
                                    hovered, g_focusNames[hovered], mx, my), true);
                    g_focusedIdx = hovered;
                    SetFocusButton(menu, g_focusNames[hovered], "mouse hover moved");
                }
            }
        }
        // Exactly one selection, enforced before render: any other button
        // focused or in over/down state (native spatial move, vanilla
        // hover), or the tracked button not focused/over, reasserts the
        // tracked button in this same tick. Streak cap: if the state
        // readback never settles, stop after 3 instead of spamming
        // setFocus/focus sound every frame; details log shows why.
        int target = g_focusedIdx;
        if (target >= 0 && target < static_cast<int>(g_focusNames.size())) {
            std::string details;
            bool mismatch = false;
            for (int i = 0; i < static_cast<int>(g_focusNames.size()); ++i) {
                RE::GFxValue btn, f;
                if (!ChildOf(mc, g_focusNames[i].c_str(), btn)) continue;
                bool foc = btn.GetMember("focused", &f) &&
                           ((f.IsBool() && f.GetBool()) ||
                            (f.IsNumber() && f.GetNumber() != 0));
                std::string state = MemberStr(btn, "state");
                std::string frame = MemberStr(btn, "_currentframe");
                bool over = state == "over" || state == "down" ||
                            frame == "over" || frame == "down";
                if ((i == target && (!foc || !over)) || (i != target && (foc || over)))
                    mismatch = true;
                details += std::format(" {}[foc={} state='{}' frame='{}']",
                                       g_focusNames[i], foc, state, frame);
            }
            if (!mismatch) {
                g_enforceStreak = 0; g_enforceTarget = -1;
            } else if (target == g_enforceTarget && g_enforceStreak >= 3) {
                // Back off until the tracked target changes or settles.
            } else {
                g_enforceStreak = target == g_enforceTarget ? g_enforceStreak + 1 : 1;
                g_enforceTarget = target;
                Log(std::format("[DAF Writer] enforce single selection target={} ({}) streak={}:{}",
                                target, g_focusNames[target], g_enforceStreak, details), true);
                SetFocusButton(menu, g_focusNames[target], "enforce single selection");
            }
        }
    }
    if (g_tickCount < 8 || g_deferredMovie == moviePtr) return;
    g_deferredMovie = moviePtr;
    {   // mouse probe reference: vanilla button, same log shape as clones
        RE::GFxValue ref;
        if (ChildOf(mc, "HealthButton", ref)) ProbeMouseHit(mc, ref, "HealthButton(ref)");
    }
    for (auto& name : g_focusNames) {
        if (name.rfind("DAFButton_", 0) != 0) continue;
        RE::GFxValue clone;
        if (!ChildOf(mc, name.c_str(), clone)) continue;
        RE::GFxValue tf;
        std::string tfText = ChildOf(clone, "textField", tf) ? MemberStr(tf, "text") : "?";
        Log(std::format("[DAF Writer] clone deferred {} onPress={} onRollOver={} hitArea={} frame={} label='{}' text='{}' focused={} focusEnabled={} tabEnabled={} tabIndex={} disableFocus={} enabled={} visible={} depth={:.0f}",
                        name, MemberType(clone, "onPress"), MemberType(clone, "onRollOver"),
                        MemberType(clone, "hitArea"), MemberType(clone, "_currentframe"),
                        MemberStr(clone, "label"), tfText, MemberType(clone, "focused"),
                        MemberType(clone, "focusEnabled"), MemberType(clone, "tabEnabled"),
                        MemberType(clone, "tabIndex"), MemberType(clone, "disableFocus"),
                        MemberType(clone, "enabled"), MemberType(clone, "_visible"),
                        DepthOf(clone)), true);
        if (MemberType(clone, "onPress") == "undefined" ||
            MemberType(clone, "onPress") == "absent") {
            // CLIK never initialized this clone: run its own configUI so the
            // game wires mouse/focus handlers itself, instead of faking them.
            RE::GFxValue res;
            bool okCfg = clone.Invoke("configUI", &res);
            RE::GFxValue res2;
            bool okVal = clone.Invoke("validateNow", &res2);
            Log(std::format("[DAF Writer] clone {} WARNING: onPress missing, configUI={} validateNow={} onPress now={}",
                            name, okCfg, okVal, MemberType(clone, "onPress")), true);
        }
        // Re-assert after init: focusEnabled setter registers with the
        // FocusHandler, label setter rewrites the (possibly swapped)
        // textField, hitArea restores the cell hit rect if configUI reset it.
        clone.SetMember("focusEnabled", RE::GFxValue(true));
        clone.SetMember("tabEnabled", RE::GFxValue(true));
        clone.SetMember("disableFocus", RE::GFxValue(false));
        clone.SetMember("mouseEnabled", RE::GFxValue(true));
        clone.SetMember("enabled", RE::GFxValue(true));
        std::string label = MemberStr(clone, "label");
        if (!label.empty() && tfText != label)
            clone.SetMember("label", RE::GFxValue(label.c_str()));
        bool okHit = ClearHitArea(clone);  // mouse fix: never re-assert hitArea
        Log(std::format("[DAF Writer] clone {} hitArea cleared ok={} now={}", name, okHit,
                        MemberType(clone, "hitArea")), true);
        ProbeMouseHit(mc, clone, name);
    }
}

namespace LevelUpHooks {
using Accept_t = void (*)(RE::LevelUpMenu*, RE::FxDelegateHandler::CallbackProcessor*);
using Advance_t = void (*)(RE::LevelUpMenu*, float, std::uint32_t);
using Run_t = void (*)(RE::LevelUpMenu::ConfirmLevelUpAttributeCallback*, std::uint8_t);
Accept_t g_origAccept = nullptr;
Advance_t g_origAdvance = nullptr;
Run_t g_origRun = nullptr;

void Accept(RE::LevelUpMenu* menu, RE::FxDelegateHandler::CallbackProcessor* processor) {
    g_origAccept(menu, processor);
    processor->Process("addAttribute", &OnAddAttribute);
    Log("[DAF Writer] LevelUpMenu Accept: original called, addAttribute callback registered", true);
    Snapshot("levelup menu accept");
    // Inject synchronously, before the first rendered frame: scheduling
    // this as a task let the vanilla Magicka/Health/Stamina buttons
    // flash for a frame on open and on every queue reopen . The task stays as a fallback for a movie whose
    // LevelUpMenu_mc does not exist yet at Accept time.
    EnsureLevelUpInjection(menu);
    if (auto* task = SKSE::GetTaskInterface())
        task->AddTask([]() {
            if (auto* ui = RE::UI::GetSingleton())
                if (auto lu = ui->GetMenu<RE::LevelUpMenu>()) EnsureLevelUpInjection(lu.get());
        });
}
void Advance(RE::LevelUpMenu* menu, float interval, std::uint32_t currentTime) {
    // Before the original AdvanceMovie, so the swap is already in place
    // when this frame renders; and again after, in case the original
    // re-shows the vanilla buttons while updating the menu (the second
    // call is a verified no-op when nothing drifted).
    EnsureLevelUpInjection(menu);
    g_origAdvance(menu, interval, currentTime);
    EnsureLevelUpInjection(menu);
    LevelUpFrameTick(menu);
}
void Run(RE::LevelUpMenu::ConfirmLevelUpAttributeCallback* cb, std::uint8_t button) {
    std::int32_t av = cb ? static_cast<std::int32_t>(cb->actorValue) : -1;
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* owner = player ? player->AsActorValueOwner() : nullptr;
    float baseBefore = (owner && av >= 0)
        ? owner->GetBaseActorValue(static_cast<RE::ActorValue>(av)) : 0.0f;
    Log(std::format("[DAF Writer] vanilla confirm Run button={} av={} baseBefore={:.2f}", button, av, baseBefore), true);
    Snapshot("before vanilla confirm Run");
    g_origRun(cb, button);
    float baseAfter = (owner && av >= 0)
        ? owner->GetBaseActorValue(static_cast<RE::ActorValue>(av)) : 0.0f;
    float delta = baseAfter - baseBefore;
    Log(std::format("[DAF Writer] vanilla confirm Run done av={} base {:.2f}->{:.2f} delta={:+.2f}",
                    av, baseBefore, baseAfter, delta), true);
    Snapshot("after vanilla confirm Run");
    if (delta > 0.01f && owner) {
        Attribute* a = nullptr;
        for (auto& cand : g_attrs)
            if (cand.kind == "vanilla" && cand.vanillaIndex == av) a = &cand;
        // Gain herdado: the native delta (iAVDhmsLevelUp, as the game/mods
        // set it) stands untouched. Only an override adjusts it.
        float gain = a ? EffectiveGainValue(*a, owner, av) : delta;
        bool gainConfigured = a && (a->gain || !a->gainFormula.empty());
        if (gainConfigured && std::fabs(gain - delta) > 0.01f) {
            float diff = gain - delta;
            owner->ModBaseActorValue(static_cast<RE::ActorValue>(av), diff);
            if (diff > 0) owner->RestoreActorValue(static_cast<RE::ActorValue>(av), diff);
            Log(std::format("[DAF Writer] vanilla gain adjusted {} delta={:+.2f} -> configured {:+.2f} (diff {:+.2f})",
                            a->id, delta, gain, diff), true);
        }
        g_ledger.push_back({a ? a->id : std::format("av{}", av), player->GetLevel(), gain});
        Log(std::format("[DAF Writer] ledger recorded vanilla choice av={} gain={:+.2f} ({}) ledgerSize={}",
                        av, gain, gainConfigured ? "override" : "herdado", g_ledger.size()), true);
        WriteEffectiveSnapshot("vanilla choice");
        if (auto* task = SKSE::GetTaskInterface())
            task->AddTask([]() { ApplyAll("level-up choice"); });
        ScheduleQueueCheck("vanilla choice");
    }
}
void LogBytes(const char* what, std::uintptr_t addr, int n = 48) {
    std::string hex;
    const auto* b = reinterpret_cast<const std::uint8_t*>(addr);
    for (int i = 0; i < n; ++i) hex += std::format("{:02X} ", b[i]);
    Log(std::format("[DAF Writer] bytes {} @{:X}: {}", what, addr, hex), true);
}
void Install() {
    for (std::size_t vi = 0; vi < RE::LevelUpMenu::VTABLE.size(); ++vi) {
        REL::Relocation<std::uintptr_t> vt{RE::LevelUpMenu::VTABLE[vi]};
        const auto* slots = reinterpret_cast<const std::uintptr_t*>(vt.address());
        Log(std::format("[DAF Writer] LevelUpMenu VTABLE[{}] @{:X} slots 0={:X} 1={:X} 2={:X} 5={:X}",
                        vi, vt.address(), slots[0], slots[1], slots[2], slots[5]), true);
    }
    {
        REL::Relocation<std::uintptr_t> vtbl{RE::LevelUpMenu::VTABLE[0]};
        g_origAccept = reinterpret_cast<Accept_t>(vtbl.write_vfunc(1, &Accept));
        g_origAdvance = reinterpret_cast<Advance_t>(vtbl.write_vfunc(5, &Advance));
        Log(std::format("[DAF Writer] LevelUpMenu hooks: Accept slot01 orig={:X}, AdvanceMovie slot05 orig={:X}",
                        reinterpret_cast<std::uintptr_t>(g_origAccept),
                        reinterpret_cast<std::uintptr_t>(g_origAdvance)), true);
    }
    {
        REL::Relocation<std::uintptr_t> vtbl{RE::LevelUpMenu::ConfirmLevelUpAttributeCallback::VTABLE[0]};
        g_origRun = reinterpret_cast<Run_t>(vtbl.write_vfunc(1, &Run));
        Log(std::format("[DAF Writer] ConfirmLevelUpAttributeCallback Run hook slot01 orig={:X}",
                        reinterpret_cast<std::uintptr_t>(g_origRun)), true);
        LogBytes("ConfirmRun", reinterpret_cast<std::uintptr_t>(g_origRun));
    }
    // Handler that applies (round 2: SE 51037 / AE 51917) and neighbours:
    // log prologues for byte verification; the Run hook above is its entry.
    LogBytes("applyHandler51037/51917", REL::Relocation<std::uintptr_t>{RELOCATION_ID(51037, 51917)}.address());
    LogBytes("accept51032/51909", REL::Relocation<std::uintptr_t>{RELOCATION_ID(51032, 51909)}.address());
    LogBytes("advanceLevel40560/41567", REL::Relocation<std::uintptr_t>{RELOCATION_ID(40560, 41567)}.address());
}
}  // namespace LevelUpHooks

// ---- Co-save -------------------------------------------------------------
// Record v2, prefix-compatible with v1: base contributions first (the old
// "delta" field; for avg it still equals the configured base, for vanilla
// it is the contribution on top of the inherited base), then the choice
// ledger, then a 'DAF2' extension with lastOverride per base entry and the
// vanilla regen ledger. An old DLL reading a v2 record consumes the prefix
// and ignores the extension (it never checked the version), so downgrading
// degrades to losing lastOverride/regen tracking instead of corrupting;
// a v1 record loads with lastOverride = contribution, exact for avg.
namespace Persistence {
constexpr std::uint32_t kUniqueID = 'DAFW';
constexpr std::uint32_t kRecordType = 'DAF1';
constexpr std::uint32_t kRecordVersion = 2;
constexpr std::uint32_t kExtensionMagic = 'DAF2';
constexpr std::uint32_t kEffectsMagic = 'DAF3';
constexpr std::uint32_t kGlobalsMagic = 'DAF4';
void WriteEntry(SKSE::SerializationInterface* serde, const std::string& id, float value) {
    auto len = static_cast<std::uint32_t>(id.size());
    serde->WriteRecordData(len);
    serde->WriteRecordData(id.data(), len);
    serde->WriteRecordData(value);
}
bool ReadEntry(SKSE::SerializationInterface* serde, std::string& id, float& value) {
    std::uint32_t len = 0;
    if (!serde->ReadRecordData(len)) return false;
    id.assign(len, '\0');
    if (len && !serde->ReadRecordData(id.data(), len)) return false;
    return serde->ReadRecordData(value);
}
void Save(SKSE::SerializationInterface* serde) {
    if (!serde->OpenRecord(kRecordType, kRecordVersion)) return;
    auto nBase = static_cast<std::uint32_t>(g_baseApplied.size());
    serde->WriteRecordData(nBase);
    for (auto& [id, entry] : g_baseApplied) WriteEntry(serde, id, entry.contribution);
    auto nLedger = static_cast<std::uint32_t>(g_ledger.size());
    serde->WriteRecordData(nLedger);
    for (auto& e : g_ledger) {
        auto len = static_cast<std::uint32_t>(e.attrId.size());
        serde->WriteRecordData(len);
        serde->WriteRecordData(e.attrId.data(), len);
        serde->WriteRecordData(e.level);
        serde->WriteRecordData(e.gain);
    }
    serde->WriteRecordData(kExtensionMagic);
    serde->WriteRecordData(nBase);
    for (auto& [id, entry] : g_baseApplied) WriteEntry(serde, id, entry.lastOverride);
    auto nRegen = static_cast<std::uint32_t>(g_regenApplied.size());
    serde->WriteRecordData(nRegen);
    for (auto& [id, entry] : g_regenApplied) {
        WriteEntry(serde, id, entry.contribution);
        serde->WriteRecordData(entry.lastOverride);
    }
    serde->WriteRecordData(kEffectsMagic);
    auto nFx = static_cast<std::uint32_t>(g_effectLedger.size());
    serde->WriteRecordData(nFx);
    for (auto& [key, entry] : g_effectLedger) {
        WriteEntry(serde, key, entry.contribution);
        serde->WriteRecordData(entry.av);
    }
    auto nFxRegen = static_cast<std::uint32_t>(g_effectRegenApplied.size());
    serde->WriteRecordData(nFxRegen);
    for (auto& [rav, contribution] : g_effectRegenApplied) {
        serde->WriteRecordData(rav);
        serde->WriteRecordData(contribution);
    }
    auto nBonus = static_cast<std::uint32_t>(g_derivedBonus.size());
    serde->WriteRecordData(nBonus);
    for (auto& [id, bonus] : g_derivedBonus) WriteEntry(serde, id, bonus);
    serde->WriteRecordData(kGlobalsMagic);
    auto nGlob = static_cast<std::uint32_t>(g_globalLedger.size());
    serde->WriteRecordData(nGlob);
    for (auto& [key, entry] : g_globalLedger) {
        WriteEntry(serde, key, entry.contribution);
        auto len = static_cast<std::uint32_t>(entry.editorID.size());
        serde->WriteRecordData(len);
        serde->WriteRecordData(entry.editorID.data(), len);
    }
    Log(std::format("[DAF Writer] co-save written base={} regen={} ledger={} "
                    "effectDeltas={} effectRegen={} globalDeltas={}",
                    nBase, nRegen, nLedger, nFx, nFxRegen, nGlob));
}
void Load(SKSE::SerializationInterface* serde) {
    g_baseApplied.clear();
    g_regenApplied.clear();
    g_ledger.clear();
    g_effectLedger.clear();
    g_effectRegenApplied.clear();
    g_globalLedger.clear();
    g_derivedBonus.clear();
    g_derivedExpectedBase.clear();
    for (auto& [key, st] : g_effectState) {
        st.appliedDelta = 0.0;
        st.appliedAV = -1;
        st.syncInit = false;
        st.gateClosed = false;
    }
    std::uint32_t type = 0, version = 0, length = 0;
    while (serde->GetNextRecordInfo(type, version, length)) {
        if (type != kRecordType) continue;
        if (version > kRecordVersion)
            Log(std::format("[DAF Writer] WARNING: co-save record version {} newer than {}, reading prefix best effort",
                            version, kRecordVersion), true);
        std::uint32_t nBase = 0;
        serde->ReadRecordData(nBase);
        for (std::uint32_t i = 0; i < nBase; ++i) {
            std::string id; float contribution = 0;
            if (!ReadEntry(serde, id, contribution)) break;
            g_baseApplied[id] = {contribution, contribution};  // v1 assumption
        }
        std::uint32_t nLedger = 0;
        serde->ReadRecordData(nLedger);
        for (std::uint32_t i = 0; i < nLedger; ++i) {
            std::uint32_t len = 0; serde->ReadRecordData(len);
            LedgerEntry e; e.attrId.assign(len, '\0'); serde->ReadRecordData(e.attrId.data(), len);
            serde->ReadRecordData(e.level);
            serde->ReadRecordData(e.gain);
            g_ledger.push_back(e);
        }
        std::uint32_t magic = 0;
        if (serde->ReadRecordData(magic) && magic == kExtensionMagic) {
            std::uint32_t nExt = 0;
            serde->ReadRecordData(nExt);
            for (std::uint32_t i = 0; i < nExt; ++i) {
                std::string id; float lastOverride = 0;
                if (!ReadEntry(serde, id, lastOverride)) break;
                if (g_baseApplied.count(id)) g_baseApplied[id].lastOverride = lastOverride;
            }
            std::uint32_t nRegen = 0;
            serde->ReadRecordData(nRegen);
            for (std::uint32_t i = 0; i < nRegen; ++i) {
                std::string id; float contribution = 0, lastOverride = 0;
                if (!ReadEntry(serde, id, contribution)) break;
                serde->ReadRecordData(lastOverride);
                g_regenApplied[id] = {contribution, lastOverride};
            }
            std::uint32_t fxMagic = 0;
            if (serde->ReadRecordData(fxMagic) && fxMagic == kEffectsMagic) {
                std::uint32_t nFx = 0;
                serde->ReadRecordData(nFx);
                for (std::uint32_t i = 0; i < nFx; ++i) {
                    std::string key; float contribution = 0;
                    std::int32_t av = -1;
                    if (!ReadEntry(serde, key, contribution)) break;
                    serde->ReadRecordData(av);
                    g_effectLedger[key] = {contribution, av};
                }
                std::uint32_t nFxRegen = 0;
                serde->ReadRecordData(nFxRegen);
                for (std::uint32_t i = 0; i < nFxRegen; ++i) {
                    std::int32_t rav = -1; float contribution = 0;
                    serde->ReadRecordData(rav);
                    serde->ReadRecordData(contribution);
                    if (rav >= 0) g_effectRegenApplied[rav] = contribution;
                }
                std::uint32_t nBonus = 0;
                if (serde->ReadRecordData(nBonus))
                    for (std::uint32_t i = 0; i < nBonus; ++i) {
                        std::string id; float bonus = 0;
                        if (!ReadEntry(serde, id, bonus)) break;
                        g_derivedBonus[id] = bonus;
                    }
                std::uint32_t globMagic = 0;
                if (serde->ReadRecordData(globMagic) && globMagic == kGlobalsMagic) {
                    std::uint32_t nGlob = 0;
                    serde->ReadRecordData(nGlob);
                    for (std::uint32_t i = 0; i < nGlob; ++i) {
                        std::string key; float contribution = 0;
                        if (!ReadEntry(serde, key, contribution)) break;
                        std::uint32_t len = 0;
                        serde->ReadRecordData(len);
                        std::string editorID(len, '\0');
                        if (len) serde->ReadRecordData(editorID.data(), len);
                        g_globalLedger[key] = {contribution, editorID};
                    }
                }
            }
        }
    }
    Log(std::format("[DAF Writer] co-save loaded base={} regen={} ledger={} "
                    "effectDeltas={} effectRegen={} - scheduling reapply",
                    g_baseApplied.size(), g_regenApplied.size(), g_ledger.size(),
                    g_effectLedger.size(), g_effectRegenApplied.size()), true);
    if (auto* task = SKSE::GetTaskInterface())
        task->AddTask([]() { ReloadAndApply("co-save load", true); });
}
void Revert(SKSE::SerializationInterface*) {
    g_baseApplied.clear();
    g_regenApplied.clear();
    g_baseOverrideRemoved.clear();
    g_ledger.clear();
    g_effectLedger.clear();
    g_globalLedger.clear();
    g_effectRegenApplied.clear();
    g_derivedBonus.clear();
    g_derivedExpectedBase.clear();
    for (auto& [key, st] : g_effectState) {
        st.appliedDelta = 0.0;
        st.appliedAV = -1;
        st.syncInit = false;
        st.gateClosed = false;
        st.thresholdActive = false;
    }
    Log("[DAF Writer] co-save revert (new game / no save)");
}
}  // namespace Persistence

// Crash-fechamento 17 Dec 2026: no FxDelegateHandler registration and no
// diagnostic addEventListener handlers on the vanilla buttons. Bisection
// in the replicated long session (Writer + Skill Tree Patch): full
// injection crashed at shutdown in GSysAllocPaged::ShutdownHeapEngine
// (SkyrimSE+10EA559); injection without any listener/handler registration
// closed clean; the press/hover listeners the clone actually needs stay.
// The Accept hook already registers the addAttribute callback, so the
// delegate-handler fallback was redundant registration into the GFx heap.
void ScheduleLevelUpInjection(int attempt = 0) {
    if (auto* task = SKSE::GetTaskInterface())
        task->AddTask([attempt]() {
            auto* ui = RE::UI::GetSingleton();
            auto lu = ui ? ui->GetMenu<RE::LevelUpMenu>() : nullptr;
            if (!lu || !lu->uiMovie) {
                if (attempt < 30) ScheduleLevelUpInjection(attempt + 1);
                return;
            }
            if (attempt == 0) {
                const auto* slots = *reinterpret_cast<const std::uintptr_t* const*>(lu.get());
                Log(std::format("[DAF Writer] LevelUpMenu object vptr slots 0={:X} 1={:X} 5={:X} fxDelegate={:X}",
                                slots[0], slots[1], slots[5],
                                reinterpret_cast<std::uintptr_t>(lu->fxDelegate.get())), true);
                Snapshot("levelup menu open (sink)");
                // CommonLib VTABLE[0] for LevelUpMenu is not the object's vtable
                // (slot1 mismatch measured); hook the real vptr once.
                static bool vptrHooked = false;
                if (!vptrHooked) {
                    vptrHooked = true;
                    REL::Relocation<std::uintptr_t> vtbl{reinterpret_cast<std::uintptr_t>(slots)};
                    LevelUpHooks::g_origAccept = reinterpret_cast<LevelUpHooks::Accept_t>(vtbl.write_vfunc(1, &LevelUpHooks::Accept));
                    LevelUpHooks::g_origAdvance = reinterpret_cast<LevelUpHooks::Advance_t>(vtbl.write_vfunc(5, &LevelUpHooks::Advance));
                    Log(std::format("[DAF Writer] LevelUpMenu object-vptr hooks installed Accept orig={:X} Advance orig={:X}",
                                    reinterpret_cast<std::uintptr_t>(LevelUpHooks::g_origAccept),
                                    reinterpret_cast<std::uintptr_t>(LevelUpHooks::g_origAdvance)), true);
                }
            }
            EnsureLevelUpInjection(lu.get());
            if (attempt < 10) ScheduleLevelUpInjection(attempt + 1);
        });
}

class Sink : public RE::BSTEventSink<RE::MenuOpenCloseEvent>, public RE::BSTEventSink<RE::InputEvent*> {
    bool g_shiftHeld = false;
public:
    static Sink* Get() { static Sink s; return &s; }
    void Schedule(const char* reason, bool force) {
        static std::atomic<bool> pending{false};
        if (pending.exchange(true)) return;
        std::string r = reason;
        if (auto* task = SKSE::GetTaskInterface())
            task->AddTask([r, force]() { pending.store(false); ReloadAndApply(r.c_str(), force); });
        else pending.store(false);
    }
    RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* e,
                                          RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override {
        if (e && !e->opening && e->menuName.c_str() &&
            std::string(e->menuName.c_str()) == RE::LevelUpMenu::MENU_NAME) {
            g_focusNames.clear();
            g_focusIds.clear();
            g_focusRows = g_focusCols = 0;
            g_focusedIdx = -1;
            g_pendingFocusName.clear();
            g_lastMouseX = g_lastMouseY = -99999.0;
            g_enforceTarget = -1; g_enforceStreak = 0;
            // Full injection reset on close: the next open may reuse
            // this movie's address with fresh clones, and stale
            // listener/signature state made those clones unclickable.
            g_injectedMovie = 0;
            g_listenerDone.clear();
            g_listenerToken.clear();
            g_injectedSignature.clear();
        }
        if (e && e->opening) {
            // every menu open used to re-read the ini,
            // re-collect attribute files (dir enum + real-path probes +
            // stats) and rebuild effective.json on the main thread.
            // Throttle the signature check to 1.5s; a coc session that
            // never got post load force-applies once instead.
            static std::chrono::steady_clock::time_point lastCheck{};
            auto now = std::chrono::steady_clock::now();
            auto* player = RE::PlayerCharacter::GetSingleton();
            LoadIni();
            if (!g_numericApplied && player && player->GetParentCell()) {
                Log("[DAF Writer] WARNING: menu opened before numeric apply (coc path?), applying now", true);
                Schedule("menu open coc apply", true);
                lastCheck = now;
            } else if (g_hotReloadOnMenuOpen &&
                       std::chrono::duration_cast<std::chrono::milliseconds>(now - lastCheck).count() >= 1500) {
                lastCheck = now;
                Schedule("menu open check", false);
                if (auto* task = SKSE::GetTaskInterface())
                    task->AddTask([]() {
                        auto t0 = std::chrono::steady_clock::now();
                        WriteEffectiveSnapshot("menu open");
                        double ms = std::chrono::duration<double, std::milli>(
                                        std::chrono::steady_clock::now() - t0).count();
                        if (ms > 3.0)
                            Log(std::format("[DAF Writer] perf effective snapshot menu open {:.1f}ms", ms), true);
                    });
            }
            std::string name = e->menuName.c_str() ? e->menuName.c_str() : "";
            if (name == RE::LevelUpMenu::MENU_NAME) ScheduleLevelUpInjection();
        }
        return RE::BSEventNotifyControl::kContinue;
    }
    RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* ptr,
                                          RE::BSTEventSource<RE::InputEvent*>*) override {
        if (!ptr) return RE::BSEventNotifyControl::kContinue;
        for (auto* ev = *ptr; ev; ev = ev->next) {
            if (ev->GetEventType() != RE::INPUT_EVENT_TYPE::kButton) continue;
            auto* btn = ev->AsButtonEvent();
            if (btn) NoteConfirmInput(btn->GetDevice(), btn->GetIDCode(),
                                      btn->IsDown() && btn->HeldDuration() == 0.0f,
                                      btn->IsUp());
            // Shout press: log it, and flash the source bar when blocked.
            if (btn && btn->IsDown() && !g_shoutGate.effect.empty()) {
                auto* ue = RE::UserEvents::GetSingleton();
                const char* evName = btn->GetUserEvent().c_str();
                if (ue && evName && ue->shout.c_str() &&
                    std::string(evName) == ue->shout.c_str()) {
                    Log(std::format("[DAF Writer] shout press {} "
                                    "attribute={} cost={:.2f} current={:.2f}",
                                    g_shoutGate.blocked ? "BLOCKED" : "open",
                                    g_shoutGate.attribute, g_shoutGate.cost,
                                    g_shoutGate.current),
                        true);
                    if (g_shoutGate.blocked) WriteShoutFeedback("blocked");
                }
            }
            if (btn && (btn->GetIDCode() == 0x2A || btn->GetIDCode() == 0x36))
                g_shiftHeld = btn->IsPressed() || btn->IsHeld();
            if (btn && btn->IsDown() && btn->HeldDuration() == 0.0f &&
                btn->GetDevice() == RE::INPUT_DEVICE::kKeyboard) {
                LoadIni();
                if (g_hotReloadOnHotkey && btn->GetIDCode() == g_hotReloadKeyCode &&
                    (!g_hotReloadRequireShift || g_shiftHeld)) {
                    Log("[DAF Writer] hot-reload hotkey pressed", true);
                    Schedule("hotkey reload", true);
                }
            }
            // Esc (DIK 0x01) cancels our replicated confirmation like vanilla.
            if (btn && btn->IsDown() && btn->HeldDuration() == 0.0f && btn->GetIDCode() == 0x01 &&
                btn->GetDevice() == RE::INPUT_DEVICE::kKeyboard)
                HandleEscConfirm();
            // Authoritative grid navigation. Root cause 11:40-11:46: the
            // focus cache read CLIK `focused` as bool but it is num1/num0,
            // so idx was always -1 and every directional key reset focus
            // to the grid edge after the native spatial move; Selection.
            // setFocus did not move the CLIK visual either. Now the sink
            // tracks the index itself, computes every move (wrap included)
            // and asserts focus after the game consumed the key. Enter/
            // Space choose the tracked option through the same ChooseAttr
            // confirmation as a press; guards there absorb a native press
            // firing for the same key.
            if (btn && btn->IsDown() && btn->HeldDuration() == 0.0f &&
                btn->GetDevice() == RE::INPUT_DEVICE::kKeyboard && g_pendingChoice.empty() &&
                g_focusNames.size() > 1 && g_focusRows > 0 && g_focusCols > 0) {
                int dir = 0;
                switch (btn->GetIDCode()) {
                    case 0x20: case 0xCD: dir = 1; break;
                    case 0x1E: case 0xCB: dir = -1; break;
                    case 0x1F: case 0xD0: dir = 2; break;
                    case 0x11: case 0xC8: dir = -2; break;
                    default: break;
                }
                auto* ui = RE::UI::GetSingleton();
                bool luOpen = ui && ui->GetMenu<RE::LevelUpMenu>() != nullptr;
                if (luOpen && dir != 0) {
                    const int n = static_cast<int>(g_focusNames.size());
                    const int idx = g_focusedIdx;
                    int target = -1;
                    const char* why = "";
                    if (idx < 0 || idx >= n) {
                        target = (dir == 1 || dir == 2) ? 0 : n - 1;
                        why = "no focus yet, enter grid";
                    } else {
                        const int row = idx / g_focusCols;
                        const int col = idx - row * g_focusCols;
                        const int inRow = std::min(g_focusCols, n - row * g_focusCols);
                        // Every move is computed here, not only the edges:
                        // native spatial focus skips same-row clones
                        // (D Vigor->Health, A Teste2->Mana at N=6).
                        if (dir == 1) {
                            target = col < inRow - 1 ? idx + 1 : (idx + 1 < n ? idx + 1 : 0);
                            why = col < inRow - 1 ? "D next in row" : "D at row end wraps";
                        } else if (dir == -1) {
                            target = col > 0 ? idx - 1 : (idx > 0 ? idx - 1 : n - 1);
                            why = col > 0 ? "A prev in row" : "A at row start wraps";
                        } else if (dir == 2) {
                            target = row < g_focusRows - 1 ? std::min(idx + g_focusCols, n - 1)
                                                           : std::min(col, n - 1);
                            why = row < g_focusRows - 1 ? "S down a row" : "S at bottom wraps to top";
                        } else if (dir == -2) {
                            target = row > 0 ? idx - g_focusCols
                                             : std::min((g_focusRows - 1) * g_focusCols + col, n - 1);
                            why = row > 0 ? "W up a row" : "W at top wraps to bottom";
                        }
                    }
                    if (target >= 0 && target != idx) {
                        g_focusedIdx = target;
                        g_pendingFocusName = g_focusNames[target];
                        g_pendingFocusWhy = why;
                        g_pendingFocusDelay = 1;  // first tick, before render: no row flicker
                        Log(std::format("[DAF Writer] focus move dir={} from {} ({}) to {} ({}) delayed",
                                        dir, idx,
                                        idx >= 0 && idx < n ? g_focusNames[idx] : std::string("none"),
                                        target, g_pendingFocusName), true);
                    }
                } else if (luOpen && (btn->GetIDCode() == 0x1C || btn->GetIDCode() == 0x9C ||
                                      btn->GetIDCode() == 0x39 || btn->GetIDCode() == 0x12)) {
                    int idx = g_focusedIdx;
                    if (idx >= 0 && idx < static_cast<int>(g_focusIds.size()) &&
                        !g_focusIds[idx].empty()) {
                        std::string id = g_focusIds[idx];
                        Log(std::format("[DAF Writer] Enter/Space/E on tracked focus {} id={}",
                                        g_focusNames[idx], id), true);
                        if (auto* task = SKSE::GetTaskInterface())
                            task->AddTask([id]() { ChooseAttr(id); });
                    } else {
                        Log("[DAF Writer] Enter/Space/E with no tracked focus, native only", true);
                    }
                }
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
    SKSE::log::critical("[DAF Writer] Address Library missing: {} (runtime {})", path, version);
    return false;
}
}  // namespace

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    LoadUIStrings();
    LoadIni();
    Log("[DAF Writer] plugin load (Phases 1+3)", true);
    if (!AddressLibraryPresent()) return false;
    SKSE::AllocTrampoline(1024);
    LevelUpHooks::Install();
    ShoutMeterHook::Install();
    RE::UI::GetSingleton()->AddEventSink<RE::MenuOpenCloseEvent>(Sink::Get());
    SKSE::GetMessagingInterface()->RegisterListener([](SKSE::MessagingInterface::Message* msg) {
        if (msg->type == SKSE::MessagingInterface::kDataLoaded) {
            LoadIni();
            Log(std::format("[DAF Writer] first load mandatory (all mods applied), hotReload menuOpen={} hotkey={} requireShift={} key=0x{:X}",
                            g_hotReloadOnMenuOpen, g_hotReloadOnHotkey,
                            g_hotReloadRequireShift, g_hotReloadKeyCode), true);
            LoadAttributes();
            GenerateAvgToml();
            ApplyAll("kDataLoaded");
        } else if (msg->type == SKSE::MessagingInterface::kInputLoaded) {
            RE::BSInputDeviceManager::GetSingleton()->AddEventSink(
                static_cast<RE::BSTEventSink<RE::InputEvent*>*>(Sink::Get()));
        } else if (msg->type == SKSE::MessagingInterface::kPostLoadGame ||
                   msg->type == SKSE::MessagingInterface::kNewGame) {
            if (auto* task = SKSE::GetTaskInterface())
                task->AddTask([]() { ReloadAndApply("post load game", true); });
        }
    });
    if (auto* serde = SKSE::GetSerializationInterface()) {
        serde->SetUniqueID(Persistence::kUniqueID);
        serde->SetSaveCallback(Persistence::Save);
        serde->SetLoadCallback(Persistence::Load);
        serde->SetRevertCallback(Persistence::Revert);
    }
    return true;
}
