// Dynamic Attribute Framework - HUD (Phase 2 + bottom bar of the menus)
// Injects a cloned vanilla meter wrapper into the live hudmenu.swf for each
// attribute shown on the main HUD surface, after the player's own HUD mods
// applied, so the bar inherits the installed art. Driven per frame from a
// HUDMenu::AdvanceMovie vtable hook (slot 05). No SKSE Menu Framework, no
// overlay. F8 = targeted dump.
//
// Schema v2 (shared by the three DLLs):
//   hud.surfaces.main   {visible, mode auto|manual, anchor, offsetX, offsetY,
//                        width, height}
//   hud.surfaces.skills {visible, mode auto|manual, order, offsetX, offsetY,
//                        width}
//   hud.color stays at hud.color. Legacy hud.kind/anchor/cloneFrom/offsetX/
//   offsetY/width/height/order/color/visibility are read as migration
//   fallback when surfaces is absent: legacy offsets map to main (mode
//   manual, preserving the old absolute-offset behaviour), legacy order maps
//   to skills.order, kind "hidden" or visibility "never" map to
//   main.visible=false, and skills.visible defaults to true. The two
//   surfaces are independent: hiding one never hides the other.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <set>
#include <thread>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

namespace {
constexpr const char* kAttrDir = "Data/SKSE/Plugins/DynamicAttributes/Attributes";
constexpr const char* kLogPath = "Data/SKSE/Plugins/DynamicAttributes/DynamicAttributeHud.log";
constexpr const char* kIniPath = "Data/SKSE/Plugins/DynamicAttributes/DynamicAttributes.ini";
// Hot-reload triggers, same model as Dynamic Perk Framework Settings
// Config reapplies only on menu open and/or a
// configurable hotkey, never on a per-frame/per-second poll. The first
// load of the game is mandatory and ignores these switches.
bool g_hotReloadOnMenuOpen = true;
bool g_hotReloadOnHotkey = true;
bool g_hotReloadRequireShift = true;
std::uint32_t g_hotReloadKeyCode = 0x0D;  // DIK equals, DPF default
void Log(const std::string& msg);  // defined below
// a NEW ini created externally in the MO2 overwrite while
// the game runs is not in the USVFS tree built at launch, so opening the
// virtual path keeps reading the mod-folder ini (or nothing). Resolve
// the ini through the same real directories as the attribute JSONs
// (overwrite p30 over mod p20), defined after CollectAttributeFiles.
std::filesystem::path ResolveIniPath();
std::string IniCandidatesSignature();
void LoadReloadSettings() {
    // Defaults first: the winning ini replaces the whole file (MO2
    // priority), it does not merge with the shadowed copy, and deleting
    // an overwrite ini must revert to the mod ini / defaults.
    g_hotReloadOnMenuOpen = true;
    g_hotReloadOnHotkey = true;
    g_hotReloadRequireShift = true;
    g_hotReloadKeyCode = 0x0D;
    auto iniPath = ResolveIniPath();
    {
        static std::string loggedIni;
        if (iniPath.string() != loggedIni) {
            loggedIni = iniPath.string();
            Log("[DAF Hud] ini source: " + loggedIni);
        }
    }
    std::ifstream f(iniPath);
    if (!f.is_open()) return;
    std::map<std::string, std::string> kv;
    std::string line;
    while (std::getline(f, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos || line.starts_with(";") || line.starts_with("["))
            continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        auto trim = [](std::string x) {
            std::size_t b = x.find_first_not_of(" \t\r\n");
            std::size_t e = x.find_last_not_of(" \t\r\n");
            return b == std::string::npos ? std::string() : x.substr(b, e - b + 1);
        };
        kv[trim(k)] = trim(v);
    }
    if (kv.count("HotReloadOnMenuOpen")) g_hotReloadOnMenuOpen = kv["HotReloadOnMenuOpen"] == "1";
    if (kv.count("HotReloadOnHotkey")) g_hotReloadOnHotkey = kv["HotReloadOnHotkey"] == "1";
    if (kv.count("HotReloadRequireShift"))
        g_hotReloadRequireShift = kv["HotReloadRequireShift"] == "1";
    if (kv.count("HotReloadKeyCode")) {
        try { g_hotReloadKeyCode = static_cast<std::uint32_t>(std::stoul(kv["HotReloadKeyCode"], nullptr, 0)); }
        catch (...) {}
    } else if (kv.count("HotkeyReload")) {
        // Legacy DAF ini: keep the configured key working as before.
        try {
            g_hotReloadKeyCode = static_cast<std::uint32_t>(std::stoul(kv["HotkeyReload"], nullptr, 0));
            if (!kv.count("HotReloadRequireShift")) g_hotReloadRequireShift = false;
        } catch (...) {}
    }
}
// Effective-appearance snapshot for the Editor, next to the attribute JSONs.
constexpr const char* kEffectivePath = "Data/SKSE/Plugins/DynamicAttributes/hud-effective.json";
std::ofstream g_log;
std::string Timestamp() {
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{}; localtime_s(&tm, &t);
    char buf[32]; std::strftime(buf, sizeof(buf), "%H:%M:%S", &tm);
    return buf;
}
void Log(const std::string& msg) {
    if (!g_log.is_open()) {
        std::error_code ec;
        std::filesystem::create_directories("Data/SKSE/Plugins/DynamicAttributes", ec);
        g_log.open(kLogPath, std::ios::app);
    }
    if (g_log.is_open()) { g_log << "[" << Timestamp() << "] " << msg << "\n"; g_log.flush(); }
}
bool IsLive(const RE::GFxValue& v) {
    return (v.IsDisplayObject() || v.IsObject()) && !v.IsUndefined() && !v.IsNull();
}
std::string MemberStr(const RE::GFxValue& v, const char* name) {
    if (!IsLive(v)) return "";
    RE::GFxValue m;
    if (!v.GetMember(name, &m)) return "";
    if (m.IsNumber()) return std::format("{:.1f}", m.GetNumber());
    if (m.IsBool()) return m.GetBool() ? "true" : "false";
    if (m.IsString() && m.GetString()) return m.GetString();
    return "";
}
double MemberNum(const RE::GFxValue& v, const char* name, double fallback = 0.0) {
    if (!IsLive(v)) return fallback;
    RE::GFxValue m;
    if (v.GetMember(name, &m) && m.IsNumber()) return m.GetNumber();
    return fallback;
}
bool MemberBool(const RE::GFxValue& v, const char* name, bool fallback = false) {
    if (!IsLive(v)) return fallback;
    RE::GFxValue m;
    if (v.GetMember(name, &m) && m.IsBool()) return m.GetBool();
    return fallback;
}

// Drive a meter timeline the way the native Meter component does
// (Components.Meter.SetPercent in statsmenu.swf, disassembled 16 Dec 2026):
// the constructor captures Empty/Full from the frame LABELS and SetPercent
// does floor(Lerp(pct, 100, 0, Full, Empty)). _totalframes is NOT Empty:
// the magicka meter sprite has 324 frames with Full=1, Empty=200 (health/
// stamina 250, same labels), so the old frame=1+(100-pct)/100*(total-1)
// put a drained clone at frame 146 for pct=55 where vanilla sits at 90 and
// the bright fill read far below the pool percent (measured in game). Probe the labels once per clip and cache them on it;
// clips without Full/Empty labels fall back to 1.._totalframes.
bool DriveMeterTimeline(RE::GFxValue& meter, double pct) {
    if (!IsLive(meter)) return false;
    double full = MemberNum(meter, "dafFullFrame", 0);
    double empty = MemberNum(meter, "dafEmptyFrame", 0);
    double total = MemberNum(meter, "_totalframes", 0);
    if (full <= 0 || empty <= full) {
        auto gotoLabel = [&](const char* label) -> double {
            std::array<RE::GFxValue, 1> a{RE::GFxValue(label)};
            if (!meter.Invoke("gotoAndStop", nullptr, a.data(), 1)) return 0;
            return MemberNum(meter, "_currentframe", 0);
        };
        double e = gotoLabel("Empty");
        double f = gotoLabel("Full");
        if (f > 0 && e > f) {
            full = f;
            empty = e;
        } else {
            full = 1;
            empty = total;
        }
        if (empty <= full) return false;
        meter.SetMember("dafFullFrame", RE::GFxValue(full));
        meter.SetMember("dafEmptyFrame", RE::GFxValue(empty));
        static std::set<std::string> logged;
        std::string key = MemberStr(meter, "_name") + "/" + std::to_string(static_cast<int>(total));
        if (!logged.count(key)) {
            logged.insert(key);
            Log(std::format("[DAF Hud] meter timeline {} full={:.0f} empty={:.0f} total={:.0f} (native SetPercent mapping)",
                            key, full, empty, total));
        }
    }
    double frame = std::floor(full + (100.0 - std::clamp(pct, 0.0, 100.0)) / 100.0 * (empty - full));
    frame = std::clamp(frame, full, empty);
    std::array<RE::GFxValue, 1> fargs{RE::GFxValue(frame)};
    return meter.Invoke("gotoAndStop", nullptr, fargs.data(), 1);
}
bool Child(const RE::GFxValue& v, const char* name, RE::GFxValue& out) {
    if (!IsLive(v)) return false;
    return v.GetMember(name, &out) && (out.IsDisplayObject() || out.IsObject()) && !out.IsUndefined();
}
// Original geometry is stashed on the parent clip itself, so reapplying a
// layout (reopen, hot-reload, animation retries) never feeds on its own
// output. Returns the stored value, storing `current` on first sight.
double OrigNum(RE::GFxValue& parent, const std::string& key, double current) {
    if (!IsLive(parent)) return current;
    RE::GFxValue m;
    if (parent.GetMember(key.c_str(), &m) && m.IsNumber()) return m.GetNumber();
    parent.SetMember(key.c_str(), RE::GFxValue(current));
    return current;
}
bool PeekNum(const RE::GFxValue& parent, const std::string& key, double& out) {
    if (!IsLive(parent)) return false;
    RE::GFxValue m;
    if (parent.GetMember(key.c_str(), &m) && m.IsNumber()) { out = m.GetNumber(); return true; }
    return false;
}
std::string OrigStr(RE::GFxValue& parent, const std::string& key, const std::string& current) {
    if (!IsLive(parent)) return current;
    RE::GFxValue m;
    if (parent.GetMember(key.c_str(), &m) && m.IsString() && m.GetString()) return m.GetString();
    parent.SetMember(key.c_str(), RE::GFxValue(current.c_str()));
    return current;
}

// Schema v2 surfaces. Defaults are the legacy-migration values; ParseSurfaces
// overwrites them from hud.surfaces when present.
struct MainSurface {
    bool visible = true;
    std::string mode = "manual";      // auto = stack above anchor, manual = offset
    std::string anchor = "health";    // position reference wrapper
    double offsetX = 0, offsetY = -30;
    double width = 0, height = 0;     // 0 = inherit clone/wrapper size
    bool present = false;             // hud.surfaces.main was in the JSON
};
struct SkillsSurface {
    bool visible = true;
    std::string mode = "auto";        // auto = cell flow, manual = offset from its cell
    int order = 0;
    double offsetX = 0, offsetY = 0;
    double width = 0;                 // 0 = cell meter slot, else meter width px
    bool present = false;             // hud.surfaces.skills was in the JSON
};
struct BarAttr {
    std::string id;
    std::string kind;       // avg | vanilla
    std::string avgName;
    int vanillaIndex = -1;
    std::string displayName;
    std::string cloneFrom;            // art source wrapper (default = main.anchor)
    MainSurface main;
    int order = 0;                    // stack order on the main surface
    std::string visibility = "whenNotFull";  // fade rule: always | whenNotFull
    std::string color;                // #RRGGBB, best-effort tint
    std::int32_t avIndex = -1;        // resolved this session, by name
    double alpha = 0.0;               // our fade state
    bool cloneLogged = false;
    bool mainMoved = false;           // we moved/hid the native wrapper (vanilla)
    std::string tintedColor;          // color last applied to the clone meter
    double flashUntil = 0.0;          // steady seconds; blocked-action flash
};
std::vector<BarAttr> g_bars;
// Bottom-bar attribute config (all pool attributes, vanilla and avg).
struct BottomAttr {
    std::string id;
    std::string kind;
    std::string avgName;
    int vanillaIndex = -1;
    std::string displayName;
    std::string color;
    SkillsSurface skills;
    int order = 0;                    // mirrors skills.order, for sorting
    std::int32_t avIndex = -1;
};
std::vector<BottomAttr> g_attrs;

// ---- Effective-appearance snapshot (hud-effective.json) -------------------
// Measured live position/size/color per attribute and surface, so the Editor
// can show what was inherited from the installed HUD/menu mods. Recorded
// during layout applies, flushed only when the serialized content changed
// (throttled, atomic-ish via tmp+rename).
std::map<std::string, nlohmann::json> g_effective;
std::string g_effectiveWritten;
std::chrono::steady_clock::time_point g_effectiveLastWrite{};
double Round1(double v) { return std::round(v * 10.0) / 10.0; }
double Round3(double v) { return std::round(v * 1000.0) / 1000.0; }
std::string EffectiveColor(const std::string& configured, const std::string& kind, int vanillaIndex) {
    if (!configured.empty()) return configured;
    if (kind == "vanilla") {
        if (vanillaIndex == 24) return "#C0392B";  // health art, approx.
        if (vanillaIndex == 25) return "#2471A3";  // magicka art, approx.
        if (vanillaIndex == 26) return "#229954";  // stamina art, approx.
    }
    return "#7AC74F";  // default tint used for cloned extra meters
}
void RecordEffective(const std::string& id, const char* surface, const nlohmann::json& obj,
                     const std::string& configuredColor, const std::string& kind, int vanillaIndex) {
    auto& entry = g_effective[id];
    entry["color"] = EffectiveColor(configuredColor, kind, vanillaIndex);
    entry["colorSource"] = configuredColor.empty() ? "inherited" : "configured";
    if (!entry.contains(surface) || entry[surface] != obj) entry[surface] = obj;
}
void FlushEffective(bool force) {
    if (g_effective.empty()) return;
    auto now = std::chrono::steady_clock::now();
    if (!force && now - g_effectiveLastWrite < std::chrono::milliseconds(500)) return;
    nlohmann::json root;
    root["version"] = 1;
    root["attributes"] = nlohmann::json::object();
    for (auto& [id, entry] : g_effective) root["attributes"][id] = entry;
    std::string text = root.dump(2);
    if (text == g_effectiveWritten) return;
    std::error_code ec;
    std::filesystem::create_directories("Data/SKSE/Plugins/DynamicAttributes", ec);
    std::string tmp = std::string(kEffectivePath) + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) { Log("[DAF Hud] WARNING: cannot write hud-effective.json tmp"); return; }
        f << text << "\n";
    }
    std::filesystem::rename(tmp, kEffectivePath, ec);
    if (ec) {  // Windows rename does not replace an existing destination
        std::filesystem::remove(kEffectivePath, ec);
        ec.clear();
        std::filesystem::rename(tmp, kEffectivePath, ec);
        if (ec) { Log("[DAF Hud] WARNING: cannot rename hud-effective.json into place"); return; }
    }
    g_effectiveWritten = text;
    g_effectiveLastWrite = now;
    Log(std::format("[DAF Hud] hud-effective.json updated ({} attributes)", g_effective.size()));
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
            Log(std::format("[DAF Hud] MO2 discovery: base={} profile='{}' modlist={}",
                            base.string(), profile, g_mo2ModlistCache.string()));
            return true;
        }
    }
    static bool denounced = false;
    if (!denounced) {
        denounced = true;
        Log(std::format("[DAF Hud] WARNING: MO2 base {} found from anchor but no "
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
        Log(std::format("[DAF Hud] MO2 modlist scan profile='{}' {}", g_mo2ProfileCache, scan));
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
        probeParentAttrs("Data/SKSE/Plugins/DynamicAttributes/effective.json", kPrioOverwrite);
        if (firstCollect) {
            probeParentAttrs("Data/SKSE/Plugins/DynamicAttributes/DynamicAttributes.ini", kPrioKnownMod);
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
            Log(std::format("[DAF Hud] attribute real dirs (USVFS new-file bypass):{}",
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

std::string g_signature;

std::string FileSignature() {
    // Virtual listing plus real mod/overwrite directories ():
    // a JSON created with the game open must change the signature so the
    // trigger reloads it without a restart. same for a new
    // ini created in the overwrite.
    return AttributeFilesSignature() + IniCandidatesSignature();
}
// Parse hud.surfaces (schema v2) over the legacy migration defaults.
// defOrder is the bottom-bar default order for this attribute.
void ParseSurfaces(const nlohmann::json& hud, int defOrder, MainSurface& ms, SkillsSurface& ss,
                   const std::string& id) {
    std::string legacyKind = hud.value("kind", std::string(""));
    std::string legacyVis = hud.value("visibility", std::string("whenNotFull"));
    // Legacy migration defaults: offsets/anchor/size belong to main, mode
    // manual preserves the old absolute-offset placement exactly.
    ms.visible = !(legacyKind == "hidden" || legacyVis == "never");
    ms.mode = "manual";
    ms.anchor = hud.value("anchor", std::string("health"));
    ms.offsetX = hud.value("offsetX", 0.0);
    ms.offsetY = hud.value("offsetY", -30.0);
    ms.width = hud.value("width", 0.0);
    ms.height = hud.value("height", 0.0);
    ss.visible = true;  // legacy hidden/never only ever hid the main bar
    ss.mode = "auto";
    ss.order = hud.contains("order") ? hud.value("order", defOrder) : defOrder;
    ss.offsetX = 0;
    ss.offsetY = 0;
    ss.width = 0;
    auto surfaces = hud.value("surfaces", nlohmann::json::object());
    if (!surfaces.is_object()) return;
    if (surfaces.contains("main") && surfaces["main"].is_object()) {
        auto m = surfaces["main"];
        ms.present = true;
        ms.visible = m.value("visible", ms.visible);
        ms.mode = m.value("mode", (m.contains("offsetX") || m.contains("offsetY"))
                                      ? std::string("manual") : std::string("auto"));
        ms.anchor = m.value("anchor", ms.anchor);
        ms.offsetX = m.value("offsetX", ms.offsetX);
        ms.offsetY = m.value("offsetY", ms.offsetY);
        ms.width = m.value("width", ms.width);
        ms.height = m.value("height", ms.height);
    }
    if (surfaces.contains("skills") && surfaces["skills"].is_object()) {
        auto s = surfaces["skills"];
        ss.present = true;
        ss.visible = s.value("visible", true);
        ss.mode = s.value("mode", std::string("auto"));
        ss.order = s.value("order", ss.order);
        ss.offsetX = s.value("offsetX", 0.0);
        ss.offsetY = s.value("offsetY", 0.0);
        ss.width = s.value("width", 0.0);
    }
    if (ms.mode != "auto" && ms.mode != "manual") {
        Log(std::format("[DAF Hud] WARNING: {} main.mode '{}' unknown, treating as manual", id, ms.mode));
        ms.mode = "manual";
    }
    if (ss.mode != "auto" && ss.mode != "manual") {
        Log(std::format("[DAF Hud] WARNING: {} skills.mode '{}' unknown, treating as auto", id, ss.mode));
        ss.mode = "auto";
    }
}
bool LoadBars(bool force) {
    std::string sig = FileSignature();
    if (!force && sig == g_signature && !g_attrs.empty()) return false;
    g_signature = sig;
    std::vector<BarAttr> fresh;
    std::vector<BottomAttr> freshAttrs;
    std::error_code ec;
    auto files = CollectAttributeFiles();
    for (auto& ref : files) {
        const auto& p = ref.path;
        try {
            std::ifstream f(p);
            nlohmann::json j = nlohmann::json::parse(f);
            auto hud = j.value("hud", nlohmann::json::object());
            auto ident = j.value("identity", nlohmann::json::object());
            bool removed = j.contains("removal") && !j["removal"].is_null();
            if (removed) continue;
            std::string id = j.value("id", std::filesystem::path(ref.name).stem().string());
            std::string kind = ident.value("kind", std::string("avg"));
            int vanillaIndex = ident.value("vanillaIndex", -1);
            int defOrder = vanillaIndex == 25 ? -30 : vanillaIndex == 24 ? -20
                           : vanillaIndex == 26 ? -10 : 0;
            MainSurface ms;
            SkillsSurface ss;
            ParseSurfaces(hud, defOrder, ms, ss, id);
            bool isPool = j.value("type", std::string("")) == "pool";
            bool legacyBar = hud.value("kind", std::string("")) == "bar";
            if (isPool || legacyBar || ss.present) {
                BottomAttr ba;
                ba.id = id;
                ba.kind = kind;
                ba.avgName = ident.value("avgName", std::string(""));
                ba.vanillaIndex = vanillaIndex;
                ba.displayName = (j.contains("displayName") && j["displayName"].is_string() ? j["displayName"].get<std::string>() : std::string(""));
                ba.color = hud.value("color", std::string(""));
                ba.skills = ss;
                ba.order = ss.order;
                freshAttrs.push_back(ba);
            }
            if (!isPool && !legacyBar && !ms.present) continue;
            BarAttr a;
            a.id = id;
            a.kind = kind;
            a.avgName = ident.value("avgName", std::string(""));
            a.vanillaIndex = vanillaIndex;
            a.displayName = (j.contains("displayName") && j["displayName"].is_string() ? j["displayName"].get<std::string>() : std::string(""));
            a.main = ms;
            a.cloneFrom = hud.value("cloneFrom", std::string(""));
            if (a.cloneFrom.empty()) a.cloneFrom = a.main.anchor;
            a.order = ss.order;
            a.visibility = hud.value("visibility", std::string("whenNotFull"));
            a.color = hud.value("color", std::string(""));
            // Vanilla attributes keep their native meter (no clone), but stay
            // in the list so main.visible=false can hide the native wrapper
            // and main manual can offset it, independently of skills.
            fresh.push_back(a);
            Log(std::format("[DAF Hud] config id={} kind={} avgName={} main[vis={} mode={} anchor={} offset=({:.0f},{:.0f}) size=({:.0f}x{:.0f})] skills[vis={} mode={} order={} offset=({:.0f},{:.0f}) width={:.0f}] cloneFrom={} fade={} color={}",
                            a.id, a.kind, a.avgName, ms.visible, ms.mode, ms.anchor,
                            ms.offsetX, ms.offsetY, ms.width, ms.height,
                            ss.visible, ss.mode, ss.order, ss.offsetX, ss.offsetY, ss.width,
                            a.cloneFrom, a.visibility, a.color));
        } catch (const std::exception& ex) {
            Log(std::format("[DAF Hud] WARNING: bad JSON {}: {}", p.string(), ex.what()));
        }
    }
    // Preserve fade state / resolution for ids that survive a reload.
    for (auto& a : fresh)
        for (auto& old : g_bars)
            if (old.id == a.id) {
                a.alpha = old.alpha; a.avIndex = old.avIndex;
                a.tintedColor = old.tintedColor; a.mainMoved = old.mainMoved;
            }
    g_bars = fresh;
    for (auto& a : freshAttrs)
        for (auto& old : g_attrs)
            if (old.id == a.id) a.avIndex = old.avIndex;
    std::sort(freshAttrs.begin(), freshAttrs.end(), [](const BottomAttr& x, const BottomAttr& y) {
        if (x.order != y.order) return x.order < y.order;
        if ((x.kind == "vanilla") != (y.kind == "vanilla")) return x.kind == "vanilla";
        return x.id < y.id;
    });
    g_attrs = freshAttrs;
    {
        std::string names;
        for (auto& a : g_attrs) names += (names.empty() ? "" : ",") + a.id +
            (a.displayName.empty() ? "" : "(" + a.displayName + ")") +
            (a.skills.visible ? "" : "[skills-hidden]") +
            (a.skills.mode == "manual" ? "[skills-manual]" : "");
        Log("[DAF Hud] bottom attributes: " + names);
    }
    return true;
}

const char* WrapperName(const std::string& key) {
    if (key == "magicka" || key == "mana") return "Magica";  // [sic] in hudmenu.swf
    if (key == "stamina") return "Stamina";
    return "Health";
}
const char* NativeWrapperName(int vanillaIndex) {
    if (vanillaIndex == 25) return "Magica";  // [sic] in hudmenu.swf
    if (vanillaIndex == 26) return "Stamina";
    return "Health";
}

// ---- Pure cell layout (bottom bar, both surfaces) -------------------------
// One cell per visible auto attribute inside the span the vanilla groups
// occupied. The span covers the WHOLE group (label + value + meter), not
// just the meters: the old layout spanned meterLeft..meterRight (836 px
// live) and pitched by the average meter width (177) while real meters were
// 148..207 wide, so STAMINA's meter overflowed its slot into VIGOR's label,
// value and arrow. Here every cell partitions the span exactly, the meter
// is normalised to the cell's meter slot whatever its native width, and
// label/value font scale follows the same scale (plus a per-field textWidth
// fit at apply time), so cells cannot overlap by construction.
//
// Live StatsMenu geometry measured 13 Dec 2026 (PlayerInfoCardInstance):
//   magicka meter -952..-774 (w178), labelX -1121, valueX -1049
//   health  meter -641..-493 (w148), stamina meter -323..-116 (w207)
//   group span = -1121..-116 = 1005, template design width D = 347
//   (label slot 72 = valueX-labelX, value slot 97 = meterLeft-valueX,
//    meter slot 178, meter starts at +169 from the group left)
// Hand-computed table (cellW = 1005/N, scale = clamp(cellW/347, .34, 1)):
//   N=3  cellW=335.0  scale=0.965  meter=171.8  labelSlot=69.5  valueSlot=93.6
//   N=4  cellW=251.3  scale=0.724  meter=128.9  labelSlot=52.1  valueSlot=70.2
//   N=6  cellW=167.5  scale=0.483  meter= 85.9  labelSlot=34.8  valueSlot=46.8
//   N=8  cellW=125.6  scale=0.362  meter= 64.4  labelSlot=26.1  valueSlot=35.1
// The 0.34 floor only binds above N=8 (cellW < 118); beyond that the log
// warns and overlap becomes possible again, by design choice over
// unreadable text. The 1.0 ceiling keeps N<3 at native size, centred.
struct CellRef {
    double designW = 347;    // template group width (label left .. meter right)
    double labelDX = 0;      // offsets from the group/cell left, unscaled
    double valueDX = 72;
    double meterDX = 169;
    double meterW = 178;     // template meter width, unscaled
};
struct CellLayout {
    int n = 0;
    double spanLeft = 0, spanRight = 0, cellW = 0, scale = 1;
    double meterW = 0;       // scaled meter slot width
    double labelSlotW = 0, valueSlotW = 0;
    bool clamped = false;    // scale hit the floor: overlap risk, logged
    double CellLeft(int i) const { return spanLeft + i * cellW; }
};
CellLayout ComputeCellLayout(double spanLeft, double spanRight, int n, const CellRef& ref) {
    CellLayout l;
    l.n = std::max(n, 0);
    l.spanLeft = spanLeft;
    l.spanRight = spanRight;
    if (l.n == 0 || spanRight <= spanLeft || ref.designW <= 0) return l;
    double span = spanRight - spanLeft;
    l.cellW = span / l.n;
    double raw = l.cellW / ref.designW;
    l.scale = std::clamp(raw, 0.34, 1.0);
    l.clamped = raw < 0.34;
    if (raw > 1.0) {
        // Fewer cells than the design: keep native size, centre the row.
        l.cellW = ref.designW;
        l.spanLeft = spanLeft + (span - l.cellW * l.n) / 2.0;
        l.spanRight = l.spanLeft + l.cellW * l.n;
    }
    // Meter slot: template proportion, capped so a gap survives in the cell
    // (inventory rects are almost the whole cell; stats meters are ~51%).
    l.meterW = std::min(ref.meterW * l.scale, l.cellW * 0.92);
    l.labelSlotW = std::max(ref.valueDX - ref.labelDX, 0.0) * l.scale;
    l.valueSlotW = std::max(ref.meterDX - ref.valueDX, 0.0) * l.scale;
    return l;
}
bool ListExtended(const RE::ActorValueList* list) {
    if (!list) return false;
    const auto base = REL::Module::get().base();
    const auto v = reinterpret_cast<std::uintptr_t>(list);
    return !(v >= base && (v - base) < 0x10000000);
}
std::int32_t ResolveAV(BarAttr& a) {
    if (a.avIndex >= 0) return a.avIndex;
    if (a.kind == "vanilla") { a.avIndex = a.vanillaIndex; return a.avIndex; }
    auto* list = RE::ActorValueList::GetSingleton();
    if (!ListExtended(list)) return -1;  // AVG list not up yet; retry later
    const auto total = static_cast<std::uint32_t>(RE::ActorValue::kTotal);
    for (std::uint32_t av = total; av < total + 64; ++av) {
        const char* name = RE::ActorValueList::GetActorValueName(static_cast<RE::ActorValue>(av));
        if (name && a.avgName == name) {
            a.avIndex = static_cast<std::int32_t>(av);
            Log(std::format("[DAF Hud] resolved {} ({}) -> index {} by name", a.id, a.avgName, av));
            return a.avIndex;
        }
    }
    return -1;
}

bool GetHudBase(RE::HUDMenu* menu, RE::GFxValue& base) {
    if (!menu || !menu->uiMovie) return false;
    RE::GFxValue root;
    if (!menu->uiMovie->GetVariable(&root, "_root")) return false;
    return Child(root, "HUDMovieBaseInstance", base);
}
bool FindMeter(RE::GFxValue& clone, RE::GFxValue& meter, std::string& meterName) {
    for (const char* m : {"HealthMeter_mc", "MagickaMeter_mc", "StaminaMeter_mc"}) {
        if (Child(clone, m, meter)) { meterName = m; return true; }
    }
    bool found = false;
    clone.VisitMembers([&](const char* name, const RE::GFxValue& val) {
        if (!found && name && std::string_view(name).ends_with("Meter_mc") && val.IsDisplayObject()) {
            meter = val; meterName = name; found = true;
        }
    });
    return found;
}

// Best-effort tint: AS2 Color transform multipliers on the meter clip only.
// Channel multipliers preserve the gradient (unlike setRGB, which flattens).
void ApplyTint(RE::HUDMenu* menu, RE::GFxValue& meter, const BarAttr& a) {
    if (a.color.size() != 7 || a.color[0] != '#') return;
    auto hex = [&](int i) { return std::stoi(a.color.substr(i, 2), nullptr, 16); };
    double r = hex(1) / 255.0, g = hex(3) / 255.0, b = hex(5) / 255.0;
    // Source art is the magicka (blue) meter when cloneFrom=magicka; multipliers
    // below map that blue gradient toward the configured color.
    double ra = r * 110.0, ga = g * 190.0, ba = b * 45.0;
    auto* movie = menu->uiMovie.get();
    RE::GFxValue colorObj;
    std::array<RE::GFxValue, 1> cargs{meter};
    movie->CreateObject(&colorObj, "Color", cargs.data(), 1);
    if (!colorObj.IsObject()) { Log("[DAF Hud] WARNING: Color object creation failed, tint skipped"); return; }
    RE::GFxValue tf;
    movie->CreateObject(&tf);
    tf.SetMember("ra", RE::GFxValue(ra));
    tf.SetMember("rb", RE::GFxValue(0.0));
    tf.SetMember("ga", RE::GFxValue(ga));
    tf.SetMember("gb", RE::GFxValue(0.0));
    tf.SetMember("ba", RE::GFxValue(ba));
    tf.SetMember("bb", RE::GFxValue(0.0));
    tf.SetMember("aa", RE::GFxValue(100.0));
    tf.SetMember("ab", RE::GFxValue(0.0));
    std::array<RE::GFxValue, 1> targs{tf};
    bool ok = colorObj.Invoke("setTransform", nullptr, targs.data(), 1);
    Log(std::format("[DAF Hud] tint {} color={} transform ra={:.0f} ga={:.0f} ba={:.0f} ok={}",
                    a.id, a.color, ra, ga, ba, ok));
}

std::uint64_t g_frame = 0;
bool g_inGame = false;  // bar driving gate (CTD 11:50 during load)
// 17 Dec 2026: the gate only opened on kPostLoadGame/kNewGame,
// so entering by coc (no post load, measured live: 'HUD Menu' opened 08:32
// with no pre/post load in the log) left every bar silently off for the
// whole session while the Writer level-up box worked. The gate now also
// opens when a bar menu opens, or on the HUD AdvanceMovie retry, as soon as
// the player is present in a cell and a non-vanilla AV resolves. kPreLoadGame
// still pauses driving until kPostLoadGame, and returning to the Main Menu
// resets the gate, so a failed load cannot leave g_preLoad stuck on.
bool g_preLoad = false;
bool TryEnableBarDriving(const char* why, bool denuncia) {
    if (g_inGame) return true;
    static std::string lastDenuncia;
    auto fail = [&](const char* reason) {
        if (denuncia && lastDenuncia != reason) {
            lastDenuncia = reason;
            Log(std::format("[DAF Hud] WARNING: bar menu opened with bar driving OFF ({}), cannot enable yet: {}",
                            why, reason));
        }
        return false;
    };
    if (g_preLoad) return fail("save load in progress (pre load, waiting post load)");
    if (g_bars.empty() && g_attrs.empty()) LoadBars(true);
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->AsActorValueOwner()) return fail("player not present");
    if (!player->GetParentCell()) return fail("player not in a cell yet");
    bool anyAvg = false, anyResolved = false;
    for (auto& a : g_bars) {
        if (a.kind == "vanilla") continue;
        anyAvg = true;
        if (ResolveAV(a) >= 0) { anyResolved = true; break; }
    }
    if (anyAvg && !anyResolved) return fail("no non-vanilla AV resolved yet");
    g_inGame = true;
    lastDenuncia.clear();
    Log(std::format("[DAF Hud] bar driving enabled via {} (no post load needed)", why));
    return true;
}
// Apply main.width/height to a clone, or restore its inherited size when
// they are 0. The clone's unscaled size/scale are stashed on the clone at
// creation, so reapplying never feeds on its own output.
void ApplyCloneSize(RE::GFxValue& clone, const BarAttr& a) {
    double origW = OrigNum(clone, "dafOrigW", MemberNum(clone, "_width"));
    double origH = OrigNum(clone, "dafOrigH", MemberNum(clone, "_height"));
    double origXS = OrigNum(clone, "dafOrigXS", MemberNum(clone, "_xscale", 100));
    double origYS = OrigNum(clone, "dafOrigYS", MemberNum(clone, "_yscale", 100));
    clone.SetMember("_xscale", RE::GFxValue(
        a.main.width > 0 && origW > 0 ? origXS * a.main.width / origW : origXS));
    clone.SetMember("_yscale", RE::GFxValue(
        a.main.height > 0 && origH > 0 ? origYS * a.main.height / origH : origYS));
}
void EnsureClone(RE::HUDMenu* menu, BarAttr& a, const RE::GFxValue& base,
                 double targetX, double targetY) {
    std::string cloneName = "DAFBar_" + a.id;
    RE::GFxValue clone;
    if (Child(base, cloneName.c_str(), clone)) {
        // Idempotent: one clone only, but re-apply configured position/scale
        // so a JSON hot-reload moves the existing bar instead of duplicating.
        clone.SetMember("_x", RE::GFxValue(targetX));
        clone.SetMember("_y", RE::GFxValue(targetY));
        ApplyCloneSize(clone, a);
        if (a.tintedColor != a.color) {
            RE::GFxValue meter; std::string meterName;
            if (FindMeter(clone, meter, meterName)) ApplyTint(menu, meter, a);
            a.tintedColor = a.color;
        }
        return;
    }
    RE::GFxValue src;
    if (!Child(base, WrapperName(a.cloneFrom), src)) {
        Log(std::format("[DAF Hud] WARNING: clone source wrapper {} not found", WrapperName(a.cloneFrom)));
        return;
    }
    RE::GFxValue depthVal;
    double srcDepth = 0;
    if (src.Invoke("getDepth", &depthVal) && depthVal.IsNumber()) srcDepth = depthVal.GetNumber();
    double depth = srcDepth + 50 + a.order * 10;
    std::array<RE::GFxValue, 2> args{RE::GFxValue(cloneName.c_str()), RE::GFxValue(depth)};
    RE::GFxValue result;
    bool ok = src.Invoke("duplicateMovieClip", &result, args.data(), 2);
    if (!Child(base, cloneName.c_str(), clone)) {
        Log(std::format("[DAF Hud] WARNING: duplicateMovieClip {} ok={} but clone not in tree", cloneName, ok));
        return;
    }
    clone.SetMember("_x", RE::GFxValue(targetX));
    clone.SetMember("_y", RE::GFxValue(targetY));
    ApplyCloneSize(clone, a);  // stashes inherited size, then applies config
    clone.SetMember("_visible", RE::GFxValue(true));
    RE::GFxValue meter; std::string meterName;
    bool hasMeter = FindMeter(clone, meter, meterName);
    if (hasMeter) ApplyTint(menu, meter, a);
    a.tintedColor = a.color;
    a.cloneLogged = true;
    Log(std::format("[DAF Hud] injected bar {} clone={} from={} anchor={} mode={} depth={:.0f} pos=({:.1f},{:.1f}) size=({}x{}) meter={} fade={}",
                    a.id, cloneName, WrapperName(a.cloneFrom), WrapperName(a.main.anchor),
                    a.main.mode, depth,
                    MemberNum(clone, "_x"), MemberNum(clone, "_y"),
                    MemberStr(clone, "_width"), MemberStr(clone, "_height"),
                    hasMeter ? meterName : "NOT FOUND", a.visibility));
}

std::set<std::string> g_layoutLogged;
void LogLayoutOnce(const std::string& line) {
    if (g_layoutLogged.insert(line).second) Log(line);
}
void RecordMainEffective(BarAttr& a, const RE::GFxValue* clip) {
    nlohmann::json obj;
    obj["visible"] = a.main.visible;
    obj["mode"] = a.main.mode;
    obj["anchor"] = a.main.anchor;
    obj["offsetX"] = Round1(a.main.offsetX);
    obj["offsetY"] = Round1(a.main.offsetY);
    if (clip) {
        obj["x"] = Round1(MemberNum(*clip, "_x"));
        obj["y"] = Round1(MemberNum(*clip, "_y"));
        obj["width"] = Round1(MemberNum(*clip, "_width"));
        obj["height"] = Round1(MemberNum(*clip, "_height"));
        obj["scaleX"] = Round3(MemberNum(*clip, "_xscale", 100) / 100.0);
        obj["scaleY"] = Round3(MemberNum(*clip, "_yscale", 100) / 100.0);
    } else {
        obj["width"] = Round1(a.main.width);
        obj["height"] = Round1(a.main.height);
    }
    RecordEffective(a.id, "main", obj, a.color, a.kind, a.vanillaIndex);
}
// Blocked-action feedback (Writer feedback.json): a shout the pool could
// not pay flashes the source bar, the same signal vanilla gives with a
// blinking meter. Polled a few times a second; seq change starts it.
long long g_feedbackSeq = -1;
void PollFeedback() {
    std::ifstream f(
        "Data/SKSE/Plugins/DynamicAttributes/feedback.json");
    if (!f) return;
    try {
        nlohmann::json j = nlohmann::json::parse(f);
        long long seq = j.value("seq", -1LL);
        if (seq == g_feedbackSeq) return;
        bool first = g_feedbackSeq < 0;
        g_feedbackSeq = seq;
        if (first) {
            // Stale file from an earlier session is ignored, but a file
            // written seconds ago is the first real feedback of this
            // session (it did not exist when polling started).
            std::error_code ec;
            auto mt = std::filesystem::last_write_time(
                "Data/SKSE/Plugins/DynamicAttributes/feedback.json", ec);
            if (ec) return;
            auto age = std::chrono::duration_cast<std::chrono::seconds>(
                           std::filesystem::file_time_type::clock::now() - mt)
                           .count();
            if (age > 15) return;
        }
        std::string attr = j.value("attribute", std::string(""));
        double now = std::chrono::duration<double>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
        for (auto& a : g_bars)
            if (a.id == attr || a.avgName == attr) {
                a.flashUntil = now + 0.9;
                Log(std::format("[DAF Hud] bar {} flash (feedback seq={} "
                                "reason={} cost={:.2f} current={:.2f})",
                                a.id, seq,
                                j.value("reason", std::string("")),
                                j.value("cost", 0.0),
                                j.value("current", 0.0)));
            }
    } catch (...) {
    }
}
void UpdateBars(RE::HUDMenu* menu, float interval) {
    if (!g_inGame && (g_frame % 60) == 0) TryEnableBarDriving("HUD AdvanceMovie retry", false);
    if (g_bars.empty() || !g_inGame) return;
    if ((g_frame % 10) == 0) PollFeedback();
    RE::GFxValue base;
    if (!GetHudBase(menu, base)) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* owner = player ? player->AsActorValueOwner() : nullptr;
    // Main auto layout: visible auto clones stack above their anchor in
    // order; the first sits at anchor+offset, each next one bar-height+gap
    // higher. Manual clones and native wrappers use anchor+offset directly.
    // stackAbove[id] is the extra upward displacement for auto clones.
    std::map<std::string, double> stackAbove;
    {
        std::map<std::string, std::vector<BarAttr*>> byAnchor;
        for (auto& a : g_bars)
            if (a.kind != "vanilla" && a.main.visible && a.main.mode == "auto")
                byAnchor[a.main.anchor].push_back(&a);
        for (auto& [anchor, bars] : byAnchor) {
            std::sort(bars.begin(), bars.end(), [](const BarAttr* x, const BarAttr* y) {
                if (x->order != y->order) return x->order < y->order;
                return x->id < y->id;
            });
            double above = 0;
            std::string cells;
            for (auto* a : bars) {
                stackAbove[a->id] = above;
                cells += std::format(" {}[above={:.0f}]", a->id, above);
                RE::GFxValue clone;
                double h = a->main.height;
                if (h <= 0 && Child(base, ("DAFBar_" + a->id).c_str(), clone))
                    h = MemberNum(clone, "_height");
                above += std::max(h, 18.0) + 6.0;
            }
            LogLayoutOnce(std::format("[DAF Hud] main layout anchor={} autoStack={} cells:{}",
                                      anchor, bars.size(), cells));
        }
    }
    for (auto& a : g_bars) {
        RE::GFxValue anchor;
        bool haveAnchor = Child(base, WrapperName(a.main.anchor), anchor);
        double anchorX = haveAnchor ? MemberNum(anchor, "_x") : 0;
        double anchorY = haveAnchor ? MemberNum(anchor, "_y") : 0;
        double above = 0;
        if (auto it = stackAbove.find(a.id); it != stackAbove.end()) above = it->second;
        double targetX = anchorX + a.main.offsetX;
        double targetY = anchorY + a.main.offsetY - above;
        if (a.kind == "vanilla") {
            // Native wrapper: only touch it when hidden or manual. In auto
            // the game owns its position/fade; restore once if we moved it.
            RE::GFxValue wrap;
            if (!Child(base, NativeWrapperName(a.vanillaIndex), wrap)) continue;
            std::string key = std::string("dafMainO_") + NativeWrapperName(a.vanillaIndex);
            double origX = OrigNum(base, key + "_x", MemberNum(wrap, "_x"));
            double origY = OrigNum(base, key + "_y", MemberNum(wrap, "_y"));
            double origW = OrigNum(base, key + "_w", MemberNum(wrap, "_width"));
            double origH = OrigNum(base, key + "_h", MemberNum(wrap, "_height"));
            double origXS = OrigNum(base, key + "_xs", MemberNum(wrap, "_xscale", 100));
            double origYS = OrigNum(base, key + "_ys", MemberNum(wrap, "_yscale", 100));
            if (!a.main.visible) {
                wrap.SetMember("_visible", RE::GFxValue(false));
                wrap.SetMember("_alpha", RE::GFxValue(0.0));
                a.mainMoved = true;
            } else if (a.main.mode == "manual") {
                wrap.SetMember("_x", RE::GFxValue(origX + a.main.offsetX));
                wrap.SetMember("_y", RE::GFxValue(origY + a.main.offsetY));
                wrap.SetMember("_xscale", RE::GFxValue(
                    a.main.width > 0 && origW > 0 ? origXS * a.main.width / origW : origXS));
                wrap.SetMember("_yscale", RE::GFxValue(
                    a.main.height > 0 && origH > 0 ? origYS * a.main.height / origH : origYS));
                a.mainMoved = true;
            } else if (a.mainMoved) {
                wrap.SetMember("_x", RE::GFxValue(origX));
                wrap.SetMember("_y", RE::GFxValue(origY));
                wrap.SetMember("_xscale", RE::GFxValue(origXS));
                wrap.SetMember("_yscale", RE::GFxValue(origYS));
                // Hand visibility back to the game fade from a shown state,
                // in case it only writes _visible on change.
                wrap.SetMember("_visible", RE::GFxValue(true));
                wrap.SetMember("_alpha", RE::GFxValue(100.0));
                a.mainMoved = false;
                Log(std::format("[DAF Hud] main {} native wrapper restored to ({:.0f},{:.0f})",
                                a.id, origX, origY));
            }
            if ((g_frame % 30) == 0) RecordMainEffective(a, &wrap);
            continue;
        }
        if (!a.main.visible) {
            // Independent of skills: hide the clone, keep it for re-show.
            RE::GFxValue clone;
            bool haveClone = Child(base, ("DAFBar_" + a.id).c_str(), clone);
            if (haveClone) {
                clone.SetMember("_alpha", RE::GFxValue(0.0));
                clone.SetMember("_visible", RE::GFxValue(false));
            }
            a.alpha = 0;
            if ((g_frame % 30) == 0) RecordMainEffective(a, haveClone ? &clone : nullptr);
            continue;
        }
        if ((g_frame % 30) == 0) EnsureClone(menu, a, base, targetX, targetY);
        std::string cloneName = "DAFBar_" + a.id;
        RE::GFxValue clone;
        if (!Child(base, cloneName.c_str(), clone)) continue;
        clone.SetMember("_x", RE::GFxValue(targetX));
        clone.SetMember("_y", RE::GFxValue(targetY));
        if ((g_frame % 30) == 0) RecordMainEffective(a, &clone);
        std::int32_t av = ResolveAV(a);
        if (av < 0 || !owner || !player) continue;
        auto actorValue = static_cast<RE::ActorValue>(av);
        if (owner->GetBaseActorValue(actorValue) <= 0.0f) continue;  // not applied yet
        float cur = owner->GetActorValue(actorValue);
        float damage = player->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kDamage, actorValue);
        float max = cur - damage;  // same maximum the vanilla meter uses
        double pct = max > 0.0f ? std::clamp(static_cast<double>(cur) / max * 100.0, 0.0, 100.0) : 100.0;
        RE::GFxValue meter; std::string meterName;
        double meterFrame = -1, meterFrames = -1;
        if (FindMeter(clone, meter, meterName)) {
            std::array<RE::GFxValue, 1> args{RE::GFxValue(pct)};
            // SetTargetPercent removed (19 Dec 2026): it fought the
            // direct SetPercent + timeline drive below.
            meter.Invoke("SetPercent", nullptr, args.data(), 1);
            // Clone of a wrapper: the component may not be initialised, so also
            // drive the meter timeline directly, with the native Full/Empty
            // label mapping (not _totalframes, ).
            double total = MemberNum(meter, "_totalframes", 0);
            DriveMeterTimeline(meter, pct);
            meterFrame = MemberNum(meter, "_currentframe", -1);
            meterFrames = total;
        }
        // Visibility: inherit the anchor wrapper fade; whenNotFull adds our fade.
        double wrapAlpha = 100.0; bool wrapVisible = true;
        if (Child(base, WrapperName(a.main.anchor), anchor)) {
            wrapAlpha = MemberNum(anchor, "_alpha", 100.0);
            wrapVisible = MemberBool(anchor, "_visible", true);
        }
        // Vanilla wrapper _visible=false while faded/sheated; gating on it hid
        // the bar exactly when damaged with weapon sheathed (measured 12:12).
        // whenNotFull: show on damage regardless, fade when full.
        // always: inherit the wrapper fade state.
        double target;
        if (a.visibility == "whenNotFull") target = pct >= 99.5 ? 0.0 : 100.0;
        else target = wrapVisible ? wrapAlpha : 0.0;
        double step = 220.0 * std::max(interval, 0.001f);  // alpha points per second
        if (a.alpha < target) a.alpha = std::min(target, a.alpha + step);
        else if (a.alpha > target) a.alpha = std::max(target, a.alpha - step);
        double nowSec = std::chrono::duration<double>(
                            std::chrono::steady_clock::now()
                                .time_since_epoch())
                            .count();
        if (nowSec < a.flashUntil) {
            // Blocked-action blink: hard on/off, always visible.
            a.alpha = std::fmod(nowSec * 5.0, 2.0) < 1.0 ? 100.0 : 20.0;
        }
        clone.SetMember("_alpha", RE::GFxValue(a.alpha));
        clone.SetMember("_visible", RE::GFxValue(a.alpha > 1.0));
        if ((g_frame % 600) == 0)
            Log(std::format("[DAF Hud] bar {} av={} cur={:.2f} max={:.2f} pct={:.1f} alpha={:.0f} wrapAlpha={:.0f} wrapVisible={} pos=({:.1f},{:.1f}) meterFrame={:.0f}/{:.0f}",
                            a.id, av, cur, max, pct, a.alpha, wrapAlpha, wrapVisible,
                            MemberNum(clone, "_x"), MemberNum(clone, "_y"), meterFrame, meterFrames));
    }
}


// ---- Bottom bar of the menus (second cut, front 2) ------------------------
// Two live surfaces share the three vanilla pools:
//  * StatsMenu: BottomBarInstance/BottomBarPlayerInfoInstance/
//    PlayerInfoCardInstance with Magicka/Health/Stamina label+value+meter
//    clips (labels are $MAGICKA/$HEALTH/$STAMINA html text in the SWF).
//  * Inventory/Magic/Barter/Container/Crafting/Gift: skyui/bottombar.swf
//    loaded as bottomBar, playerInfoCard with HealthRect/MagickaRect/
//    StaminaRect meter clips and no attribute labels/values of its own.
// We inject into the live tree after the installed menu mods applied:
// rename vanilla labels to the configured displayName, clone the magicka
// group for every extra attribute, tint it with the configured color, drive
// its meter frame and value, and re-layout the visible auto groups in cells
// inside the span the vanilla three occupied (parametric in N, never fixed
// at 4; see ComputeCellLayout). skills.visible=false removes a group from
// the flow and hides it; skills.mode=manual leaves the flow and offsets
// from its would-be cell while autos redistribute. Idempotent: clones/text
// fields are created once by name and repositioned on reapply, menu reopen
// and JSON hot-reload. Measured geometry is snapshotted to
// hud-effective.json for the Editor.
std::set<std::string> g_bottomLogged;
std::map<std::string, std::chrono::steady_clock::time_point> g_dumpFirst;

std::string Upper(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}
std::string ReplaceCI(std::string s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;
    std::string low = Upper(s), flow = Upper(from);
    std::size_t pos = 0;
    while ((pos = low.find(flow, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        low.replace(pos, from.size(), Upper(to));
        pos += to.size();
    }
    return s;
}
std::string HtmlEscape(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else out += c;
    }
    return out;
}
std::string VanillaName(int index) {
    if (index == 24) return "Health";
    if (index == 25) return "Magicka";
    if (index == 26) return "Stamina";
    return "";
}
std::string DisplayOf(const BottomAttr& a) {
    if (!a.displayName.empty()) return a.displayName;
    if (a.kind == "vanilla" && !VanillaName(a.vanillaIndex).empty()) return VanillaName(a.vanillaIndex);
    if (!a.id.empty()) {
        std::string s = a.id;
        s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
        return s;
    }
    return a.avgName;
}
std::int32_t ResolveBottomAV(BottomAttr& a) {
    if (a.avIndex >= 0) return a.avIndex;
    if (a.kind == "vanilla") { a.avIndex = a.vanillaIndex; return a.avIndex; }
    auto* list = RE::ActorValueList::GetSingleton();
    if (!ListExtended(list)) return -1;
    const auto total = static_cast<std::uint32_t>(RE::ActorValue::kTotal);
    for (std::uint32_t av = total; av < total + 64; ++av) {
        const char* name = RE::ActorValueList::GetActorValueName(static_cast<RE::ActorValue>(av));
        if (name && a.avgName == name) {
            a.avIndex = static_cast<std::int32_t>(av);
            Log(std::format("[DAF Hud] bottom: resolved {} ({}) -> index {} by name", a.id, a.avgName, av));
            return a.avIndex;
        }
    }
    return -1;
}
struct PoolValue { float cur = 0, max = 0, pct = 100; std::string color = "#FFFFFF"; bool ok = false; };
PoolValue ReadPool(BottomAttr& a) {
    PoolValue v;
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* owner = player ? player->AsActorValueOwner() : nullptr;
    std::int32_t av = ResolveBottomAV(a);
    if (av < 0 || !owner || !player) return v;
    auto actorValue = static_cast<RE::ActorValue>(av);
    if (owner->GetBaseActorValue(actorValue) <= 0.0f && a.kind != "vanilla") return v;
    v.cur = owner->GetActorValue(actorValue);
    float damage = player->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kDamage, actorValue);
    v.max = v.cur - damage;  // same maximum UpdatePlayerInfo/SetPlayerInfo use
    v.pct = v.max > 0.0f ? std::clamp(v.cur / v.max * 100.0f, 0.0f, 100.0f) : 100.0f;
    // Same color rule as the vanilla bottom bar (function 52059 in the
    // disassembly): drained red, fortified green, otherwise white.
    float perm = owner->GetPermanentActorValue(actorValue);
    if (v.cur < perm + damage - 0.5f) v.color = "#FF0000";
    else if (v.cur > perm + damage + 0.5f) v.color = "#189515";
    v.ok = true;
    return v;
}
std::string ValueText(const PoolValue& v) {
    return std::format("{}/{}", static_cast<int>(std::floor(v.cur + 0.001f)),
                       static_cast<int>(std::floor(v.max + 0.001f)));
}

// Recursive live-tree search by clip name. Skips _parent/_root/prototype so
// the walk cannot cycle; depth is small because bottom bars sit shallow.
bool FindByName(const RE::GFxValue& node, const std::string& name, int depth,
                RE::GFxValue& out, std::string& path, const std::string& here) {
    if (depth < 0) return false;
    bool found = false;
    node.VisitMembers([&](const char* member, const RE::GFxValue& val) {
        if (found || !member) return;
        std::string m = member;
        if (m == name && (val.IsDisplayObject() || val.IsObject()) && !val.IsUndefined()) {
            out = val; path = here + "." + m; found = true; return;
        }
        if (m.starts_with("_") || m == "prototype" || m.starts_with("daf")) return;
        if ((val.IsDisplayObject() || val.IsObject()) && !val.IsUndefined())
            found = FindByName(val, name, depth - 1, out, path, here + "." + m);
    });
    return found;
}
bool FindClip(const RE::GFxValue& root, const std::string& name, RE::GFxValue& out, std::string& path) {
    if (Child(root, name.c_str(), out)) { path = "_root." + name; return true; }
    return FindByName(root, name, 6, out, path, "_root");
}
bool BoundsOf(RE::GFxValue& clip, RE::GFxValue& parent,
              double& xMin, double& xMax, double& yMin, double& yMax) {
    std::array<RE::GFxValue, 1> args{parent};
    RE::GFxValue b;
    if (!clip.Invoke("getBounds", &b, args.data(), 1) || !b.IsObject()) return false;
    xMin = MemberNum(b, "xMin", 1e9); xMax = MemberNum(b, "xMax", -1e9);
    yMin = MemberNum(b, "yMin", 1e9); yMax = MemberNum(b, "yMax", -1e9);
    return xMax > xMin && xMin < 1e8;
}
void ApplyTintMovie(RE::GFxMovieView* movie, RE::GFxValue& meter,
                    const std::string& color, const std::string& id) {
    if (!movie || color.size() != 7 || color[0] != '#') return;
    if (MemberStr(meter, "dafTintedColor") == color) return;  // idempotent reapplies
    meter.SetMember("dafTintedColor", RE::GFxValue(color.c_str()));
    auto hex = [&](int i) { return std::stoi(color.substr(i, 2), nullptr, 16); };
    double r = hex(1) / 255.0, g = hex(3) / 255.0, b = hex(5) / 255.0;
    double ra = r * 110.0, ga = g * 190.0, ba = b * 45.0;  // same mapping as the HUD bar
    RE::GFxValue colorObj;
    std::array<RE::GFxValue, 1> cargs{meter};
    movie->CreateObject(&colorObj, "Color", cargs.data(), 1);
    if (!colorObj.IsObject()) { Log("[DAF Hud] WARNING: bottom Color object failed, tint skipped"); return; }
    RE::GFxValue tf;
    movie->CreateObject(&tf);
    tf.SetMember("ra", RE::GFxValue(ra)); tf.SetMember("rb", RE::GFxValue(0.0));
    tf.SetMember("ga", RE::GFxValue(ga)); tf.SetMember("gb", RE::GFxValue(0.0));
    tf.SetMember("ba", RE::GFxValue(ba)); tf.SetMember("bb", RE::GFxValue(0.0));
    tf.SetMember("aa", RE::GFxValue(100.0)); tf.SetMember("ab", RE::GFxValue(0.0));
    std::array<RE::GFxValue, 1> targs{tf};
    bool ok = colorObj.Invoke("setTransform", nullptr, targs.data(), 1);
    Log(std::format("[DAF Hud] bottom tint {} color={} ra={:.0f} ga={:.0f} ba={:.0f} ok={}",
                    id, color, ra, ga, ba, ok));
}
// Drive a cloned meter by its timeline (Full -> Empty labels), the same
// way the HUD bar clone is driven; the component object is not cloned.
bool DriveMeterClip(RE::GFxValue& holder, double pct) {
    RE::GFxValue meter;
    std::string path;
    for (const char* n : {"MagickaMeter_mc", "HealthMeter_mc", "StaminaMeter_mc", "Meter_mc"}) {
        if (Child(holder, n, meter) || FindByName(holder, n, 3, meter, path, "")) break;
        meter = RE::GFxValue();
    }
    if (!meter.IsDisplayObject() && !meter.IsObject()) {
        // Inventory rects may BE the meter timeline, with no inner Meter_mc.
        if (MemberNum(holder, "_totalframes", 0) > 1) meter = holder;
        else return false;
    }
    // Native Meter.SetPercent mapping via Full/Empty labels; using
    // _totalframes here drained the clone bright fill below pct because
    // the magicka sprite runs 324 frames with Empty at 200 ().
    return DriveMeterTimeline(meter, pct);
}
// one geometry per cell, idempotent reapply.
// - Depth is a FIXED slot per attribute (600 + 2*slot label, +1 value),
//   never getNextHighestDepth()+10: that recreated the extra fields on
//   every menu open (group loop created at depth 10..65, below the cover,
//   layout removed and recreated at 511,522,... measured in the HUD log
//   23:32/23:41/00:02) and each creation pushed the next one +11.
// - Creation width/height come from the native template geometry stashed
//   on the card, height with headroom (kTextHeadroom), never from the
//   field itself and never from a floor: the old max(templH,20) with the
//   extra field as its own template froze DAFValue_vigor at height 20
//   against the native 29.5, clipping the digit tops.
// - An existing field is kept as-is (only htmlText updates). Recreation
//   happens at most once per desired geometry/depth signature, guarded
//   by a marker on the parent, so a Scaleform auto-adjust of _height
//   after htmlText can never turn reapply into a recreate loop.
constexpr double kTextHeadroom = 1.4;
double FieldDepth(RE::GFxValue& field) {
    RE::GFxValue dv;
    if (field.Invoke("getDepth", &dv) && dv.IsNumber()) return dv.GetNumber();
    return -99999;
}
RE::GFxValue EnsureTextField(RE::GFxValue& parent, const std::string& name,
                             double depth, double createW, double createH,
                             const std::string& html) {
    std::string geoKey = "dafGeo_" + name;
    std::string geoSig = std::format("{:.1f}x{:.1f}@{:.0f}", createW, createH, depth);
    RE::GFxValue tf;
    if (Child(parent, name.c_str(), tf) || parent.GetMember(name.c_str(), &tf)) {
        if (tf.IsDisplayObject() || tf.IsObject()) {
            double curDepth = FieldDepth(tf);
            bool sigTried = MemberStr(parent, geoKey.c_str()) == geoSig;
            if (sigTried || (curDepth >= 400 && std::abs(curDepth - depth) < 0.5)) {
                parent.SetMember(geoKey.c_str(), RE::GFxValue(geoSig.c_str()));
                tf.SetMember("htmlText", RE::GFxValue(html.c_str()));
                return tf;
            }
            // Below the cover, or geometry/depth from an older build in
            // this same movie instance: remove once, recreate at the
            // fixed slot below. The marker set after creation makes
            // every later reapply keep the field, depth stable.
            tf.Invoke("removeTextField", nullptr, nullptr, 0);
            tf = RE::GFxValue();
        }
    }
    std::array<RE::GFxValue, 6> args{RE::GFxValue(name.c_str()), RE::GFxValue(depth),
        RE::GFxValue(0.0), RE::GFxValue(0.0),
        RE::GFxValue(createW), RE::GFxValue(createH)};
    RE::GFxValue created;
    bool ok = parent.Invoke("createTextField", &created, args.data(), 6);
    if (!parent.GetMember(name.c_str(), &tf) || (!tf.IsDisplayObject() && !tf.IsObject())) {
        Log(std::format("[DAF Hud] WARNING: createTextField {} ok={} but not in tree", name, ok));
        return RE::GFxValue();
    }
    tf.SetMember("html", RE::GFxValue(true));
    tf.SetMember("selectable", RE::GFxValue(false));
    tf.SetMember("embedFonts", RE::GFxValue(true));
    tf.SetMember("multiline", RE::GFxValue(false));
    tf.SetMember("wordWrap", RE::GFxValue(false));
    tf.SetMember("htmlText", RE::GFxValue(html.c_str()));
    parent.SetMember(geoKey.c_str(), RE::GFxValue(geoSig.c_str()));
    Log(std::format("[DAF Hud] bottom created text field {} depth={:.0f} (wanted {:.0f}) create={:.1f}x{:.1f} h={:.1f} textH={:.1f}",
                    name, FieldDepth(tf), depth, createW, createH,
                    MemberNum(tf, "_height"), MemberNum(tf, "textHeight")));
    return tf;
}
// Value html from the native template itself: replace the template's
// number run and colour, preserving face/size/leading/textformat. The
// old hand-built html dropped the native leading, which put the extra
// attribute's digits against the field top (clipped) while the vanilla
// values, copied from native html, were fine.
std::string ValueHtmlFromTemplate(const std::string& tmpl, const std::string& value,
                                  const std::string& color) {
    std::string out = tmpl;
    auto cpos = out.find("color=\"");
    if (cpos != std::string::npos) {
        auto cend = out.find('"', cpos + 7);
        if (cend != std::string::npos) out.replace(cpos + 7, cend - (cpos + 7), color);
    }
    std::size_t i = 0;
    while (i < out.size()) {
        if (out[i] == '<') {  // skip tags, digits inside attributes are not the value
            auto gt = out.find('>', i);
            if (gt == std::string::npos) break;
            i = gt + 1;
            continue;
        }
        if (out[i] >= '0' && out[i] <= '9') {
            std::size_t j = i;
            while (j < out.size() && ((out[j] >= '0' && out[j] <= '9') || out[j] == '/')) ++j;
            out.replace(i, j - i, value);
            return out;
        }
        ++i;
    }
    return "";  // no number in template: caller falls back to built html
}
std::string FontAttr(const std::string& html, const std::string& attr, const std::string& fallback) {
    // GFx normalizes htmlText to uppercase tags/attrs (SIZE="20"), while
    // we write lowercase. Search case-insensitively or size reads as 0.
    std::string lower = html;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    std::string key = attr + "=\"";
    auto pos = lower.find(key);
    if (pos == std::string::npos) return fallback;
    pos += key.size();
    auto end = html.find('"', pos);
    if (end == std::string::npos) return fallback;
    return html.substr(pos, end - pos);
}

// GFx textWidth under-reports for our created fields (measured 20 Dec
// 2026: "3350/3350" rendered wider than its slot, no shrink triggered,
// digits clipped under the meter, while vanilla Health/Stamina shrank).
// Floor the measured width with a per-character estimate from the html
// font size, so long numbers shrink like vanilla and short ones do not.
double EffectiveTextWidth(RE::GFxValue& field) {
    double tw = MemberNum(field, "textWidth", 0);
    std::string text = MemberStr(field, "text");
    double size = 0;
    try { size = std::stod(FontAttr(MemberStr(field, "htmlText"), "size", "0")); } catch (...) {}
    if (size <= 0 || text.empty()) return tw;
    double em = 0;
    for (char c : text) {
        if (c >= '0' && c <= '9') em += 0.52;
        else if (c == '/' || c == '.' || c == ',' || c == ':') em += 0.34;
        else if (c == ' ') em += 0.30;
        else if (c >= 'A' && c <= 'Z') em += 0.62;
        else em += 0.52;
    }
    return std::max(tw, em * size);
}
// 20 Dec 2026 prova: tw=89, field box internal 76.4, effectiveDesign
// 51.6 < slot 60.3, so scale shrink never fired and GFx clipped inside
// the field box. Shrinking _xscale cannot fix that: box and glyphs
// shrink together, ratio tw/box is invariant, clip persists. Vanilla
// shrinks the font inside the same box. Do the same for DAF-created
// fields (EnsureTextField resets html to full size every apply, so
// this is reversible when the number drops). Vanilla fields already
// shrink themselves and are never rewritten here.
bool ShrinkHtmlFont(RE::GFxValue& field, double ratio) {
    if (ratio >= 1.0 || ratio <= 0) return false;
    if (!MemberStr(field, "_name").starts_with("DAF")) return false;
    std::string html = MemberStr(field, "htmlText");
    // GFx returns SIZE="20" uppercase; lowercase search never matched,
    // fontRatio stayed 1.000 and the clip persisted (21:10 log).
    std::string lower = html;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    std::string key = "size=\"";
    auto pos = lower.find(key);
    if (pos == std::string::npos) return false;
    pos += key.size();
    auto end = html.find('"', pos);
    if (end == std::string::npos) return false;
    double size = 0;
    try { size = std::stod(html.substr(pos, end - pos)); } catch (...) { return false; }
    if (size <= 0) return false;
    // Integer size: GFx read back a decimal SIZE="16.6" as SIZE="12"
    // (pt conversion), shrinking far below vanilla. Floor keeps it
    // inside the box at vanilla-like size.
    html.replace(pos, end - pos, std::format("{:.0f}", std::floor(size * ratio)));
    field.SetMember("htmlText", RE::GFxValue(html.c_str()));
    return true;
}
void LogBottomOnce(const std::string& key, const std::string& msg) {
    if (g_bottomLogged.insert(key).second) Log(msg);
}
// Place a label/value field from the cell geometry: the field's native
// glyph centre (origH/2 from its top, the offset that aligns it with
// the native meter at scale 1) scaled by the cell scale lands exactly
// on the bar centre, at any N. The old code kept _y at the unscaled
// native top while the glyph offset shrank with _yscale, so the text
// block sat above the bar centre, worse as N grew. Creation height
// already carries headroom (EnsureTextField), so _width/_height are
// never set here: setting them would rewrite _xscale/_yscale.
// Width fit shrinks BOTH axes (the old code shrank only _xscale).
void FitTextField(RE::GFxValue& field, double x, double centerY,
                  double origH, double origXS, double origYS,
                  double scale, double slotW, double boxW = 0) {
    double xs = origXS * scale;
    double ys = origYS * scale;
    double tw = EffectiveTextWidth(field);
    double th0 = MemberNum(field, "textHeight", 0);
    double yOff = 0;
    if (tw > 0 && slotW > 0) {
        double effective = tw * xs / 100.0;
        // Font shrink to the field box first (clip cause), scale
        // shrink to the slot only if still too wide after that.
        if (boxW > 0 && effective > boxW &&
            ShrinkHtmlFont(field, (boxW * 0.98) / effective)) {
            effective = boxW * 0.98;
            // Glyphs anchor at the field top: a shrunk font sits high,
            // baseline above the vanilla numbers. Push down half the
            // lost text height so the glyph centre stays on centerY.
            double th1 = MemberNum(field, "textHeight", th0);
            if (th0 > th1 && th1 > 0) yOff = (th0 - th1) / 2.0 * (ys / 100.0);
        }
        if (effective > slotW) {
            double shrink = slotW / effective;
            xs *= shrink;
            ys *= shrink;
            yOff *= shrink;
        }
    }
    field.SetMember("_x", RE::GFxValue(x));
    field.SetMember("_y", RE::GFxValue(centerY - (origH / 2.0) * (ys / 100.0) + yOff));
    field.SetMember("_xscale", RE::GFxValue(xs));
    field.SetMember("_yscale", RE::GFxValue(ys));
    field.SetMember("_visible", RE::GFxValue(true));
}
void RecordBottomEffective(const BottomAttr& a, const char* surface, bool visible,
                           double cellX, double cellW, double scale,
                           double meterX, double meterY, double meterW, double meterH) {
    nlohmann::json obj;
    obj["visible"] = visible;
    obj["mode"] = a.skills.mode;
    obj["order"] = a.skills.order;
    obj["offsetX"] = Round1(a.skills.offsetX);
    obj["offsetY"] = Round1(a.skills.offsetY);
    obj["cellX"] = Round1(cellX);
    obj["cellWidth"] = Round1(cellW);
    obj["scale"] = Round3(scale);
    obj["x"] = Round1(meterX);
    obj["y"] = Round1(meterY);
    obj["width"] = Round1(meterW);
    obj["height"] = Round1(meterH);
    RecordEffective(a.id, surface, obj, a.color, a.kind, a.vanillaIndex);
}


void DumpClip(RE::GFxValue& clip, RE::GFxValue& parent, const std::string& path, int depth) {
    double xMin=0,xMax=0,yMin=0,yMax=0;
    bool hasB = BoundsOf(clip, parent, xMin, xMax, yMin, yMax);
    Log(std::format("[DAF Hud] dump {} x={:.1f} y={:.1f} w={:.1f} h={:.1f} xs={:.1f} ys={:.1f} vis={} alpha={:.0f} bounds={} tw={:.1f}",
        path, MemberNum(clip,"_x"), MemberNum(clip,"_y"), MemberNum(clip,"_width"), MemberNum(clip,"_height"),
        MemberNum(clip,"_xscale",100), MemberNum(clip,"_yscale",100), MemberBool(clip,"_visible",true),
        MemberNum(clip,"_alpha",100),
        hasB ? std::format("{:.1f}..{:.1f}/{:.1f}..{:.1f}",xMin,xMax,yMin,yMax) : std::string("none"),
        MemberNum(clip,"textWidth",0)));
    if (depth<=0) return;
    clip.VisitMembers([&](const char* name, const RE::GFxValue& val){
        if(!name) return; std::string m=name;
        if(m.starts_with("_")||m=="prototype"||m.starts_with("daf")) return;
        if((val.IsDisplayObject()||val.IsObject()) && !val.IsUndefined()){
            RE::GFxValue v=val; DumpClip(v, clip, path+"."+m, depth-1);
        }
    });
}


void DumpScalars(RE::GFxValue& clip, const std::string& path) {
    clip.VisitMembers([&](const char* name, const RE::GFxValue& val){
        if(!name) return;
        if(val.IsNumber()) Log(std::format("[DAF Hud] scalar {}.{} = {:.3f}", path, name, val.GetNumber()));
        else if(val.IsBool()) Log(std::format("[DAF Hud] scalar {}.{} = {}", path, name, val.GetBool()));
        else if(val.IsString()) Log(std::format("[DAF Hud] scalar {}.{} = '{}'", path, name, val.GetString()));
    });
}


// The StatsMenu card background art contains the three vanilla meter
// frames as timeline shapes: they cannot move, so a cell layout that
// moves the meter clips leaves the old frames behind, overlapping the
// neighbouring labels (measured 19:03 screenshot). Cover the meter band
// with a dark rectangle just below the meter clips; the moved meters
// carry their own frame (inner Meter_mc bounds -248..0, frame width 249
// local units, measured in dump2 19:23).
void EnsureStatsCover(RE::GFxValue& card, double spanLeft, double spanRight,
                      double bandTop, double bandBottom) {
    RE::GFxValue cover;
    if (!Child(card, "DAFCover", cover)) {
        std::array<RE::GFxValue, 2> args{RE::GFxValue("DAFCover"), RE::GFxValue(400.0)};
        RE::GFxValue result;
        bool ok = card.Invoke("createEmptyMovieClip", &result, args.data(), 2);
        if (!Child(card, "DAFCover", cover)) {
            Log(std::format("[DAF Hud] WARNING: createEmptyMovieClip DAFCover ok={} not in tree", ok));
            return;
        }
        Log(std::format("[DAF Hud] bottom StatsMenu cover created depth=400 span=({:.0f}..{:.0f}) band=({:.1f}..{:.1f})",
                        spanLeft, spanRight, bandTop, bandBottom));
    }
    // Redrawn every apply from the current cell geometry (clear first),
    // so a span/band change never leaves a stale cover behind.
    auto call = [&](const char* fn, std::vector<RE::GFxValue> a) {
        cover.Invoke(fn, nullptr, a.data(), static_cast<std::uint32_t>(a.size()));
    };
    call("clear", {});
    call("beginFill", {RE::GFxValue(0x050505), RE::GFxValue(92.0)});
    call("moveTo", {RE::GFxValue(spanLeft - 6), RE::GFxValue(bandTop)});
    call("lineTo", {RE::GFxValue(spanRight + 6), RE::GFxValue(bandTop)});
    call("lineTo", {RE::GFxValue(spanRight + 6), RE::GFxValue(bandBottom)});
    call("lineTo", {RE::GFxValue(spanLeft - 6), RE::GFxValue(bandBottom)});
    call("lineTo", {RE::GFxValue(spanLeft - 6), RE::GFxValue(bandTop)});
    call("endFill", {});
    cover.SetMember("_visible", RE::GFxValue(true));
}


std::uint32_t HexColor(const std::string& c, std::uint32_t fallback) {
    if (c.size() != 7 || c[0] != '#') return fallback;
    try { return static_cast<std::uint32_t>(std::stoi(c.substr(1), nullptr, 16)); }
    catch (...) { return fallback; }
}
// Drawn meter for StatsMenu: the native meter component fights any
// rescale (inner width reset, frame art left at native positions), so
// the native clips are hidden and the bar is drawn in its cell: outline
// plus fill at the pool percent, redrawn on every apply.
void DrawStatsBar(RE::GFxValue& card, const BottomAttr& a, double left, double width,
                  double pct, int slot, double centerY, double barH) {
    std::string name = "DAFSBar_" + a.id;
    RE::GFxValue bar;
    if (!Child(card, name.c_str(), bar)) {
        std::array<RE::GFxValue, 2> args{RE::GFxValue(name.c_str()), RE::GFxValue(500.0 + slot)};
        RE::GFxValue result;
        card.Invoke("createEmptyMovieClip", &result, args.data(), 2);
        if (!Child(card, name.c_str(), bar)) return;
    }
    auto call = [&](const char* fn, std::vector<RE::GFxValue> av) {
        bar.Invoke(fn, nullptr, av.data(), static_cast<std::uint32_t>(av.size()));
    };
    double y0 = centerY - barH / 2.0, y1 = centerY + barH / 2.0;
    call("clear", {});
    // fill
    double fw = std::max(0.0, std::min(width, width * pct / 100.0));
    if (fw > 0.5) {
        call("beginFill", {RE::GFxValue(static_cast<double>(HexColor(a.color, 0x7AC74F))), RE::GFxValue(100.0)});
        call("moveTo", {RE::GFxValue(left), RE::GFxValue(y0)});
        call("lineTo", {RE::GFxValue(left + fw), RE::GFxValue(y0)});
        call("lineTo", {RE::GFxValue(left + fw), RE::GFxValue(y1)});
        call("lineTo", {RE::GFxValue(left), RE::GFxValue(y1)});
        call("lineTo", {RE::GFxValue(left), RE::GFxValue(y0)});
        call("endFill", {});
        // top highlight
        call("beginFill", {RE::GFxValue(0xFFFFFF), RE::GFxValue(28.0)});
        call("moveTo", {RE::GFxValue(left), RE::GFxValue(y0)});
        call("lineTo", {RE::GFxValue(left + fw), RE::GFxValue(y0)});
        call("lineTo", {RE::GFxValue(left + fw), RE::GFxValue(y0 + barH * 0.32)});
        call("lineTo", {RE::GFxValue(left), RE::GFxValue(y0 + barH * 0.32)});
        call("lineTo", {RE::GFxValue(left), RE::GFxValue(y0)});
        call("endFill", {});
    }
    // outline
    call("lineStyle", {RE::GFxValue(1.0), RE::GFxValue(0xBBBBBB), RE::GFxValue(85.0)});
    call("moveTo", {RE::GFxValue(left), RE::GFxValue(y0)});
    call("lineTo", {RE::GFxValue(left + width), RE::GFxValue(y0)});
    call("lineTo", {RE::GFxValue(left + width), RE::GFxValue(y1)});
    call("lineTo", {RE::GFxValue(left), RE::GFxValue(y1)});
    call("lineTo", {RE::GFxValue(left), RE::GFxValue(y0)});
    bar.SetMember("_visible", RE::GFxValue(true));
}
void HideDrawnBar(RE::GFxValue& card, const std::string& id) {
    RE::GFxValue bar;
    if (Child(card, ("DAFSBar_" + id).c_str(), bar))
        bar.SetMember("_visible", RE::GFxValue(false));
}

// StatsMenu bottom bar: align the background frame with the colour fill
// without any cover/drawn layer.
//
// Measured offline:
// the three vanilla meter frames are timeline SHAPES of PlayerInfoCardInstance
// (probe getInstanceAtDepth 7/15/16391/16399/1/2 found=false; shapes have no
// member/depth reachable from AS2). They cannot be moved, hidden or cloned
// individually. The meter clips carry only the fill (a clone at a non-vanilla
// slot shows fill with no frame: 92-stats-n6-v8, TESTE2). The only native
// object that carries frame art is the card itself.
//
// Native path implemented here:
//  1. Transform the ORIGINAL card in x only (scale k = cellPitch/framePitch,
//     offset) so its three shape frames land exactly on the first three auto
//     cells. This is "align fundo with cor": the background moves to the fill
//     slots, the fill is then sized to the frame inner width.
//  2. duplicateMovieClip the card for cells >= 3 (one clone per group of up
//     to three consecutive cells, plus one per manual group). Hide every
//     named child of the clone and setMask it to the frame RING only
//     (top/bottom bars + chevron polygons, interior open), so the clone
//     contributes native frame art and nothing else: no band double-darken,
//     no interior over the fill, no extra frames, no visible layer.
//  3. No band clone: live log 14 Dec shows the card bounds are only the
//     group span (-1121..-116) while the bottom band art reaches the screen
//     edges, so the band belongs to the parent, not the card. A band clone
//     masked to the side strips would sit above the last cells (card depth
//     is authored negative, no free depth below) and redraw the vanilla
//     frame-3 shape inside the right strip. DAFBandCard stays hidden.
//  4. Children of the original card (native label/value/meter and DAF clones)
//     are counter-transformed: design x -> local x = (design - offset)/k,
//     _xscale divided by k. Y is untouched (card _yscale never changes), so
//     frame height, fill height and text baseline stay vanilla.
// Abort rule: clones and masks are created BEFORE the original card is
// transformed. Any failure restores the original transform, hides clones and
// returns false; caller falls back to the previous layout and logs WARNING.
//
// Drop-in: paste this block into DynamicAttributeHud plugin.cpp before
// ApplyStatsBottom (it uses Log/Child/MemberNum/MemberBool/OrigNum/PeekNum/
// BoundsOf/LogBottomOnce from that file). Call-site changes are in README.md.

#include <cstdint>

namespace statsbar {

// Frame rects in card-local (design) coordinates, recalibrated live
// 14 Dec 19:37 (screenshots 100/103 vs 94): design -> screen is slope
// 1.5, offset 1928 (fill right edges -899/-659/-420/-180 land on screen
// 580/939/1298/1656 exactly). Vanilla frame outlines at screen
// 500-682, 965-1148, 1443-1626 then map to design lefts -952/-642/-323
// and rights -831/-520/-201: the frame is the meter bounds left edge to
// the meter _x (fill right), width 119, pitch 311/318. The earlier
// offline calibration (slope 1.33, width 140, pitch 355) put frames 2/3
// left of their cells and the fill overshot them on screen.
struct FrameRect { double left, right, top, bottom; };
constexpr FrameRect kFrames[3] = {
    {-952.0, -833.0, -33.5, -15.3},
    {-641.0, -522.0, -33.5, -15.3},
    {-323.0, -204.0, -33.5, -15.3},
};
constexpr double kFrameW = 119.0;
constexpr double kFramePitch = 314.5;   // avg of 311/318, see above
constexpr double kFrameDXNative = 169.0;  // frame1 left - magicka labelX
// Fill registration (live dump 14 Dec): meter _x is the fill RIGHT edge,
// inner Meter_mc bounds -248.3..0.8 (width 249) at instance _xscale 47.8
// gives the vanilla fill width 119 inside frame -964..-824 (insets 12/9).
// Meter bounds width (178 magicka) also includes the right chevron area,
// so bounds-based sizing overshoots the frame; size by inner width.
constexpr double kMeterInnerW = 249.0;  // inner Meter_mc width, dump2 19:23
constexpr bool kProbeOnly = false;  // true: clone+mask probe, no card transform

struct FramePlan {
    bool identity = false;      // N==3 auto, no manual: vanilla slots as-is
    double k = 1.0;             // card x scale factor vs original
    double offset = 0.0;        // design = offset + k * local
    double cellW = 0.0;
    double frameW = kFrameW;    // design width of a placed frame
    double frameDX = kFrameDXNative;  // frame left - cell left, design
    std::vector<double> frameLeft;    // per auto cell, design coords
};

FramePlan ComputeFramePlan(double spanLeft, double spanRight, int nAuto,
                           bool anyManual) {
    FramePlan p;
    if (spanRight <= spanLeft) return p;
    if (nAuto <= 0) {
        // Manual only: card untouched, manual frames clone at plan size.
        p.identity = true;
        return p;
    }
    p.cellW = (spanRight - spanLeft) / nAuto;
    if (nAuto <= 3 && !anyManual) {
        // Vanilla slots: frames already align, do not touch the card.
        // (nAuto<3 keeps the remaining vanilla frames, as the game does
        // when a pool is hidden; transforming would show extra frames
        // beyond the last cell.)
        p.identity = true;
        for (int i = 0; i < nAuto; ++i) p.frameLeft.push_back(kFrames[i].left);
        return p;
    }
    p.k = std::min(1.0, p.cellW / kFramePitch);
    p.frameW = kFrameW * p.k;
    // Slack goes left of the frame (label/value room), small gap at right.
    p.frameDX = std::max(kFrameDXNative * p.k,
                         p.cellW - p.frameW - 24.0 * p.k);
    for (int i = 0; i < nAuto; ++i) {
        // Native frame pitch is irregular (311 then 318, kFrames), not the
        // uniform kFramePitch average: the transformed card/clone frames
        // land at offset + k*kFrames[i%3].left, which is k*-3.5 design
        // units left of the uniform slot for the middle frame of each
        // group of three (measured N=4: Health frame 5px left on screen,
        // value->frame gap 22px vs 27px in the other cells). Align fill,
        // value and label to the ACTUAL frame left, not the uniform slot.
        double nativeCorr = p.k * (kFrames[i % 3].left - kFrames[0].left -
                                   (i % 3) * kFramePitch);
        p.frameLeft.push_back(spanLeft + i * p.cellW + p.frameDX + nativeCorr);
    }
    // Original card transform: its frame 0 lands on cell 0's frame slot.
    p.offset = p.frameLeft[0] - p.k * kFrames[0].left;
    return p;
}

inline double DesignToLocalX(const FramePlan& p, double designX) {
    return (designX - p.offset) / p.k;
}

// Parent-space x of a design x, given the card's ORIGINAL transform.
inline double DesignToParentX(double origX, double origXS, double designX) {
    return origX + (origXS / 100.0) * designX;
}

bool GetParent(RE::GFxValue& clip, RE::GFxValue& parent) {
    return clip.GetMember("_parent", &parent) &&
           (parent.IsDisplayObject() || parent.IsObject());
}

double ClipDepth(RE::GFxValue& clip) {
    RE::GFxValue dv;
    if (clip.Invoke("getDepth", &dv) && dv.IsNumber()) return dv.GetNumber();
    return -99999;
}

double NextDepth(RE::GFxValue& parent) {
    RE::GFxValue dv;
    if (parent.Invoke("getNextHighestDepth", &dv) && dv.IsNumber())
        return dv.GetNumber();
    return 9000;
}

RE::GFxValue EnsureClone(RE::GFxValue& card, RE::GFxValue& parent,
                         const std::string& name, double depth) {
    RE::GFxValue clone;
    bool existed = Child(parent, name.c_str(), clone);
    if (!existed) {
    std::array<RE::GFxValue, 2> args{RE::GFxValue(name.c_str()),
                                     RE::GFxValue(depth)};
    RE::GFxValue result;
    bool ok = card.Invoke("duplicateMovieClip", &result, args.data(), 2);
    if (!Child(parent, name.c_str(), clone)) {
        Log(std::format("[DAF Hud] WARNING: statsbar duplicateMovieClip {} "
                        "ok={} depth={:.0f} not in tree", name, ok, depth));
        return RE::GFxValue();
    }
    }
    // Hide every named child: only timeline shapes (frames/band) may show,
    // and the mask decides which of those. duplicateMovieClip does not rerun
    // onLoad/constructors in AS2, so no callback re-registration is expected;
    // the proof plan verifies vanilla values still update after cloning.
    clone.VisitMembers([](const char* member, const RE::GFxValue& val) {
        if (!member) return;
        std::string m = member;
        if (m.starts_with("_") || m.starts_with("daf") || m == "prototype")
            return;
        if ((val.IsDisplayObject() || val.IsObject()) && !val.IsUndefined()) {
            RE::GFxValue v = val;
            v.SetMember("_visible", RE::GFxValue(false));
        }
    });
    if (!existed)
        Log(std::format("[DAF Hud] statsbar cloned card {} depth={:.0f} "
                        "frame={:.0f}/{:.0f}", name, depth,
                        MemberNum(clone, "_currentframe", -1),
                        MemberNum(clone, "_totalframes", -1)));
    return clone;
}

RE::GFxValue EnsureMaskClip(RE::GFxValue& parent, const std::string& name) {
    RE::GFxValue mask;
    if (Child(parent, name.c_str(), mask)) return mask;
    std::array<RE::GFxValue, 2> args{RE::GFxValue(name.c_str()),
                                     RE::GFxValue(NextDepth(parent))};
    RE::GFxValue result;
    bool ok = parent.Invoke("createEmptyMovieClip", &result, args.data(), 2);
    if (!Child(parent, name.c_str(), mask)) {
        Log(std::format("[DAF Hud] WARNING: statsbar createEmptyMovieClip "
                        "{} ok={} not in tree", name, ok));
        return RE::GFxValue();
    }
    return mask;
}

void DrawPoly(RE::GFxValue& clip,
              const std::vector<std::pair<double, double>>& pts) {
    auto call = [&](const char* fn, std::vector<RE::GFxValue> a) {
        clip.Invoke(fn, nullptr, a.data(), static_cast<std::uint32_t>(a.size()));
    };
    call("beginFill", {RE::GFxValue(static_cast<double>(0xFFFFFF)), RE::GFxValue(100.0)});
    call("moveTo", {RE::GFxValue(pts[0].first), RE::GFxValue(pts[0].second)});
    for (std::size_t i = 1; i < pts.size(); ++i)
        call("lineTo", {RE::GFxValue(pts[i].first), RE::GFxValue(pts[i].second)});
    call("lineTo", {RE::GFxValue(pts[0].first), RE::GFxValue(pts[0].second)});
    call("endFill", {});
}

// Mask = frame ring only: top/bottom bars plus chevron end polygons.
// Interior stays open so the native fill and label show through; the clone
// contributes border art only. Rects are in parent coordinates; the mask
// clip sits at parent (0,0) unscaled, which is how AS2 setMask reads it.
//
// Measured 15 Dec (150-final-stats-n6, 109-stats-n4): the old mask inset
// the top/bottom bars by chev on both ends and kept the chevron polygons
// INSIDE x0..x1, where the frame art has no chevron (the tips sit OUTSIDE
// the top-bar rect, ~11 design units past each end, scaled by k). Clone
// background bars therefore rendered 16 px (N=6) / 24 px (N=4) narrower
// than the vanilla frames and the fill, sized to the full frame inner
// width, stuck out past the background bar on both sides .
// Fix: top/bottom bars span the full frame width and the chevron stroke
// polygons extend outward past x0/x1 to reveal the native tips, matching
// the vanilla cells. border ~= 3*k*parentScale, so tip = 3.5*border is
// ~10.5*k design units past the bar end.
void DrawFrameRingMask(RE::GFxValue& mask, double x0, double x1,
                       double y0, double y1, double border) {
    double tip = border * 3.5;           // chevron tip past the bar end
    double midY = (y0 + y1) / 2.0;
    DrawPoly(mask, {{x0, y0}, {x1, y0},
                    {x1, y0 + border}, {x0, y0 + border}});
    DrawPoly(mask, {{x0, y1 - border}, {x1, y1 - border},
                    {x1, y1}, {x0, y1}});
    DrawPoly(mask, {{x0 - tip, midY}, {x0, y0}, {x0 + border, y0},
                    {x0 - tip + border * 2.0, midY}, {x0 + border, y1},
                    {x0, y1}});
    DrawPoly(mask, {{x1 + tip, midY}, {x1, y0}, {x1 - border, y0},
                    {x1 + tip - border * 2.0, midY}, {x1 - border, y1},
                    {x1, y1}});
}

bool ApplyMask(RE::GFxValue& clone, RE::GFxValue& mask,
               const std::string& name) {
    std::array<RE::GFxValue, 1> args{mask};
    bool ok = clone.Invoke("setMask", nullptr, args.data(), 1);
    if (!ok)
        Log("[DAF Hud] WARNING: statsbar setMask failed for " + name +
            ", aborting frame clones (card untouched)");
    return ok;
}

void HideClone(RE::GFxValue& parent, const std::string& name) {
    RE::GFxValue clone;
    if (Child(parent, name.c_str(), clone))
        clone.SetMember("_visible", RE::GFxValue(false));
}

// Main entry. Call after groups/span/layout are known, BEFORE placing any
// label/value/meter. manualFrameLeft: design frame-left for each manual
// group (empty if none). Returns false on any failure with the card restored.
bool EnsureStatsFrames(RE::GFxValue& card, const FramePlan& plan,
                       const std::vector<double>& manualFrameLeft,
                       const std::string& menuName) {
    RE::GFxValue parent;
    if (!GetParent(card, parent)) {
        LogBottomOnce(menuName + ":statsbar-noparent",
                      "[DAF Hud] WARNING: statsbar card has no _parent");
        return false;
    }
    // Original card transform, stashed on first sight (current build leaves
    // the card untransformed: frames sit at vanilla positions in 91/94/99).
    double origX = OrigNum(card, "dafO_card_x", MemberNum(card, "_x"));
    double origY = OrigNum(card, "dafO_card_y", MemberNum(card, "_y"));
    double origXS = OrigNum(card, "dafO_card_xs", MemberNum(card, "_xscale", 100));
    double origYS = OrigNum(card, "dafO_card_ys", MemberNum(card, "_yscale", 100));
    double cardDepth = ClipDepth(card);
    auto restoreCard = [&]() {
        card.SetMember("_x", RE::GFxValue(origX));
        card.SetMember("_y", RE::GFxValue(origY));
        card.SetMember("_xscale", RE::GFxValue(origXS));
        card.SetMember("_yscale", RE::GFxValue(origYS));
    };
    if (plan.identity && manualFrameLeft.empty()) {
        restoreCard();
        for (int i = 0; i < 8; ++i) {
            HideClone(parent, std::format("DAFFrameCard{}", i));
            HideClone(parent, std::format("DAFManualFrameCard{}", i));
        }
        HideClone(parent, "DAFBandCard");
        return true;
    }

    // Assignments beyond the original card's three frames, grouped by three
    // consecutive auto cells; each manual group gets its own clone.
    struct Assign { double designLeft; int frameIdx; std::string name; };
    std::vector<std::vector<Assign>> cloneGroups;
    for (std::size_t i = 3; i < plan.frameLeft.size(); i += 3) {
        std::vector<Assign> g;
        for (std::size_t j = i; j < std::min(i + 3, plan.frameLeft.size()); ++j)
            g.push_back({plan.frameLeft[j], static_cast<int>(j - i), ""});
        cloneGroups.push_back(g);
    }
    // 1) Build clones + masks first; abort leaves the card untouched.
    auto buildClone = [&](const std::string& name, double designOffset,
                          const std::vector<Assign>& assigns) -> bool {
        RE::GFxValue clone = EnsureClone(card, parent, name, NextDepth(parent));
        if (!clone.IsDisplayObject() && !clone.IsObject()) return false;
        clone.SetMember("_xscale", RE::GFxValue(origXS * plan.k));
        clone.SetMember("_yscale", RE::GFxValue(origYS));
        clone.SetMember("_x", RE::GFxValue(
            DesignToParentX(origX, origXS, designOffset)));
        clone.SetMember("_y", RE::GFxValue(origY));
        clone.SetMember("_alpha", RE::GFxValue(MemberNum(card, "_alpha", 100)));
        clone.SetMember("_visible", RE::GFxValue(true));
        RE::GFxValue mask = EnsureMaskClip(parent, name + "Mask");
        if (!mask.IsDisplayObject() && !mask.IsObject()) return false;
        mask.SetMember("_x", RE::GFxValue(0.0));
        mask.SetMember("_y", RE::GFxValue(0.0));
        mask.SetMember("_xscale", RE::GFxValue(100.0));
        mask.SetMember("_yscale", RE::GFxValue(100.0));
        mask.Invoke("clear", nullptr, nullptr, 0);
        double parentScale = origXS / 100.0;

            for (const auto& a : assigns) {
                double x0 = DesignToParentX(origX, origXS, a.designLeft);
                double x1 = DesignToParentX(origX, origXS,
                                            a.designLeft + plan.frameW);
                double y0 = origY + (origYS / 100.0) * kFrames[0].top;
                double y1 = origY + (origYS / 100.0) * kFrames[0].bottom;
                DrawFrameRingMask(mask, x0, x1, y0, y1,
                                  std::max(1.5, 3.0 * plan.k) * parentScale);
            }

        return ApplyMask(clone, mask, name);
    };

    bool ok = true;
    for (std::size_t gi = 0; gi < cloneGroups.size() && ok; ++gi) {
        const auto& g = cloneGroups[gi];
        double designOffset = g[0].designLeft - plan.k * kFrames[0].left;
        ok = buildClone(std::format("DAFFrameCard{}", gi), designOffset, g);
    }
    for (std::size_t i = cloneGroups.size(); i < 8; ++i)
        HideClone(parent, std::format("DAFFrameCard{}", i));
    for (std::size_t mi = 0; mi < manualFrameLeft.size() && ok; ++mi) {
        double designOffset = manualFrameLeft[mi] - plan.k * kFrames[0].left;
        std::vector<Assign> g{{manualFrameLeft[mi], 0, ""}};
        ok = buildClone(std::format("DAFManualFrameCard{}", mi), designOffset, g);
    }
    for (std::size_t i = manualFrameLeft.size(); i < 8; ++i)
        HideClone(parent, std::format("DAFManualFrameCard{}", i));
    if (ok) HideClone(parent, "DAFBandCard");  // no band clone, see header
    if (!ok || kProbeOnly) {
        restoreCard();
        for (int i = 0; i < 8; ++i) {
            HideClone(parent, std::format("DAFFrameCard{}", i));
            HideClone(parent, std::format("DAFManualFrameCard{}", i));
        }
        HideClone(parent, "DAFBandCard");
        LogBottomOnce(menuName + ":statsbar-abort",
                      "[DAF Hud] WARNING: statsbar frame clones aborted, "
                      "card restored, previous layout applies");
        return false;
    }

    // 2) Transform the original card: frames 0-2 onto cells 0-2.
    card.SetMember("_xscale", RE::GFxValue(origXS * plan.k));
    card.SetMember("_yscale", RE::GFxValue(origYS));
    card.SetMember("_x", RE::GFxValue(
        DesignToParentX(origX, origXS, plan.offset)));
    card.SetMember("_y", RE::GFxValue(origY));
    LogBottomOnce(menuName + ":statsbar:" +
                      std::to_string(static_cast<int>(plan.k * 1000)) + ":" +
                      std::to_string(plan.frameLeft.size()) + ":" +
                      std::to_string(manualFrameLeft.size()),
                  std::format("[DAF Hud] statsbar frames aligned k={:.3f} "
                              "offset={:.1f} frameW={:.1f} frameDX={:.1f} "
                              "clones={} manual={} cardDepth={:.0f} "
                              "orig=({:.1f},{:.1f},{:.1f},{:.1f})",
                              plan.k, plan.offset, plan.frameW, plan.frameDX,
                              cloneGroups.size(), manualFrameLeft.size(),
                              cardDepth, origX, origY, origXS, origYS));
    return true;
}

// Place a meter fill inside its frame (design coords). Registration: meter
// _x is the fill right edge (inner bounds -248..0) and the 200-frame
// timeline shrinks the bright fill toward that right edge as the pool
// drains, so with a positive _xscale the bright part is anchored RIGHT
// and starts mid-bar when drained (150-final-stats-n6: Mana 71/130 bright
// 428..477 inside frame 384..481, dark empty part on the left
// 00:40, fill out of its initial position). Mirror the meter instead:
// negative _xscale flips the registration to the left edge, _x lands on
// the frame inner LEFT, and the bright fill grows from the initial
// position with width pct*innerW, never past the frame right edge.
// Inset zero approved in game (native N=3 fill spans the
// whole frame; the old 3k inset left ~14 px empty at N=4), then fine
// adjustment same day: fill left edge +2 screen px at N=4/1920, right
// tip unmoved (leftInset = 1.669k), final fit:
// expand 1 screen px to each side from there. 1 px / 1.5 slope =
// 0.667 design units at k=0.7989 (N=4), i.e. 0.8345k proportional to
// scale: leftInset = 0.8345k, innerW = frameW, meterLeft =
// frameLeft + leftInset, right tip 0.8345k past the frame right edge.
// The dark part of
// the meter art mirrors to the right side. Height is untouched:
// _yscale stays at the meter's original (card _yscale never changes),
// fill height measured inside the frame (y 1020..1037 vs frame
// 1016..1041 at N=6). Reapplied every layout tick, so a game-side
// _xscale reset cannot leave it unmirrored.
void PlaceStatsMeter(RE::GFxValue& meter, const FramePlan& plan,
                     double frameDesignLeft, double designY, double origYS,
                     double innerW) {
    // frameDesignLeft is the fill left edge (frame left + leftInset).
    meter.SetMember("_xscale",
                    RE::GFxValue(-100.0 * innerW / (kMeterInnerW * plan.k)));
    meter.SetMember("_yscale", RE::GFxValue(origYS));
    meter.SetMember("_x", RE::GFxValue(DesignToLocalX(
                              plan, frameDesignLeft)));
    meter.SetMember("_y", RE::GFxValue(designY));
    meter.SetMember("_visible", RE::GFxValue(true));
}

// FitTextField variant with separate x/y scale: x carries the counter-scale
// 1/k, y must not (card _yscale is unchanged). slotWDesign is the design
// slot; textWidth is read in field-local units.
void FitStatsText(RE::GFxValue& field, const FramePlan& plan, double designX,
                  double centerY, double origH, double origXS, double origYS,
                  double textScale, double slotWDesign, double boxWDesign = 0) {
    double xs = origXS * textScale / plan.k;
    double ys = origYS * textScale;
    double tw = EffectiveTextWidth(field);
    double fontRatio = 1.0;
    double th0 = MemberNum(field, "textHeight", 0);
    double th1 = th0;
    double yOff = 0;
    if (tw > 0 && slotWDesign > 0) {
        double effectiveDesign = tw * (xs / 100.0) * plan.k;
        if (boxWDesign > 0 && effectiveDesign > boxWDesign) {
            fontRatio = (boxWDesign * 0.98) / effectiveDesign;
            if (ShrinkHtmlFont(field, fontRatio)) {
                effectiveDesign = boxWDesign * 0.98;
                // Glyphs anchor at the field top: shrunk font sat high,
                // baseline above vanilla . Push
                // down half the lost text height, centre stays put.
                th1 = MemberNum(field, "textHeight", th0);
                if (th0 > th1 && th1 > 0)
                    yOff = (th0 - th1) / 2.0 * (ys / 100.0);
            } else
                fontRatio = 1.0;
        }
        if (effectiveDesign > slotWDesign) {
            double shrink = slotWDesign / effectiveDesign;
            xs *= shrink;
            ys *= shrink;
            yOff *= shrink;
        }
    }
    LogBottomOnce(std::format("fitstats:{}:{:.0f}:{:.0f}", MemberStr(field, "text"), tw, slotWDesign),
        std::format("[DAF Hud] fitstats text='{}' tw={:.1f} slotDesign={:.1f} boxDesign={:.1f} fontRatio={:.3f} th={:.1f}->{:.1f} yOff={:.2f} xs={:.1f} ys={:.1f} k={:.3f} fieldW={:.1f} html='{}'",
                    MemberStr(field, "text"), tw, slotWDesign, boxWDesign, fontRatio, th0, th1, yOff, xs, ys, plan.k,
                    MemberNum(field, "_width"), MemberStr(field, "htmlText")));
    field.SetMember("_x", RE::GFxValue(DesignToLocalX(plan, designX)));
    field.SetMember("_y",
                    RE::GFxValue(centerY - (origH / 2.0) * (ys / 100.0) + yOff));
    field.SetMember("_xscale", RE::GFxValue(xs));
    field.SetMember("_yscale", RE::GFxValue(ys));
    field.SetMember("_visible", RE::GFxValue(true));
}

}  // namespace statsbar

// --- StatsMenu surface ------------------------------------------------------
struct StatsElems { const char* label; const char* value; const char* meter; };
StatsElems StatsNames(int vanillaIndex) {
    if (vanillaIndex == 24) return {"HealthTextInstance", "healthValue", "HealthMeterInstance"};
    if (vanillaIndex == 26) return {"StaminaTextInstance", "enduranceValue", "StaminaMeterInstance"};
    return {"MagickaTextInstance", "magicValue", "MagickaMeterInstance"};
}
bool ApplyStatsBottom(RE::GFxMovieView* movie, const RE::GFxValue& root, const std::string& menuName) {
    RE::GFxValue card;
    std::string path;
    if (!FindClip(root, "PlayerInfoCardInstance", card, path)) {
        LogBottomOnce(menuName + ":nocard",
            "[DAF Hud] WARNING: bottom StatsMenu PlayerInfoCardInstance not found, fallback: labels untouched");
        return false;
    }
    LogBottomOnce(menuName + ":card", "[DAF Hud] bottom StatsMenu card at " + path);
    // DumpClip/DumpScalars diagnostics removed from the
    // menu-open path (full GFx traversal + ~50 flushed log lines on first
    // open and again at +2s, measured 17 Dec 09:27). F8 dump remains.
    // Template group (magicka) for clones and html templates.
    auto templNames = StatsNames(25);
    RE::GFxValue tLabel, tValue, tMeter;
    if (!Child(card, templNames.label, tLabel) || !Child(card, templNames.value, tValue) ||
        !Child(card, templNames.meter, tMeter)) {
        LogBottomOnce(menuName + ":notemplate",
            "[DAF Hud] WARNING: bottom StatsMenu magicka group incomplete, fallback: untouched");
        return false;
    }
    std::string labelTemplate = OrigStr(card, "dafOrigHtml_MagickaTextInstance",
                                        MemberStr(tLabel, "htmlText"));
    std::string valueTemplate = MemberStr(tValue, "htmlText");

    // Template design metrics (magicka group), stashed on first sight so the
    // cell proportions come from the installed menu art, not constants.
    double tXMin = 0, tXMax = 0, tYMin = 0, tYMax = 0;
    double tLeft = MemberNum(tMeter, "_x") - MemberNum(tMeter, "_width");
    double tRight = MemberNum(tMeter, "_x");
    if (BoundsOf(tMeter, card, tXMin, tXMax, tYMin, tYMax)) { tLeft = tXMin; tRight = tXMax; }
    double tMeterLeft = OrigNum(card, "dafO_MagickaMeterInstance_left", tLeft);
    double tMeterRight = OrigNum(card, "dafO_MagickaMeterInstance_right", tRight);
    double tLabelX = OrigNum(card, "dafO_MagickaTextInstance_x", MemberNum(tLabel, "_x"));
    double tValueX = OrigNum(card, "dafO_magicValue_x", MemberNum(tValue, "_x"));
    // One geometry per cell: every attribute's label/value field is
    // created with the template's native size (height with headroom)
    // and centred on the template meter's centre, scaled by the cell
    // scale. Native measured: label y=-36.1 h=23.4, value y=-39.1
    // h=29.5, meter bounds y=-31.5..-17.2, all centres at -24.4.
    double tLabelY = OrigNum(card, "dafO_MagickaTextInstance_y", MemberNum(tLabel, "_y"));
    double tValueY = OrigNum(card, "dafO_magicValue_y", MemberNum(tValue, "_y"));
    double tLabelW = OrigNum(card, "dafO_MagickaTextInstance_w", MemberNum(tLabel, "_width"));
    double tLabelH = OrigNum(card, "dafO_MagickaTextInstance_h", MemberNum(tLabel, "_height"));
    double tValueW = OrigNum(card, "dafO_magicValue_w", MemberNum(tValue, "_width"));
    double tValueH = OrigNum(card, "dafO_magicValue_h", MemberNum(tValue, "_height"));
    double tLabelXS = OrigNum(card, "dafO_MagickaTextInstance_xs", MemberNum(tLabel, "_xscale", 100));
    double tLabelYS = OrigNum(card, "dafO_MagickaTextInstance_ys", MemberNum(tLabel, "_yscale", 100));
    double tValueXS = OrigNum(card, "dafO_magicValue_xs", MemberNum(tValue, "_xscale", 100));
    double tValueYS = OrigNum(card, "dafO_magicValue_ys", MemberNum(tValue, "_yscale", 100));
    double tMeterTop = OrigNum(card, "dafO_MagickaMeterInstance_top",
                               tYMax > tYMin ? tYMin : MemberNum(tMeter, "_y") - MemberNum(tMeter, "_height") / 2.0);
    double tMeterBottom = OrigNum(card, "dafO_MagickaMeterInstance_bottom",
                                  tYMax > tYMin ? tYMax : MemberNum(tMeter, "_y") + MemberNum(tMeter, "_height") / 2.0);
    double meterCenterY = (tMeterTop + tMeterBottom) / 2.0;
    double meterH = std::max(tMeterBottom - tMeterTop, 1.0);
    LogBottomOnce(menuName + ":templhtml",
        std::format("[DAF Hud] bottom StatsMenu template labelHtml='{}' valueHtml='{}' label={:.1f}x{:.1f}@y{:.1f} value={:.1f}x{:.1f}@y{:.1f} meterY={:.1f}..{:.1f} centre={:.2f}",
                    labelTemplate.substr(0, 220), valueTemplate.substr(0, 220),
                    tLabelW, tLabelH, tLabelY, tValueW, tValueH, tValueY,
                    tMeterTop, tMeterBottom, meterCenterY));
    double tGroupLeft = std::min({tLabelX, tValueX, tMeterLeft});
    CellRef ref;
    ref.designW = tMeterRight - tGroupLeft;
    ref.labelDX = tLabelX - tGroupLeft;
    ref.valueDX = tValueX - tGroupLeft;
    ref.meterDX = tMeterLeft - tGroupLeft;
    ref.meterW = tMeterRight - tMeterLeft;
    if (ref.designW <= 20 || ref.meterW <= 5) {
        LogBottomOnce(menuName + ":badtemplate",
            std::format("[DAF Hud] WARNING: bottom StatsMenu template degenerate designW={:.0f} meterW={:.0f}, fallback: untouched",
                        ref.designW, ref.meterW));
        return false;
    }

    struct Group {
        BottomAttr* attr; RE::GFxValue label, value, meter; bool extra; int slot = 0;
        double meterLeft, meterRight, meterX, meterY, meterXScale, meterYScale = 100;
        double labelX, valueX, labelY, valueY, labelXS, valueXS, labelYS, valueYS;
    };
    std::vector<Group> groups;
    double spanLeft = 1e9, spanRight = -1e9;
    int vanillaSeen = 0;
    int attrSlot = 0;
    for (auto& a : g_attrs) {
        Group g{}; g.attr = &a; g.slot = attrSlot++;
        g.extra = !(a.kind == "vanilla" && a.vanillaIndex >= 24 && a.vanillaIndex <= 26);
        if (!g.extra) {
            auto names = StatsNames(a.vanillaIndex);
            if (!Child(card, names.label, g.label) || !Child(card, names.value, g.value) ||
                !Child(card, names.meter, g.meter)) {
                LogBottomOnce(menuName + ":missing" + a.id,
                    "[DAF Hud] WARNING: bottom StatsMenu group missing for " + a.id);
                continue;
            }
            // Rename the label from the stored original html, every apply, so
            // a hot-reloaded displayName replaces the previous rename.
            std::string origHtml = OrigStr(card, std::string("dafOrigHtml_") + names.label,
                                           MemberStr(g.label, "htmlText"));
            std::string renamed = ReplaceCI(origHtml, "$" + Upper(VanillaName(a.vanillaIndex)),
                                            HtmlEscape(Upper(DisplayOf(a))));
            renamed = ReplaceCI(renamed, Upper(VanillaName(a.vanillaIndex)),
                                HtmlEscape(Upper(DisplayOf(a))));
            g.label.SetMember("htmlText", RE::GFxValue(renamed.c_str()));
            double xMin = 0, xMax = 0, yMin = 0, yMax = 0;
            double left = MemberNum(g.meter, "_x") - MemberNum(g.meter, "_width");
            double right = MemberNum(g.meter, "_x");
            if (BoundsOf(g.meter, card, xMin, xMax, yMin, yMax)) { left = xMin; right = xMax; }
            std::string base = std::string("dafO_") + names.meter;
            // If the game moved the meter since our last layout (slide-in,
            // card reset), current geometry is game-owned: re-stash it as
            // the original instead of trusting a stale first sight.
            double stashX, lastX;
            if (PeekNum(card, base + "_x", stashX) &&
                PeekNum(card, "dafLast_" + a.id + "_meterX", lastX) &&
                std::abs(MemberNum(g.meter, "_x") - lastX) > 1.5 &&
                std::abs(MemberNum(g.meter, "_x") - stashX) > 1.5) {
                card.SetMember((base + "_left").c_str(), RE::GFxValue(left));
                card.SetMember((base + "_right").c_str(), RE::GFxValue(right));
                card.SetMember((base + "_x").c_str(), RE::GFxValue(MemberNum(g.meter, "_x")));
                card.SetMember((base + "_y").c_str(), RE::GFxValue(MemberNum(g.meter, "_y")));
                if (yMax > yMin) {
                    card.SetMember((base + "_top").c_str(), RE::GFxValue(yMin));
                    card.SetMember((base + "_bottom").c_str(), RE::GFxValue(yMax));
                }
                card.SetMember((std::string("dafO_") + names.label + "_x").c_str(),
                               RE::GFxValue(MemberNum(g.label, "_x")));
                card.SetMember((std::string("dafO_") + names.value + "_x").c_str(),
                               RE::GFxValue(MemberNum(g.value, "_x")));
                Log(std::format("[DAF Hud] bottom StatsMenu {} re-stashed original geometry (game moved it)", a.id));
            }
            g.meterLeft = OrigNum(card, base + "_left", left);
            g.meterRight = OrigNum(card, base + "_right", right);
            g.meterX = OrigNum(card, base + "_x", MemberNum(g.meter, "_x"));
            g.meterY = OrigNum(card, base + "_y", MemberNum(g.meter, "_y"));
            g.meterXScale = OrigNum(card, base + "_xs", MemberNum(g.meter, "_xscale", 100));
            g.meterYScale = OrigNum(card, base + "_ys", MemberNum(g.meter, "_yscale", 100));
            g.labelX = OrigNum(card, std::string("dafO_") + names.label + "_x", MemberNum(g.label, "_x"));
            g.valueX = OrigNum(card, std::string("dafO_") + names.value + "_x", MemberNum(g.value, "_x"));
            g.labelY = OrigNum(card, std::string("dafO_") + names.label + "_y", MemberNum(g.label, "_y"));
            g.valueY = OrigNum(card, std::string("dafO_") + names.value + "_y", MemberNum(g.value, "_y"));
            g.labelXS = OrigNum(card, std::string("dafO_") + names.label + "_xs", MemberNum(g.label, "_xscale", 100));
            g.valueXS = OrigNum(card, std::string("dafO_") + names.value + "_xs", MemberNum(g.value, "_xscale", 100));
            g.labelYS = OrigNum(card, std::string("dafO_") + names.label + "_ys", MemberNum(g.label, "_yscale", 100));
            g.valueYS = OrigNum(card, std::string("dafO_") + names.value + "_ys", MemberNum(g.value, "_yscale", 100));
            // Span covers label+value+meter of every vanilla group, visible
            // or not, so hiding one frees its cell instead of shrinking span.
            spanLeft = std::min({spanLeft, g.labelX, g.valueX, g.meterLeft});
            spanRight = std::max(spanRight, g.meterRight);
            ++vanillaSeen;
        } else {
            // Hidden extra: do not create clips just to hide them; existing
            // ones are hidden in the layout pass below.
            std::string meterName = "DAFMeter_" + a.id;
            if (!a.skills.visible && !Child(card, meterName.c_str(), g.meter)) {
                g.meterLeft = tMeterLeft; g.meterRight = tMeterRight;
                g.meterX = MemberNum(tMeter, "_x"); g.meterY = MemberNum(tMeter, "_y");
                g.meterXScale = MemberNum(tMeter, "_xscale", 100);
                g.meterYScale = MemberNum(tMeter, "_yscale", 100);
                g.labelX = tLabelX; g.valueX = tValueX;
                g.labelY = MemberNum(tLabel, "_y"); g.valueY = MemberNum(tValue, "_y");
                g.labelXS = g.valueXS = g.labelYS = g.valueYS = 100;
                groups.push_back(g);
                continue;
            }
            if (!Child(card, meterName.c_str(), g.meter)) {
                RE::GFxValue depthVal;
                double depth = 950;
                if (tMeter.Invoke("getDepth", &depthVal) && depthVal.IsNumber())
                    depth = depthVal.GetNumber() + 40 + g.slot * 2;
                std::array<RE::GFxValue, 2> args{RE::GFxValue(meterName.c_str()), RE::GFxValue(depth)};
                RE::GFxValue result;
                bool ok = tMeter.Invoke("duplicateMovieClip", &result, args.data(), 2);
                if (!Child(card, meterName.c_str(), g.meter)) {
                    Log(std::format("[DAF Hud] WARNING: bottom duplicateMovieClip {} ok={} but not in tree",
                                    meterName, ok));
                    continue;
                }
                RE::GFxValue inner;
                std::string innerPath;
                if (Child(g.meter, "MagickaMeter_mc", inner) ||
                    FindByName(g.meter, "MagickaMeter_mc", 3, inner, innerPath, ""))
                    ApplyTintMovie(movie, inner, a.color.empty() ? "#7AC74F" : a.color, a.id);
                Log(std::format("[DAF Hud] bottom StatsMenu cloned meter {} depth={:.0f}", meterName, depth));
            }
            std::string labelHtml = ReplaceCI(labelTemplate, "$MAGICKA", HtmlEscape(Upper(DisplayOf(a))));
            labelHtml = ReplaceCI(labelHtml, "MAGICKA", HtmlEscape(Upper(DisplayOf(a))));
            g.label = EnsureTextField(card, "DAFLabel_" + a.id, 600.0 + 2.0 * g.slot,
                                      tLabelW, tLabelH * kTextHeadroom, labelHtml);
            PoolValue v = ReadPool(a);
            std::string valueHtml = ValueHtmlFromTemplate(
                valueTemplate, v.ok ? ValueText(v) : "--/--", v.color);
            if (valueHtml.empty()) {
                std::string face = FontAttr(valueTemplate, "face", "$EverywhereBoldFont");
                std::string size = FontAttr(valueTemplate, "size", "20");
                valueHtml = std::format(
                    "<p align=\"right\"><font face=\"{}\" size=\"{}\" color=\"{}\"><b>{}</b></font></p>",
                    face, size, v.color, v.ok ? ValueText(v) : "--/--");
                LogBottomOnce(menuName + ":valuehtmlfallback",
                    "[DAF Hud] WARNING: bottom StatsMenu value template has no number run, built html fallback");
            }
            g.value = EnsureTextField(card, "DAFValue_" + a.id, 601.0 + 2.0 * g.slot,
                                      tValueW, tValueH * kTextHeadroom, valueHtml);
            if (v.ok) DriveMeterClip(g.meter, v.pct);
            // Clone geometry starts as the magicka group's original geometry.
            g.meterLeft = tMeterLeft;
            g.meterRight = tMeterRight;
            g.meterX = OrigNum(card, "dafO_MagickaMeterInstance_x", MemberNum(tMeter, "_x"));
            g.meterY = OrigNum(card, "dafO_MagickaMeterInstance_y", MemberNum(tMeter, "_y"));
            g.meterXScale = OrigNum(card, "dafO_MagickaMeterInstance_xs", MemberNum(tMeter, "_xscale", 100));
            g.meterYScale = OrigNum(card, "dafO_MagickaMeterInstance_ys", MemberNum(tMeter, "_yscale", 100));
            g.labelX = tLabelX;
            g.valueX = tValueX;
            g.labelY = OrigNum(card, "dafO_MagickaTextInstance_y", MemberNum(tLabel, "_y"));
            g.valueY = OrigNum(card, "dafO_magicValue_y", MemberNum(tValue, "_y"));
            g.labelXS = OrigNum(card, "dafO_MagickaTextInstance_xs", MemberNum(tLabel, "_xscale", 100));
            g.valueXS = OrigNum(card, "dafO_magicValue_xs", MemberNum(tValue, "_xscale", 100));
            g.labelYS = OrigNum(card, "dafO_MagickaTextInstance_ys", MemberNum(tLabel, "_yscale", 100));
            g.valueYS = OrigNum(card, "dafO_magicValue_ys", MemberNum(tValue, "_yscale", 100));
        }
        groups.push_back(g);
    }
    if (groups.empty() || vanillaSeen == 0) return false;
    if (vanillaSeen < 3) {
        // A vanilla pool was removed from config: widen the span toward the
        // three-cell design width (live ratio span/designW = 1005/347) so
        // the remaining cells use the freed space instead of crushing.
        double want = ref.designW * 2.896;
        if (spanRight - spanLeft < want) {
            double mid = (spanLeft + spanRight) / 2.0;
            spanLeft = mid - want / 2.0;
            spanRight = mid + want / 2.0;
        }
    }
    // Sane-geometry stash: once our layout hides the native meters, a later
    // apply can measure their bounds without the frame arrow (right edge
    // collapses to _x, span 1005 -> 917, measured 2026-12-14 11:18) and the
    // row shrinks. Menu art geometry does not change within a session, so
    // the widest sane sight wins and a shrunk sight is rejected, logged.
    {
        // Sane defaults are the measured vanilla geometry, not zero:
        // a first sight with drained pools measures span 959/designW 337
        // (meter bounds right collapses with the fill, live 19:37) and
        // must be rejected even when it is the first sight of the session.
        static double saneSpanW = 1005, saneDesignW = 347, saneMeterW = 178,
                      saneMeterDX = 169;
        double spanW = spanRight - spanLeft;
        if (spanW >= saneSpanW * 0.98) {
            saneSpanW = spanW; saneDesignW = ref.designW;
            saneMeterW = ref.meterW; saneMeterDX = ref.meterDX;
        } else {
            LogBottomOnce(menuName + ":shrunkspan",
                std::format("[DAF Hud] WARNING: bottom StatsMenu span shrunk {:.0f} < sane {:.0f} (hidden meter bounds), using sane geometry",
                            spanW, saneSpanW));
            spanRight = spanLeft + saneSpanW;
            ref.designW = saneDesignW; ref.meterW = saneMeterW; ref.meterDX = saneMeterDX;
        }
    }
    int nVisible = 0, nAuto = 0;
    for (auto& g : groups) {
        if (!g.attr->skills.visible) continue;
        ++nVisible;
        if (g.attr->skills.mode == "auto") ++nAuto;
    }
    // Auto cells partition the span; manual groups leave the flow (autos
    // redistribute over the whole span) and sit at their would-be cell in
    // the all-visible layout, plus their configured offset.
    CellLayout layout = ComputeCellLayout(spanLeft, spanRight, nAuto, ref);
    CellLayout layoutAll = ComputeCellLayout(spanLeft, spanRight, nVisible, ref);
    // Align the background frame with the colour fill :
    // transform the card so its native frame shapes land on the auto
    // cells, clone the card masked to the frame ring for cells past the
    // third and for manual groups. No cover, no drawn bar. On failure
    // EnsureStatsFrames restores the card and the previous layout below
    // applies, with the WARNING already logged there.
    bool anyManual = false;
    for (auto& g : groups)
        if (g.attr->skills.visible && g.attr->skills.mode == "manual") anyManual = true;
    statsbar::FramePlan plan =
        statsbar::ComputeFramePlan(spanLeft, spanRight, nAuto, anyManual);
    std::vector<double> manualFrameLeft;
    {
        int visIdx = 0;
        for (auto& g : groups) {
            if (!g.attr->skills.visible) continue;
            if (g.attr->skills.mode == "manual")
                manualFrameLeft.push_back(layoutAll.CellLeft(visIdx) +
                                          g.attr->skills.offsetX + plan.frameDX);
            ++visIdx;
        }
    }
    bool framesOk = statsbar::EnsureStatsFrames(card, plan, manualFrameLeft, menuName);
    if (!framesOk)
        LogBottomOnce(menuName + ":statsbar-fallback",
                      "[DAF Hud] WARNING: bottom StatsMenu frame alignment failed, previous layout applies");
    // No cover, no drawn bar : native label/value/meter are
    // edited in place, clones in the same mold for new attributes. Hide
    // any cover/drawn bar an older build left in this movie instance.
    {
        RE::GFxValue stale;
        if (Child(card, "DAFCover", stale)) stale.SetMember("_visible", RE::GFxValue(false));
        // Norden UI loads the three vanilla meter frames as external SWF
        // clips at card depths 7 (statsmenu_three) and 15 (_s shadow):
        // hide those background clips themselves, no band drawn over.
        // getInstanceAtDepth with authored negative depth crashes GFx
        // (13:02 crash log); enumerate members and match getDepth.
        {
            std::string dump;
            card.VisitMembers([&](const char* name, const RE::GFxValue& val) {
                if (!val.IsDisplayObject() && !val.IsObject()) return;
                RE::GFxValue v = val, r;
                double dep = v.Invoke("getDepth", &r) && r.IsNumber() ? r.GetNumber() : -99999;
                dump += std::format(" {}(d={:.0f} x={:.0f} y={:.0f} w={:.0f} h={:.0f})",
                                    name ? name : "?", dep, MemberNum(v, "_x"), MemberNum(v, "_y"),
                                    MemberNum(v, "_width"), MemberNum(v, "_height"));
            });
            LogBottomOnce(menuName + ":carddump", "[DAF Hud] bottom StatsMenu card members:" + dump);
            RE::GFxValue parent;
            if (card.GetMember("_parent", &parent) && (parent.IsDisplayObject() || parent.IsObject())) {
                std::string pd;
                parent.VisitMembers([&](const char* name, const RE::GFxValue& val) {
                    if (!val.IsDisplayObject() && !val.IsObject()) return;
                    RE::GFxValue v = val, r;
                    double dep = v.Invoke("getDepth", &r) && r.IsNumber() ? r.GetNumber() : -99999;
                    pd += std::format(" {}(d={:.0f} x={:.0f} y={:.0f} w={:.0f} h={:.0f})",
                                        name ? name : "?", dep, MemberNum(v, "_x"), MemberNum(v, "_y"),
                                        MemberNum(v, "_width"), MemberNum(v, "_height"));
                });
                LogBottomOnce(menuName + ":parentdump", "[DAF Hud] bottom StatsMenu card parent members:" + pd);
            }
            RE::GFxValue mm2;
            if (Child(card, "MagickaMeterInstance", mm2)) {
                std::string md;
                mm2.VisitMembers([&](const char* name, const RE::GFxValue& val) {
                    if (!val.IsDisplayObject() && !val.IsObject()) return;
                    RE::GFxValue v = val, r;
                    double dep = v.Invoke("getDepth", &r) && r.IsNumber() ? r.GetNumber() : -99999;
                    md += std::format(" {}(d={:.0f} x={:.0f} y={:.0f} w={:.0f} h={:.0f})",
                                        name ? name : "?", dep, MemberNum(v, "_x"), MemberNum(v, "_y"),
                                        MemberNum(v, "_width"), MemberNum(v, "_height"));
                });
                LogBottomOnce(menuName + ":meterdump", "[DAF Hud] bottom StatsMenu magicka meter members:" + md);
            }
        }
        for (double probe : {7.0, 15.0, 16391.0, 16399.0, 1.0, 2.0}) {
            RE::GFxValue inst;
            std::array<RE::GFxValue, 1> pa{RE::GFxValue(probe)};
            bool ok = card.Invoke("getInstanceAtDepth", &inst, pa.data(), 1) &&
                      (inst.IsDisplayObject() || inst.IsObject()) && !inst.IsUndefined();
            LogBottomOnce(menuName + ":probe" + std::to_string(static_cast<int>(probe)),
                std::format("[DAF Hud] bottom StatsMenu probe depth={:.0f} found={} name='{}' x={:.0f} y={:.0f} w={:.0f} h={:.0f}",
                            probe, ok, ok ? MemberStr(inst, "_name") : "",
                            ok ? MemberNum(inst, "_x") : 0, ok ? MemberNum(inst, "_y") : 0,
                            ok ? MemberNum(inst, "_width") : 0, ok ? MemberNum(inst, "_height") : 0));
            if (ok && (probe == 16391.0 || probe == 16399.0))
                inst.SetMember("_visible", RE::GFxValue(false));
        }
        card.VisitMembers([&](const char* name, const RE::GFxValue& val) {
            if (!val.IsDisplayObject() && !val.IsObject()) return;
            RE::GFxValue v = val, r;
            if (!v.Invoke("getDepth", &r) || !r.IsNumber()) return;
            double dep = r.GetNumber();
            if (dep == -16377.0 || dep == -16369.0) {
                LogBottomOnce(menuName + ":extframe" + std::to_string(static_cast<int>(dep)),
                    std::format("[DAF Hud] bottom StatsMenu external frame depth={:.0f} name='{}' x={:.1f} y={:.1f} w={:.1f} h={:.1f}",
                                dep, name ? name : "", MemberNum(v, "_x"), MemberNum(v, "_y"),
                                MemberNum(v, "_width"), MemberNum(v, "_height")));
                v.SetMember("_visible", RE::GFxValue(false));
            }
        });
        for (auto& g : groups) HideDrawnBar(card, g.attr->id);
    }
    int autoIdx = 0, visibleIdx = 0, manualIdx = 0;
    std::string cells, hidden, manual;
    for (auto& g : groups) {
        auto& a = *g.attr;
        if (!a.skills.visible) {
            if (g.label.IsDisplayObject() || g.label.IsObject())
                g.label.SetMember("_visible", RE::GFxValue(false));
            if (g.value.IsDisplayObject() || g.value.IsObject())
                g.value.SetMember("_visible", RE::GFxValue(false));
            if (g.meter.IsDisplayObject() || g.meter.IsObject())
                g.meter.SetMember("_visible", RE::GFxValue(false));
            HideDrawnBar(card, a.id);
            for (const char* pre : {"DAFLabel_", "DAFValue_"}) {
                RE::GFxValue f;
                if (Child(card, (pre + a.id).c_str(), f))
                    f.SetMember("_visible", RE::GFxValue(false));
            }
            hidden += (hidden.empty() ? "" : ",") + a.id;
            RecordBottomEffective(a, "skills", false, 0, 0, 0,
                                  g.meterLeft, g.meterY, g.meterRight - g.meterLeft,
                                  (g.meter.IsDisplayObject() || g.meter.IsObject())
                                      ? MemberNum(g.meter, "_height") : 0.0);
            continue;
        }
        bool isManual = a.skills.mode == "manual";
        const CellLayout& lay = isManual ? layoutAll : layout;
        int idx = isManual ? visibleIdx : autoIdx;
        double cellLeft = lay.CellLeft(idx);
        double s = lay.scale;
        double yOff = 0;
        if (isManual) {
            cellLeft += a.skills.offsetX;
            yOff = a.skills.offsetY;
            manual += (manual.empty() ? "" : ",") + a.id;
        }
        ++visibleIdx;
        if (!isManual) ++autoIdx;
        double frameLeft = cellLeft + plan.frameDX;
        if (isManual) {
            if (manualIdx < static_cast<int>(manualFrameLeft.size()))
                frameLeft = manualFrameLeft[manualIdx];
            ++manualIdx;
        } else if (idx < static_cast<int>(plan.frameLeft.size())) {
            frameLeft = plan.frameLeft[idx];
        }
        double meterTargetW = lay.meterW, meterLeft = cellLeft, labelX = cellLeft,
               valueX = cellLeft;
        double centerY = meterCenterY + yOff;
        double barH = meterH * s;
        if (framesOk) {
            // Fill spans its aligned frame : inset
            // zero, left edge +2 screen px at N=4 (right tip kept), then
            // expand 1 screen px each side :
            // leftInset=0.8345k design (proportional to scale),
            // innerW=frameW, meterLeft=frameLeft+leftInset.
            // No cover, no width cap here.
            double leftInset = 0.8345 * plan.k;
            double innerW = plan.frameW;
            meterTargetW = innerW;
            meterLeft = frameLeft + leftInset;
            barH = statsbar::kFrames[0].bottom - statsbar::kFrames[0].top;
            statsbar::PlaceStatsMeter(g.meter, plan, meterLeft,
                                      g.meterY + yOff, g.meterYScale, innerW);
            if (g.extra) {
                PoolValue pv = ReadPool(a);
                if (pv.ok) DriveMeterClip(g.meter, pv.pct);
            }
            card.SetMember(("dafLast_" + a.id + "_meterX").c_str(),
                           RE::GFxValue(MemberNum(g.meter, "_x")));
            labelX = frameLeft - plan.frameDX;
            valueX = frameLeft - tValueW * s - 16.0;
        } else {
            if (a.skills.width > 0)
                meterTargetW = isManual ? a.skills.width
                                        : std::min(lay.meterW, a.skills.width);
            meterLeft = cellLeft + ref.meterDX * s;
            double origMeterW = std::max(g.meterRight - g.meterLeft, 1.0);
            double ms = meterTargetW / origMeterW;
            double meterX = meterLeft + (g.meterX - g.meterLeft) * ms;
            g.meter.SetMember("_x", RE::GFxValue(meterX));
            g.meter.SetMember("_y", RE::GFxValue(centerY + (g.meterY - meterCenterY) * ms));
            g.meter.SetMember("_xscale", RE::GFxValue(g.meterXScale * ms));
            g.meter.SetMember("_yscale", RE::GFxValue(100.0 * ms));
            g.meter.SetMember("_visible", RE::GFxValue(true));
            if (g.extra) {
                PoolValue pv = ReadPool(a);
                if (pv.ok) DriveMeterClip(g.meter, pv.pct);
            }
            card.SetMember(("dafLast_" + a.id + "_meterX").c_str(), RE::GFxValue(meterX));
            labelX = cellLeft + ref.labelDX * s;
            valueX = cellLeft + ref.valueDX * s;
        }
        RE::GFxValue dLabel, dValue;
        if (!g.extra) {
            // Vanilla text fields themselves, moved/scaled; DAF copies hidden.
            for (const char* pre : {"DAFLabel_", "DAFValue_"}) {
                RE::GFxValue f;
                if (Child(card, (pre + a.id).c_str(), f))
                    f.SetMember("_visible", RE::GFxValue(false));
            }
            dLabel = g.label; dValue = g.value;
        } else {
            dLabel = EnsureTextField(card, "DAFLabel_" + a.id, 600.0 + 2.0 * g.slot,
                                     tLabelW, tLabelH * kTextHeadroom,
                                     MemberStr(g.label, "htmlText"));
            dValue = EnsureTextField(card, "DAFValue_" + a.id, 601.0 + 2.0 * g.slot,
                                     tValueW, tValueH * kTextHeadroom,
                                     MemberStr(g.value, "htmlText"));
        }
        if (framesOk) {
            statsbar::FitStatsText(dLabel, plan, labelX, centerY, tLabelH,
                                   tLabelXS, tLabelYS, s,
                                   std::max(valueX - labelX, 4.0),
                                   tLabelW * (tLabelXS / 100.0) * s);
            statsbar::FitStatsText(dValue, plan, valueX, centerY, tValueH,
                                   tValueXS, tValueYS, s,
                                   std::max(frameLeft - valueX, 4.0),
                                   tValueW * (tValueXS / 100.0) * s);
        } else {
            FitTextField(dLabel, labelX, centerY, tLabelH, tLabelXS, tLabelYS, s, lay.labelSlotW,
                         tLabelW * (tLabelXS / 100.0) * s);
            FitTextField(dValue, valueX, centerY, tValueH, tValueXS, tValueYS, s, lay.valueSlotW,
                         tValueW * (tValueXS / 100.0) * s);
        }
        cells += std::format(" {}[cell {:.0f}..{:.0f} frame={:.0f} labelX={:.0f} valueX={:.0f} meter {:.0f}..{:.0f} centreY={:.1f} barH={:.1f} labelY={:.1f} valueY={:.1f} depth={:.0f}/{:.0f} textH={:.1f}/{:.1f}{}]",
                             a.id, cellLeft, cellLeft + lay.cellW, frameLeft, labelX, valueX,
                             meterLeft, meterLeft + meterTargetW, centerY, barH,
                             MemberNum(dLabel, "_y"), MemberNum(dValue, "_y"),
                             FieldDepth(dLabel), FieldDepth(dValue),
                             MemberNum(dLabel, "textHeight"), MemberNum(dValue, "textHeight"),
                             isManual ? " manual" : "");
        RecordBottomEffective(a, "skills", true, cellLeft, lay.cellW, s,
                              meterLeft, g.meterY + yOff, meterTargetW,
                              MemberNum(g.meter, "_height"));
    }
    {
        std::string geo;
        for (auto& g : groups)
            geo += std::format(" {}[meter {:.0f}..{:.0f} x={:.0f} labelX={:.0f} valueX={:.0f}]",
                               g.attr->id, g.meterLeft, g.meterRight, g.meterX, g.labelX, g.valueX);
        LogBottomOnce(menuName + ":geo", "[DAF Hud] bottom StatsMenu geometry:" + geo);
    }
    LogLayoutOnce(std::format(
        "[DAF Hud] bottom StatsMenu layout N={} visible={} hidden=[{}] manual=[{}] span=({:.0f}..{:.0f}) designW={:.0f} cellW={:.1f} scale={:.3f} meterW={:.1f} labelSlot={:.1f} valueSlot={:.1f} framesOk={} k={:.3f}{} cells:{}",
        nAuto, nVisible, hidden, manual, spanLeft, spanRight, ref.designW,
        layout.cellW, layout.scale, layout.meterW, layout.labelSlotW, layout.valueSlotW, framesOk, plan.k,
        layout.clamped ? " CLAMPED-overlap-risk" : "", cells));
    FlushEffective(false);
    return true;
}

// --- BottomBar surface (inventory/magic/barter/container/crafting/gift) ----
bool ApplyBottomBar(RE::GFxMovieView* movie, const RE::GFxValue& root, const std::string& menuName) {
    RE::GFxValue card;
    std::string path;
    if (!FindClip(root, "playerInfoCard", card, path)) {
        LogBottomOnce(menuName + ":nocard",
            "[DAF Hud] bottom " + menuName + ": playerInfoCard not found (yet), will retry on reopen");
        return false;
    }
    LogBottomOnce(menuName + ":card", "[DAF Hud] bottom " + menuName + " card at " + path);
    // DumpClip/DumpScalars diagnostics removed from the
    // menu-open path (full GFx traversal + ~50 flushed log lines on first
    // open and again at +2s, measured 17 Dec 09:27). F8 dump remains.
    auto rectName = [](int idx) {
        return idx == 24 ? "HealthRect" : idx == 26 ? "StaminaRect" : "MagickaRect";
    };
    RE::GFxValue tRect;
    if (!Child(card, "MagickaRect", tRect)) {
        LogBottomOnce(menuName + ":notemplate",
            "[DAF Hud] WARNING: bottom " + menuName + " MagickaRect missing, fallback: untouched");
        return false;
    }
    // Measure the vanilla rects first. They are born overlapped on this
    // surface (all at the same spot until the card settles, sometimes for
    // good), so a degenerate first sight must never be stashed as the
    // original geometry: that poisoned span is why only the vanilla meter
    // appeared. Sane spread -> stash/use it; overlapped -> synthesise a
    // three-cell span centred on the rects, independent of their birth
    // position, and keep retrying in case they settle later.
    struct RectMeas { double left, right, x, y, xScale; bool visible; };
    std::map<std::string, RectMeas> meas;
    bool anyVisible = false;
    bool anySkillsVisibleVanilla = false;
    for (auto& a : g_attrs) {
        if (a.kind != "vanilla" || a.vanillaIndex < 24 || a.vanillaIndex > 26) continue;
        RE::GFxValue rect;
        if (!Child(card, rectName(a.vanillaIndex), rect)) continue;
        double xMin, xMax, yMin, yMax;
        double left = MemberNum(rect, "_x"), right = left + MemberNum(rect, "_width");
        if (BoundsOf(rect, card, xMin, xMax, yMin, yMax)) { left = xMin; right = xMax; }
        meas[a.id] = {left, right, MemberNum(rect, "_x"), MemberNum(rect, "_y"),
                      MemberNum(rect, "_xscale", 100), MemberBool(rect, "_visible", true)};
        if (a.skills.visible) {
            anySkillsVisibleVanilla = true;
            // A rect we hid ourselves (skills.visible was false) must not
            // read as game-hidden now that it is shown again.
            bool hidByUs = MemberBool(card, ("dafHid_" + a.id).c_str(), false);
            if (meas[a.id].visible || hidByUs) anyVisible = true;
        }
    }
    if (!anySkillsVisibleVanilla) anyVisible = MemberBool(card, "_visible", true);
    int vanillaSeen = static_cast<int>(meas.size());
    if (vanillaSeen == 0) {
        LogBottomOnce(menuName + ":norects",
            "[DAF Hud] WARNING: bottom " + menuName + " no vanilla rects found, fallback: untouched");
        return false;
    }
    double curLeft = 1e9, curRight = -1e9, avgW = 0, centerSum = 0;
    std::vector<double> lefts;
    for (auto& [id, m] : meas) {
        curLeft = std::min(curLeft, m.left);
        curRight = std::max(curRight, m.right);
        avgW += m.right - m.left;
        centerSum += (m.left + m.right) / 2.0;
        lefts.push_back(m.left);
    }
    avgW /= vanillaSeen;
    std::sort(lefts.begin(), lefts.end());
    double minLeftDiff = 1e9;
    for (std::size_t i = 1; i < lefts.size(); ++i)
        minLeftDiff = std::min(minLeftDiff, lefts[i] - lefts[i - 1]);
    bool sane = vanillaSeen >= 2 && avgW > 5 && (curRight - curLeft) > avgW * 1.8 &&
                minLeftDiff > avgW * 0.3;
    // Stashed originals, if a previous apply already saw a sane spread.
    double stashLeft = 1e9, stashRight = -1e9, stashAvgW = 0;
    bool haveStash = true;
    for (auto& a : g_attrs) {
        if (!meas.count(a.id)) continue;
        std::string base = std::string("dafO_") + rectName(a.vanillaIndex);
        double l, r;
        if (!PeekNum(card, base + "_left", l) || !PeekNum(card, base + "_right", r)) {
            haveStash = false;
            break;
        }
        stashLeft = std::min(stashLeft, l);
        stashRight = std::max(stashRight, r);
        stashAvgW += r - l;
    }
    if (haveStash) stashAvgW /= vanillaSeen;
    bool stashSane = haveStash && stashAvgW > 5 && (stashRight - stashLeft) > stashAvgW * 1.8;
    bool synthesized = false;
    double spanLeft, spanRight, refMeterW;
    auto stashCurrent = [&]() {
        for (auto& a : g_attrs) {
            auto it = meas.find(a.id);
            if (it == meas.end()) continue;
            std::string base = std::string("dafO_") + rectName(a.vanillaIndex);
            card.SetMember((base + "_left").c_str(), RE::GFxValue(it->second.left));
            card.SetMember((base + "_right").c_str(), RE::GFxValue(it->second.right));
            card.SetMember((base + "_x").c_str(), RE::GFxValue(it->second.x));
            card.SetMember((base + "_y").c_str(), RE::GFxValue(it->second.y));
            card.SetMember((base + "_xs").c_str(), RE::GFxValue(it->second.xScale));
        }
        stashLeft = curLeft; stashRight = curRight; stashAvgW = avgW; stashSane = true;
    };
    if (sane && !stashSane) {
        stashCurrent();  // first sane sight (or overwrite a poisoned stash)
    } else if (sane && stashSane) {
        // Game moved the rects since our last layout (card frame/slide-in):
        // current positions are the new originals.
        for (auto& a : g_attrs) {
            auto it = meas.find(a.id);
            if (it == meas.end()) continue;
            double stashX, lastX;
            std::string base = std::string("dafO_") + rectName(a.vanillaIndex);
            if (PeekNum(card, base + "_x", stashX) &&
                PeekNum(card, "dafLast_" + a.id + "_rectX", lastX) &&
                std::abs(it->second.x - lastX) > 1.5 && std::abs(it->second.x - stashX) > 1.5) {
                Log(std::format("[DAF Hud] bottom {} re-stashed rect geometry (game moved {})",
                                menuName, a.id));
                stashCurrent();
                break;
            }
        }
    }
    double cardSpanL, cardSpanR;
    if (PeekNum(card, "dafSpanL", cardSpanL) && PeekNum(card, "dafSpanR", cardSpanR) &&
        cardSpanR > cardSpanL) {
        // Our own layout already moved the rects; the stashed span is the
        // only trustworthy original. Remeasuring here shrank the span on
        // every reapply (measured 19:03, span 411 -> 295).
        synthesized = true;
        refMeterW = 119.0;
        spanLeft = cardSpanL;
        spanRight = cardSpanR;
    } else if (stashSane && false) {
        spanLeft = stashLeft;
        spanRight = stashRight;
        refMeterW = stashAvgW;
    } else {
        synthesized = true;
        refMeterW = std::max(avgW, 40.0);
        // Vanilla rects are born stacked at the right of the card, alpha 0,
        // one shown at a time when its pool is damaged. A complete row
        // therefore cannot use their birth span: it uses the whole card
        // width and sits in a band above the card content (see yOff below),
        // so carry-weight/gold text is never covered.
        double bxMin, bxMax, byMin, byMax;
        if (BoundsOf(card, card, bxMin, bxMax, byMin, byMax) && bxMax - bxMin > 200) {
            spanLeft = bxMin;
            spanRight = bxMax;
        } else {
            double designW = refMeterW * 1.15;
            double center = centerSum / vanillaSeen;
            spanLeft = center - designW * 3.0 / 2.0;
            spanRight = center + designW * 3.0 / 2.0;
        }
        card.SetMember("dafSpanL", RE::GFxValue(spanLeft));
        card.SetMember("dafSpanR", RE::GFxValue(spanRight));
        LogBottomOnce(menuName + ":overlapped",
            std::format("[DAF Hud] bottom {} rects overlapped/degenerate (span={:.0f} avgW={:.0f} seen={}), synthesised span=({:.0f}..{:.0f}) centred on rects",
                        menuName, curRight - curLeft, avgW, vanillaSeen, spanLeft, spanRight));
    }
    CellRef ref;
    ref.meterW = refMeterW;
    ref.designW = refMeterW * 1.15;
    ref.labelDX = 0;
    ref.valueDX = 0;
    ref.meterDX = (ref.designW - refMeterW) / 2.0;  // meter centred in cell

    // One label template/geometry for every attribute on this surface
    // (vanilla and extra alike), so no attribute gets its own size.
    RE::GFxValue labelTempl;
    std::string labelTemplPath;
    if (!Child(card, "DamageLabel", labelTempl) &&
        !Child(card, "ArmorRatingLabel", labelTempl) &&
        !Child(card, "CarryWeightLabel", labelTempl) &&
        !FindByName(card, "DamageLabel", 2, labelTempl, labelTemplPath, ""))
        labelTempl = tRect;
    std::string labelTemplHtml = MemberStr(labelTempl, "htmlText");
    std::string labelFace = FontAttr(labelTemplHtml, "face", "$EverywhereMediumFont");
    double labelFontSize = 16;
    try { labelFontSize = std::stod(FontAttr(labelTemplHtml, "size", "16")); } catch (...) {}
    double labelBaseH = std::max(MemberNum(labelTempl, "_height"), labelFontSize * 1.25);
    double labelCreateW = ref.designW;
    double labelCreateH = labelBaseH * kTextHeadroom;
    auto bottomLabelHtml = [&](const BottomAttr& a, const PoolValue& v) {
        std::string text = Upper(DisplayOf(a)) + " " + (v.ok ? ValueText(v) : std::string("--/--"));
        return std::format(
            "<p align=\"center\"><font face=\"{}\" size=\"{:.0f}\" color=\"#999999\">{}</font></p>",
            labelFace, labelFontSize, HtmlEscape(text));
    };
    struct Group {
        BottomAttr* attr; RE::GFxValue rect, label; bool extra; int slot = 0;
        double left, right, x, xScale, y;
    };
    std::vector<Group> groups;
    int attrSlot = 0;
    for (auto& a : g_attrs) {
        Group g{}; g.attr = &a; g.slot = attrSlot++;
        g.extra = !(a.kind == "vanilla" && a.vanillaIndex >= 24 && a.vanillaIndex <= 26);
        if (!g.extra) {
            if (!Child(card, rectName(a.vanillaIndex), g.rect) || !meas.count(a.id)) continue;
            auto& m = meas[a.id];
            if (stashSane) {
                std::string base = std::string("dafO_") + rectName(a.vanillaIndex);
                g.left = OrigNum(card, base + "_left", m.left);
                g.right = OrigNum(card, base + "_right", m.right);
                g.x = OrigNum(card, base + "_x", m.x);
                g.y = OrigNum(card, base + "_y", m.y);
                g.xScale = OrigNum(card, base + "_xs", m.xScale);
            } else {
                // Synthesised: every rect shares the template footprint; the
                // cell layout below gives each its own place.
                double center = (spanLeft + spanRight) / 2.0;
                g.left = center - refMeterW / 2.0;
                g.right = center + refMeterW / 2.0;
                g.x = g.left + (m.x - m.left);
                g.y = m.y;
                g.xScale = m.xScale;
            }
        } else {
            std::string name = "DAFRect_" + a.id;
            if (!a.skills.visible && !Child(card, name.c_str(), g.rect)) {
                double center = (spanLeft + spanRight) / 2.0;
                g.left = center - refMeterW / 2.0;
                g.right = center + refMeterW / 2.0;
                g.x = g.left;
                g.y = MemberNum(tRect, "_y");
                g.xScale = MemberNum(tRect, "_xscale", 100);
                groups.push_back(g);
                continue;
            }
            if (!Child(card, name.c_str(), g.rect)) {
                RE::GFxValue depthVal;
                double depth = 960;
                if (tRect.Invoke("getDepth", &depthVal) && depthVal.IsNumber())
                    depth = depthVal.GetNumber() + 40 + g.slot * 2;
                std::array<RE::GFxValue, 2> args{RE::GFxValue(name.c_str()), RE::GFxValue(depth)};
                RE::GFxValue result;
                bool ok = tRect.Invoke("duplicateMovieClip", &result, args.data(), 2);
                if (!Child(card, name.c_str(), g.rect)) {
                    Log(std::format("[DAF Hud] WARNING: bottom duplicateMovieClip {} ok={} but not in tree",
                                    name, ok));
                    continue;
                }
                RE::GFxValue inner;
                std::string innerPath;
                if (FindByName(g.rect, "Meter_mc", 3, inner, innerPath, ""))
                    ApplyTintMovie(movie, inner, a.color.empty() ? "#7AC74F" : a.color, a.id);
                Log(std::format("[DAF Hud] bottom {} cloned rect {} depth={:.0f}", menuName, name, depth));
            }
            PoolValue v = ReadPool(a);
            if (v.ok) DriveMeterClip(g.rect, v.pct);
            if (stashSane) {
                g.left = OrigNum(card, "dafO_MagickaRect_left", MemberNum(tRect, "_x"));
                g.right = OrigNum(card, "dafO_MagickaRect_right", MemberNum(tRect, "_x"));
                g.x = OrigNum(card, "dafO_MagickaRect_x", MemberNum(tRect, "_x"));
                g.y = OrigNum(card, "dafO_MagickaRect_y", MemberNum(tRect, "_y"));
                g.xScale = OrigNum(card, "dafO_MagickaRect_xs", MemberNum(tRect, "_xscale", 100));
            } else {
                double center = (spanLeft + spanRight) / 2.0;
                g.left = center - refMeterW / 2.0;
                g.right = center + refMeterW / 2.0;
                g.x = g.left;  // _x offset from bounds left, from template meas
                for (auto& va : g_attrs)
                    if (va.vanillaIndex == 25 && meas.count(va.id))
                        g.x = g.left + (meas[va.id].x - meas[va.id].left);
                g.y = MemberNum(tRect, "_y");
                g.xScale = MemberNum(tRect, "_xscale", 100);
            }
            // This surface has no attribute labels/values for the vanilla
            // pools either; add a compact name+value above the extra meter
            // in the card's own label style so the attribute is identified.
            if (a.skills.visible) {
                g.label = EnsureTextField(card, "DAFLabel_" + a.id, 600.0 + 2.0 * g.slot,
                                          labelCreateW, labelCreateH, bottomLabelHtml(a, v));
                g.rect.SetMember("dafLabelName", RE::GFxValue(("DAFLabel_" + a.id).c_str()));
            }
        }
        groups.push_back(g);
    }
    if (groups.empty()) return false;
    int nVisible = 0, nAuto = 0;
    for (auto& g : groups) {
        if (!g.attr->skills.visible) continue;
        ++nVisible;
        if (g.attr->skills.mode == "auto") ++nAuto;
    }
    // Same cell logic as StatsMenu: autos partition the span, manual groups
    // leave the flow and sit at their would-be cell plus offset, hidden
    // groups leave the flow and are hidden. Rect width is normalised to
    // the cell meter slot whatever its native width.
    CellLayout layout = ComputeCellLayout(spanLeft, spanRight, nAuto, ref);
    CellLayout layoutAll = ComputeCellLayout(spanLeft, spanRight, nVisible, ref);
    int autoIdx = 0, visibleIdx = 0;
    std::string cells, hidden, manual;
    for (auto& g : groups) {
        auto& a = *g.attr;
        if (!a.skills.visible) {
            if (g.rect.IsDisplayObject() || g.rect.IsObject())
                g.rect.SetMember("_visible", RE::GFxValue(false));
            card.SetMember(("dafHid_" + a.id).c_str(), RE::GFxValue(true));
            RE::GFxValue label;
            if (Child(card, ("DAFLabel_" + a.id).c_str(), label))
                label.SetMember("_visible", RE::GFxValue(false));
            hidden += (hidden.empty() ? "" : ",") + a.id;
            RecordBottomEffective(a, "inventory", false, 0, 0, 0, g.left, g.y,
                                  g.right - g.left,
                                  (g.rect.IsDisplayObject() || g.rect.IsObject())
                                      ? MemberNum(g.rect, "_height") : 0.0);
            continue;
        }
        bool wasHidByUs = MemberBool(card, ("dafHid_" + a.id).c_str(), false);
        card.SetMember(("dafHid_" + a.id).c_str(), RE::GFxValue(false));
        bool isManual = a.skills.mode == "manual";
        const CellLayout& lay = isManual ? layoutAll : layout;
        int idx = isManual ? visibleIdx : autoIdx;
        double cellLeft = lay.CellLeft(idx);
        double s = lay.scale;
        double yOff = 0;
        if (isManual) {
            cellLeft += a.skills.offsetX;
            yOff = a.skills.offsetY;
            manual += (manual.empty() ? "" : ",") + a.id;
        }
        ++visibleIdx;
        if (!isManual) ++autoIdx;
        double meterTargetW = lay.meterW;
        if (a.skills.width > 0)
            meterTargetW = isManual ? a.skills.width : std::min(lay.meterW, a.skills.width);
        double origW = std::max(g.right - g.left, 1.0);
        double r = meterTargetW / origW;
        double meterLeft = cellLeft + ref.meterDX * s;
        double rectX = meterLeft + (g.x - g.left) * r;
        double bandY = -34.0;  // row band above the card content
        g.rect.SetMember("_x", RE::GFxValue(rectX));
        g.rect.SetMember("_y", RE::GFxValue(g.y + bandY + yOff));
        g.rect.SetMember("_xscale", RE::GFxValue(g.xScale * r));
        // The game keeps these rects alpha 0 and fades in only the damaged
        // pool; a complete row must force alpha, reapplied every few frames.
        g.rect.SetMember("_visible", RE::GFxValue(true));
        g.rect.SetMember("_alpha", RE::GFxValue(100.0));
        (void)wasHidByUs; (void)anyVisible;
        card.SetMember(("dafLast_" + a.id + "_rectX").c_str(), RE::GFxValue(rectX));
        if (!g.extra && !(g.label.IsDisplayObject() || g.label.IsObject())) {
            PoolValue v = ReadPool(a);
            g.label = EnsureTextField(card, "DAFLabel_" + a.id, 600.0 + 2.0 * g.slot,
                                      labelCreateW, labelCreateH, bottomLabelHtml(a, v));
        } else if (g.label.IsDisplayObject() || g.label.IsObject()) {
            // Refresh the value text through the same fixed-slot ensure
            // (keeps the field, updates htmlText only).
            PoolValue v = ReadPool(a);
            g.label = EnsureTextField(card, "DAFLabel_" + a.id, 600.0 + 2.0 * g.slot,
                                      labelCreateW, labelCreateH, bottomLabelHtml(a, v));
        }
        double labelY = 0, labelDepth = -1;
        if (g.label.IsDisplayObject() || g.label.IsObject()) {
            // Label derived from the bar rect of the same cell: centred
            // on the cell, its glyph centre one gap above the bar top.
            // The old code set _width after _xscale (rewriting the
            // scale) and placed _y at a fixed unscaled offset, so the
            // gap and distortion changed with N.
            double bx0 = 0, bx1 = 0, by0 = 0, by1 = 0;
            double barTop = g.y + bandY + yOff;
            double barH = std::max(MemberNum(g.rect, "_height"), 1.0);
            if (BoundsOf(g.rect, card, bx0, bx1, by0, by1) && by1 > by0) {
                barTop = by0;
                barH = by1 - by0;
            }
            double gap = barH * 0.3;
            double labelCenterY = barTop - gap - (labelBaseH / 2.0) * s;
            FitTextField(g.label, cellLeft + (lay.cellW - labelCreateW * s) / 2.0,
                         labelCenterY, labelBaseH, 100, 100, s, lay.cellW,
                         labelCreateW * s);
            g.label.SetMember("_alpha", RE::GFxValue(100.0));
            labelY = MemberNum(g.label, "_y");
            labelDepth = FieldDepth(g.label);
        }
        cells += std::format(" {}[cell {:.0f}..{:.0f} rect {:.0f}..{:.0f} y={:.0f} labelY={:.1f} depth={:.0f}{}]",
                             a.id, cellLeft, cellLeft + lay.cellW, meterLeft,
                             meterLeft + meterTargetW, g.y + yOff, labelY, labelDepth,
                             isManual ? " manual" : "");
        RecordBottomEffective(a, "inventory", true, cellLeft, lay.cellW, s,
                              meterLeft, g.y + yOff, meterTargetW,
                              MemberNum(g.rect, "_height"));
    }
    {
        std::string geo;
        for (auto& g : groups)
            geo += std::format(" {}[rect {:.0f}..{:.0f} x={:.0f} y={:.0f} vis={}]", g.attr->id, g.left,
                               g.right, g.x, g.y, MemberBool(g.rect, "_visible", true));
        LogBottomOnce(menuName + ":geo", "[DAF Hud] bottom " + menuName + " geometry:" + geo);
    }
    LogLayoutOnce(std::format(
        "[DAF Hud] bottom {} layout N={} visible={} hidden=[{}] manual=[{}] span=({:.0f}..{:.0f}){} designW={:.0f} cellW={:.1f} scale={:.3f} meterW={:.1f} cardVisible={}{} cells:{}",
        menuName, nAuto, nVisible, hidden, manual, spanLeft, spanRight,
        synthesized ? " synthesised" : "", ref.designW, layout.cellW, layout.scale,
        layout.meterW, anyVisible, layout.clamped ? " CLAMPED-overlap-risk" : "", cells));
    FlushEffective(false);
    return true;
}

const std::vector<std::string>& BottomMenus() {
    static const std::vector<std::string> menus = {
        "StatsMenu", "InventoryMenu", "MagicMenu", "BarterMenu",
        "ContainerMenu", "CraftingMenu", "GiftMenu"};
    return menus;
}
bool IsBottomMenu(const std::string& name) {
    for (auto& m : BottomMenus()) if (m == name) return true;
    return false;
}
// : the bottom bar was fully reapplied on every schedule retry
// (7 per open) and every 6 HUD frames, rewriting GFx geometry/html/tint
// and flushing log lines each time, with no change check. Now: at most 4
// settle applies per (movie, config+values signature); identical
// reapplies are skipped and counted. A config or value change resets the
// settle count and reapplies immediately. Perf summary logs on close.
struct BottomPerf {
    std::uintptr_t movie = 0;
    std::string sig;
    int applies = 0, skips = 0, settle = 0;
    double totalMs = 0, maxMs = 0;
};
std::map<std::string, BottomPerf> g_bottomPerf;
std::string BottomSignature() {
    std::string sig = g_signature;
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* owner = player ? player->AsActorValueOwner() : nullptr;
    for (auto& a : g_attrs) {
        sig += "|" + a.id + ":";
        std::int32_t av = a.kind == "vanilla" ? a.vanillaIndex : a.avIndex;
        if (owner && av >= 0) {
            auto v = static_cast<RE::ActorValue>(av);
            sig += std::format("{:.1f}/{:.1f}", owner->GetActorValue(v),
                               owner->GetBaseActorValue(v));
        } else sig += "?";
    }
    return sig;
}
void LogBottomPerf(const std::string& menuName) {
    auto it = g_bottomPerf.find(menuName);
    if (it == g_bottomPerf.end()) return;
    auto& pf = it->second;
    if (pf.applies || pf.skips)
        Log(std::format("[DAF Hud] perf bottom {} applies={} skips={} totalMs={:.1f} maxMs={:.1f}",
                        menuName, pf.applies, pf.skips, pf.totalMs, pf.maxMs));
    g_bottomPerf.erase(it);
}
void UpdateBottomBars() {
    if (!g_inGame) TryEnableBarDriving("bottom bar menu update", true);
    if (!g_inGame || g_attrs.empty()) return;
    auto* ui = RE::UI::GetSingleton();
    if (!ui) return;
    for (auto& menuName : BottomMenus()) {
        auto menu = ui->GetMenu(menuName);
        if (!menu || !menu->uiMovie) continue;
        auto& pf = g_bottomPerf[menuName];
        auto moviePtr = reinterpret_cast<std::uintptr_t>(menu->uiMovie.get());
        std::string sig = BottomSignature();
        if (pf.movie != moviePtr) { pf = BottomPerf{}; pf.movie = moviePtr; pf.sig = sig; }
        if (sig != pf.sig) { pf.sig = sig; pf.settle = 0; }
        if (pf.settle >= 4) { ++pf.skips; continue; }
        RE::GFxValue root;
        if (!menu->uiMovie->GetVariable(&root, "_root")) continue;
        auto t0 = std::chrono::steady_clock::now();
        if (menuName == "StatsMenu") ApplyStatsBottom(menu->uiMovie.get(), root, menuName);
        else ApplyBottomBar(menu->uiMovie.get(), root, menuName);
        double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0).count();
        ++pf.applies; ++pf.settle; pf.totalMs += ms; pf.maxMs = std::max(pf.maxMs, ms);
    }
}
void CheckConfigReload(const char* trigger) {
    LoadReloadSettings();
    auto t0 = std::chrono::steady_clock::now();
    bool changed = LoadBars(false);
    double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t0).count();
    Log(std::format("[DAF Hud] perf config reload check ({}) {:.1f}ms changed={}",
                    trigger, ms, changed));
    if (changed) {
        Log("[DAF Hud] config reloaded (JSON changed), bars re-ensured idempotently");
        g_bottomLogged.clear();
        g_layoutLogged.clear();
        g_bottomPerf.clear();
        UpdateBottomBars();
    }
}
void ScheduleBottomUpdate(const std::string& menuName) {
    // The card slides in and switches type frames after opening; reapply a
    // few times so the final layout lands on the settled surface. Values
    // do not change while paused; identical reapplies are cache-skipped.
    std::thread([menuName]() {
        for (int delay : {0, 200, 600, 1500}) {  // settle applies; cache skips the rest
            if (delay) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
            if (auto* task = SKSE::GetTaskInterface())
                task->AddTask([]() { UpdateBottomBars(); });
        }
        (void)menuName;
    }).detach();
}

namespace Hooks {
using AdvanceMovie_t = void (*)(RE::HUDMenu*, float, std::uint32_t);
AdvanceMovie_t g_origAdvance = nullptr;
void AdvanceMovie(RE::HUDMenu* menu, float interval, std::uint32_t currentTime) {
    g_origAdvance(menu, interval, currentTime);
    ++g_frame;
    // No config poll here (DPF model): reload checks run
    // only on the configured triggers, menu open / hotkey, in Sink.
    UpdateBars(menu, interval);
    if ((g_frame % 6) == 0) UpdateBottomBars();
    if ((g_frame % 120) == 0) FlushEffective(false);
}
void Install() {
    REL::Relocation<std::uintptr_t> vtbl{RE::HUDMenu::VTABLE[0]};
    g_origAdvance = reinterpret_cast<AdvanceMovie_t>(vtbl.write_vfunc(5, &AdvanceMovie));
    Log(std::format("[DAF Hud] HUDMenu AdvanceMovie hook installed (vtable slot 05, orig={:X})",
                    reinterpret_cast<std::uintptr_t>(g_origAdvance)));
}
}  // namespace Hooks

// ---- F8 targeted dump (kept from Phase 1 probe) --------------------------
void DumpTargeted() {
    auto* ui = RE::UI::GetSingleton();
    if (!ui) return;
    if (auto hud = ui->GetMenu<RE::HUDMenu>()) {
        auto& data = hud->GetRuntimeData();
        Log(std::format("[DAF Hud] dump HUDMenu objects={}", data.objects.size()));
        auto meter = [](const char* label, RE::ActorValueMeter* m) {
            if (!m) { Log(std::format("[DAF Hud] meter {} = null", label)); return; }
            Log(std::format("[DAF Hud] meter {} actorValue={} setPctName='{}' fillPct={:.2f}",
                            label, static_cast<std::uint32_t>(m->actorValue),
                            m->setPctName.c_str() ? m->setPctName.c_str() : "", m->fillPct));
        };
        meter("health", data.health); meter("stamina", data.stamina); meter("magicka", data.magicka);
        RE::GFxValue base;
        if (GetHudBase(hud.get(), base)) {
            base.VisitMembers([](const char* name, const RE::GFxValue& val) {
                if (name && val.IsDisplayObject())
                    Log(std::format("[DAF Hud] dump base.{} _x={} _y={} _width={} _height={} _visible={} _alpha={}",
                                    name, MemberStr(val, "_x"), MemberStr(val, "_y"), MemberStr(val, "_width"),
                                    MemberStr(val, "_height"), MemberStr(val, "_visible"), MemberStr(val, "_alpha")));
            });
        }
    } else Log("[DAF Hud] dump: HUDMenu not present");
    if (auto lu = ui->GetMenu<RE::LevelUpMenu>()) {
        Log(std::format("[DAF Hud] dump LevelUpMenu playerLeveled={}", lu->GetRuntimeData().playerLeveled));
        RE::GFxValue root;
        if (lu->uiMovie && lu->uiMovie->GetVariable(&root, "_root")) {
            RE::GFxValue mc;
            if (Child(root, "LevelUpMenu_mc", mc)) {
                mc.VisitMembers([](const char* name, const RE::GFxValue& val) {
                    if (name && val.IsDisplayObject())
                        Log(std::format("[DAF Hud] dump LevelUpMenu_mc.{} _x={} _y={} _width={} _height={} _visible={} label='{}'",
                                        name, MemberStr(val, "_x"), MemberStr(val, "_y"), MemberStr(val, "_width"),
                                        MemberStr(val, "_height"), MemberStr(val, "_visible"), MemberStr(val, "label")));
                });
            }
        }
    } else Log("[DAF Hud] dump: LevelUpMenu not present");
}

class Sink : public RE::BSTEventSink<RE::MenuOpenCloseEvent>, public RE::BSTEventSink<RE::InputEvent*> {
    bool g_shiftHeld = false;
public:
    static Sink* Get() { static Sink s; return &s; }
    RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* e,
                                          RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override {
        if (e) {
            std::string name = e->menuName.c_str() ? e->menuName.c_str() : "";
            if (name == RE::HUDMenu::MENU_NAME || name == RE::LevelUpMenu::MENU_NAME || IsBottomMenu(name))
                Log(std::format("[DAF Hud] menu '{}' {}", name, e->opening ? "opened" : "closed"));
            if (e->opening && name == RE::MainMenu::MENU_NAME) {
                if (g_inGame || g_preLoad)
                    Log("[DAF Hud] main menu opened, bar driving gate reset");
                g_inGame = false;
                g_preLoad = false;
            }
            if (e->opening && (name == RE::HUDMenu::MENU_NAME || IsBottomMenu(name)) && !g_inGame) {
                Log(std::format("[DAF Hud] WARNING: bar menu '{}' opened with bar driving OFF, trying to enable (coc path?)", name));
                TryEnableBarDriving(name.c_str(), true);
            }
            if (e->opening) {
                LoadReloadSettings();
                if (g_hotReloadOnMenuOpen) CheckConfigReload("menu open");
            }
            if (e->opening && IsBottomMenu(name)) ScheduleBottomUpdate(name);
            if (!e->opening && IsBottomMenu(name)) { LogBottomPerf(name); FlushEffective(true); }
        }
        return RE::BSEventNotifyControl::kContinue;
    }
    RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* ptr,
                                          RE::BSTEventSource<RE::InputEvent*>*) override {
        if (!ptr) return RE::BSEventNotifyControl::kContinue;
        for (auto* ev = *ptr; ev; ev = ev->next) {
            if (ev->GetEventType() != RE::INPUT_EVENT_TYPE::kButton) continue;
            auto* btn = ev->AsButtonEvent();
            if (btn && btn->IsDown() && btn->HeldDuration() == 0.0f && btn->GetIDCode() == 0x42) {  // F8
                if (auto* task = SKSE::GetTaskInterface()) task->AddTask([]() { DumpTargeted(); });
            }
            if (btn && (btn->GetIDCode() == 0x2A || btn->GetIDCode() == 0x36))
                g_shiftHeld = btn->IsPressed() || btn->IsHeld();
            if (btn && btn->IsDown() && btn->HeldDuration() == 0.0f &&
                btn->GetDevice() == RE::INPUT_DEVICE::kKeyboard) {
                LoadReloadSettings();
                if (g_hotReloadOnHotkey && btn->GetIDCode() == g_hotReloadKeyCode &&
                    (!g_hotReloadRequireShift || g_shiftHeld)) {
                    Log("[DAF Hud] hot-reload hotkey pressed");
                    if (auto* task = SKSE::GetTaskInterface())
                        task->AddTask([]() { CheckConfigReload("hotkey"); });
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
    SKSE::log::critical("[DAF Hud] Address Library missing: {}", path);
    return false;
}
}  // namespace

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    Log("[DAF Hud] plugin load (Phase 2, hudmenu injection)");
    if (!AddressLibraryPresent()) return false;
    Hooks::Install();
    RE::UI::GetSingleton()->AddEventSink<RE::MenuOpenCloseEvent>(Sink::Get());
    SKSE::GetMessagingInterface()->RegisterListener([](SKSE::MessagingInterface::Message* msg) {
        if (msg->type == SKSE::MessagingInterface::kDataLoaded) {
            LoadReloadSettings();
            Log(std::format("[DAF Hud] first load mandatory (all mods applied), hotReload menuOpen={} hotkey={} requireShift={} key=0x{:X}",
                            g_hotReloadOnMenuOpen, g_hotReloadOnHotkey,
                            g_hotReloadRequireShift, g_hotReloadKeyCode));
            LoadBars(true);
            TryEnableBarDriving("kDataLoaded", false);
        } else if (msg->type == SKSE::MessagingInterface::kInputLoaded) {
            RE::BSInputDeviceManager::GetSingleton()->AddEventSink(
                static_cast<RE::BSTEventSink<RE::InputEvent*>*>(Sink::Get()));
        } else if (msg->type == SKSE::MessagingInterface::kPreLoadGame) {
            g_inGame = false;
            g_preLoad = true;
            Log("[DAF Hud] pre load game, bar driving paused");
        } else if (msg->type == SKSE::MessagingInterface::kPostLoadGame ||
                   msg->type == SKSE::MessagingInterface::kNewGame) {
            if (auto* task = SKSE::GetTaskInterface())
                task->AddTask([]() {
                    LoadBars(true);
                    g_preLoad = false;
                    g_inGame = true;
                    Log("[DAF Hud] post load game, bar driving enabled");
                });
        }
    });
    return true;
}
