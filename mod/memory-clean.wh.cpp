// ==WindhawkMod==
// @id              memory-clean
// @name            Memory Clean
// @description     Memory and CPU use next to the taskbar clock; frees memory and ends programs
// @version         0.2.0
// @author          Hyeon
// @include         explorer.exe
// @architecture    x86-64
// @compilerOptions -lcomctl32 -ldwmapi -ldwrite -lgdi32 -lntdll -lole32 -loleaut32 -lpsapi -lruntimeobject -lshell32 -lshlwapi -ltaskschd -luuid -lversion -lbcrypt
// ==/WindhawkMod==

// SPDX-License-Identifier: GPL-3.0-only
// Source code is published under The GNU General Public License v3.0.
// Third-party sources and licenses: THIRD_PARTY.md in the repository root.

// Windhawk reads the readme and the settings below line by line (the settings as YAML): never rewrapped.
// clang-format off
// ==WindhawkModReadme==
/*
# Memory Clean

A RAM module next to the taskbar clock shows how much memory is in use, or a chip the
CPU use, or both; a right click switches the two. PillTaskbar's islands over a hidden
taskbar can show them too. Clicking the icon
opens a window beside it: free memory now, see which programs use the most memory and
CPU and end them, and set automatic cleaning and programs to leave alone.

Clearing the standby list, the file cache and the other system-wide lists needs
administrator rights. An optional helper, installed once with one UAC prompt, does
that part through a scheduled task and exits as soon as it is done. Without it only
the working sets of your own programs are trimmed.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- widget:
  - refreshSeconds: 2
    $name: 새로 고침 간격(초)
  $name: 위젯
- pill:
  - theme: system
    $name: 테마
    $description: 위젯과 창의 라이트와 다크 테마입니다. Bloom 애드온으로 쓰면 Bloom의 테마를 따릅니다
    $options:
    - system: Windows 작업표시줄 테마
    - dark: 다크
    - light: 라이트
  - glass: true
    $name: 유리 효과
    $description: 끄면 창이 블러 없이 테마 색으로 칠해집니다
  - uiStyle: default
    $name: 스타일
    $description: 창의 모양. Bloom 애드온으로 쓰면 Bloom의 스타일을 따릅니다
    $options:
    - default: 기본
    - dew: 글래스
  $name: 모양
*/
// ==/WindhawkModSettings==
// clang-format on

#include <windows.h>

#include <bcrypt.h>

#include <dwmapi.h>
#include <dwrite.h>
#include <psapi.h>
#include <robuffer.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <taskschd.h>
#include <winternl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#undef GetCurrentTime

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Input.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Windows.UI.ViewManagement.h>
#include <winrt/Windows.UI.Xaml.Automation.h>
#include <winrt/Windows.UI.Xaml.Controls.Primitives.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Documents.h>
#include <winrt/Windows.UI.Xaml.Input.h>
#include <winrt/Windows.UI.Xaml.Media.Imaging.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.Shapes.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/base.h>

#ifdef BLOOM_WIDGET
#include "widget_api.h"
#else
#include <windhawk_utils.h>
#endif

#include "../build/gen/helper_sha256.h"  // written by build.sh from the helper it built
#include "../common/memclean_protocol.h"
#include "bloom_settings.h"
#include "bloom_xaml.h"
#ifndef BLOOM_WIDGET
#include "tray_thread.h"
#endif

namespace wf = winrt::Windows::Foundation;
namespace wdj = winrt::Windows::Data::Json;
namespace wux = winrt::Windows::UI::Xaml;
namespace wuxc = winrt::Windows::UI::Xaml::Controls;
namespace wuxm = winrt::Windows::UI::Xaml::Media;
namespace wuxs = winrt::Windows::UI::Xaml::Shapes;
namespace ui = bloom::ui;
using winrt::box_value;
using namespace memclean;

namespace {

// ============================================================================
// Basics: unloading, language, paths, files
// ============================================================================

std::atomic<bool> g_unloading;
std::atomic<int> g_pending;  // worker threads still running
// Set with g_unloading: what a thread waits on beside its own work, so the unload never
// finds it asleep. Null only if Windows gave no event; the waits below then go by time.
HANDLE g_unloadEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

enum class Woke { kUnload, kSignal, kTimeout };

// Waits up to `ms` for `handle` (null: only for the time to pass), and for the unload.
Woke WaitOrUnload(HANDLE handle, DWORD ms) {
    HANDLE handles[2];
    DWORD count = 0;
    if (g_unloadEvent) handles[count++] = g_unloadEvent;
    DWORD first = count;  // where `handle` is
    if (handle && handle != INVALID_HANDLE_VALUE) handles[count++] = handle;
    DWORD got = WAIT_TIMEOUT;
    if (!count) {
        Sleep(std::min<DWORD>(ms, 100));
    } else {
        got = WaitForMultipleObjects(count, handles, FALSE, ms);
        if (got == WAIT_FAILED) Sleep(std::min<DWORD>(ms, 100));  // never a busy loop
    }
    if (g_unloading) return Woke::kUnload;
    if (got == WAIT_TIMEOUT || got == WAIT_FAILED) return Woke::kTimeout;
    return got - WAIT_OBJECT_0 >= first ? Woke::kSignal : Woke::kUnload;
}

std::atomic<bool> g_korean = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_KOREAN;
PCWSTR T(PCWSTR ko, PCWSTR en) {
    return g_korean ? ko : en;
}

std::wstring Format(PCWSTR format, ...) {
    wchar_t buffer[512];
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(buffer, _TRUNCATE, format, args);
    va_end(args);
    return buffer;
}

std::wstring Lower(std::wstring s) {
    CharLowerBuffW(s.data(), DWORD(s.size()));
    return s;
}

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR path = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &path))) out = path;
    CoTaskMemFree(path);
    return out;
}

// The shell is asked for the folder above the data folder once (it does not move while
// explorer runs); an answer that failed is not kept. From any thread.
std::wstring DataDir() {
#ifdef BLOOM_WIDGET
    return bloom::widget::folder;
#else
    static std::mutex lock;
    static std::wstring local;
    std::lock_guard guard(lock);
    if (local.empty()) local = KnownFolder(FOLDERID_LocalAppData);
    return local + L"\\" + kDataFolder;
#endif
}

// The folder this DLL was loaded from: the add-on's run copy, which also holds the helper.
std::wstring ModuleDir() {
    HMODULE module = nullptr;
    wchar_t path[MAX_PATH];
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)&ModuleDir, &module) ||
        !GetModuleFileNameW(module, path, MAX_PATH))
        return {};
    PathRemoveFileSpecW(path);
    return path;
}

// Whether nothing is at `path`: false too when Windows cannot tell just now.
bool Missing(const std::wstring& path) {
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
    DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

std::optional<std::wstring> ReadText(const std::wstring& path, DWORD maxBytes = 256 * 1024) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return std::nullopt;
    LARGE_INTEGER size{};
    std::string bytes;
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart <= maxBytes;
    if (ok) {
        bytes.resize(size_t(size.QuadPart));
        DWORD read = 0;
        ok = bytes.empty() || (ReadFile(file, bytes.data(), DWORD(bytes.size()), &read, nullptr) && read == bytes.size());
    }
    CloseHandle(file);
    if (!ok) return std::nullopt;
    int n = MultiByteToWideChar(CP_UTF8, 0, bytes.data(), int(bytes.size()), nullptr, 0);
    std::wstring text(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, bytes.data(), int(bytes.size()), text.data(), n);
    return text;
}

// Whole or not at all: a temporary file, then a rename over the old one.
bool WriteText(const std::wstring& path, const std::wstring& text) {
    int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
    std::string bytes(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), bytes.data(), n, nullptr, nullptr);
    std::wstring temp = path + L".tmp";
    HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(file, bytes.data(), DWORD(bytes.size()), &written, nullptr) && written == bytes.size();
    CloseHandle(file);
    return ok && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

uint64_t NowFiletime() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

std::optional<wdj::JsonObject> ParseObject(const std::optional<std::wstring>& text) {
    wdj::JsonObject object{nullptr};
    if (!text || !wdj::JsonObject::TryParse(*text, object)) return std::nullopt;
    return object;
}

// ============================================================================
// Preferences (prefs.json in the data folder; the helper reads "exclude")
// ============================================================================

enum class IconStyle { kLine, kFill, kSolid };
// What the taskbar icon shows: memory, the processor, or both side by side.
enum class Show { kMemory, kCpu, kBoth };

struct Prefs {
    IconStyle icon = IconStyle::kFill;
    Show show = Show::kMemory;
    unsigned areas = kDefaultAreas;
    bool autoPercentOn = false;
    int autoPercent = 90;
    bool autoIntervalOn = false;
    int autoMinutes = 30;
    bool sortCpu = false;
    // Lower-case file names, "chrome.exe". Bloom is left alone from the start, so the
    // launcher opens at once after a clean.
    std::vector<std::wstring> exclude{L"bloom.exe"};
    uint64_t lastCleanAt = 0;           // FILETIME, UTC
    uint64_t lastFreed = 0;             // bytes
};
Prefs g_prefs;  // taskbar thread

bool PlainExeName(const std::wstring& name) {
    return !name.empty() && name.size() <= 260 && name.find_first_of(L"\\/:*?\"<>|") == std::wstring::npos &&
           name.size() > 4 && Lower(name).ends_with(L".exe");
}

// Version 2 added Bloom to the exclusions; an older file gets it once. A missing or older
// file is written at once, so the helper reads the same list.
constexpr int kPrefsVersion = 2;

void SavePrefs();

// Last write time of prefs.json (FILETIME), kept to notice another writer (Bloom's settings page).
uint64_t g_prefsStamp = 0;
// Whether g_prefs is what prefs.json holds. Not so while the file is there but could not be read
// or does not parse: only what the user changes is written then, as anything else would put the
// defaults or older values over the user's.
bool g_prefsRead = false;
uint64_t PrefsStamp() {
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExW((DataDir() + L"\\" + kPrefsFile).c_str(), GetFileExInfoStandard, &data)) return 0;
    return (uint64_t(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime;
}

// A value of another type (a file edited by hand) reads as `fallback`, as a missing one does:
// GetNamedNumber and GetNamedBoolean throw on it.
double PrefNumber(const wdj::JsonObject& obj, PCWSTR name, double fallback) {
    auto value = obj.TryLookup(name);
    return value && value.ValueType() == wdj::JsonValueType::Number ? value.GetNumber() : fallback;
}
bool PrefBool(const wdj::JsonObject& obj, PCWSTR name, bool fallback) {
    auto value = obj.TryLookup(name);
    return value && value.ValueType() == wdj::JsonValueType::Boolean ? value.GetBoolean() : fallback;
}

void LoadPrefs() {
    Prefs p;
    g_prefsRead = false;
    g_prefsStamp = PrefsStamp();  // before the read: a write in between shows as a change
    bool older = true;
    std::wstring path = DataDir() + L"\\" + kPrefsFile;
    auto text = ReadText(path);
    // Only a missing file gets the defaults written. A file that is there but cannot be read
    // just now (another writer holds it) or does not parse keeps what is in memory and on
    // disk, so the user's list is never replaced by the defaults.
    if (!text && !Missing(path)) {
        g_prefsStamp = 0;  // the prefs check a second later reads it again
        return;
    }
    auto parsed = ParseObject(text);
    if (text && !parsed) return;  // read again once the file changes
    g_prefsRead = true;
    if (auto& o = parsed) {
        auto& obj = *o;
        p.icon = IconStyle(std::clamp(int(PrefNumber(obj, L"icon", 1)), 0, 2));
        p.show = Show(std::clamp(int(PrefNumber(obj, L"show", 0)), 0, 2));
        p.areas = unsigned(PrefNumber(obj, L"areas", kDefaultAreas)) & kAllAreas;
        p.autoPercentOn = PrefBool(obj, L"autoPercentOn", false);
        p.autoPercent = std::clamp(int(PrefNumber(obj, L"autoPercent", 90)), 50, 99);
        p.autoIntervalOn = PrefBool(obj, L"autoIntervalOn", false);
        p.autoMinutes = std::clamp(int(PrefNumber(obj, L"autoMinutes", 30)), 1, 1440);
        p.sortCpu = PrefBool(obj, L"sortCpu", false);
        p.lastCleanAt = uint64_t(PrefNumber(obj, L"lastCleanAt", 0));
        p.lastFreed = uint64_t(PrefNumber(obj, L"lastFreed", 0));
        older = int(PrefNumber(obj, L"v", 1)) < kPrefsVersion;
        if (auto list = obj.TryLookup(L"exclude"); list && list.ValueType() == wdj::JsonValueType::Array) {
            if (!older) p.exclude.clear();
            for (auto v : list.GetArray()) {
                if (v.ValueType() != wdj::JsonValueType::String) continue;
                std::wstring name = Lower(std::wstring(v.GetString()));
                if (PlainExeName(name) && p.exclude.size() < 200 &&
                    std::ranges::find(p.exclude, name) == p.exclude.end())
                    p.exclude.push_back(name);
            }
        }
    }
    // A clean that ended while the file could not be read was not written (OnCleaned). Only
    // this mod writes the two values, so newer ones in memory are its own: kept, and written
    // now that the file has been read. Compared as the file holds them, a double: the time
    // read back is not exactly the one kept in memory.
    bool carried = double(g_prefs.lastCleanAt) > double(p.lastCleanAt);
    if (carried) {
        p.lastCleanAt = g_prefs.lastCleanAt;
        p.lastFreed = g_prefs.lastFreed;
    }
    g_prefs = p;
    if (older || carried) SavePrefs();
}

void SavePrefs() {
    wdj::JsonObject obj;
    auto& p = g_prefs;
    obj.SetNamedValue(L"v", wdj::JsonValue::CreateNumberValue(kPrefsVersion));
    obj.SetNamedValue(L"icon", wdj::JsonValue::CreateNumberValue(int(p.icon)));
    obj.SetNamedValue(L"show", wdj::JsonValue::CreateNumberValue(int(p.show)));
    obj.SetNamedValue(L"areas", wdj::JsonValue::CreateNumberValue(p.areas));
    obj.SetNamedValue(L"autoPercentOn", wdj::JsonValue::CreateBooleanValue(p.autoPercentOn));
    obj.SetNamedValue(L"autoPercent", wdj::JsonValue::CreateNumberValue(p.autoPercent));
    obj.SetNamedValue(L"autoIntervalOn", wdj::JsonValue::CreateBooleanValue(p.autoIntervalOn));
    obj.SetNamedValue(L"autoMinutes", wdj::JsonValue::CreateNumberValue(p.autoMinutes));
    obj.SetNamedValue(L"sortCpu", wdj::JsonValue::CreateBooleanValue(p.sortCpu));
    obj.SetNamedValue(L"lastCleanAt", wdj::JsonValue::CreateNumberValue(double(p.lastCleanAt)));
    obj.SetNamedValue(L"lastFreed", wdj::JsonValue::CreateNumberValue(double(p.lastFreed)));
    wdj::JsonArray list;
    for (auto& name : p.exclude) list.Append(wdj::JsonValue::CreateStringValue(name));
    obj.SetNamedValue(L"exclude", list);
    CreateDirectoryW(DataDir().c_str(), nullptr);
    if (!WriteText(DataDir() + L"\\" + kPrefsFile, std::wstring(obj.Stringify()))) {
        Wh_Log(L"prefs not written: %u", GetLastError());
        return;
    }
    g_prefsStamp = PrefsStamp();
    g_prefsRead = true;
}

// ============================================================================
// Look: light or dark, glass and style, as Bloom hands them to its add-ons
// ============================================================================

constexpr int kWarnPercent = 80, kDangerPercent = 90;  // the usage turns amber, then red

// ---- the accent ---------------------------------------------------------------
// Bloom keeps its accent in its settings.json ("accent": a preset, or "custom" with
// "accentCustom" #RRGGBB, the light theme's colour) and does not hand it to add-ons, so
// it is read from there, with Bloom's own pairs. Without Bloom's settings the Windows
// accent is used. The pairs, their parsing and the settings path come from bloom_accent.h.

using bloom::AccentPair;

std::optional<AccentPair> AskWindowsAccent() {
    try {
        winrt::Windows::UI::ViewManagement::UISettings ui;
        auto argb = [](winrt::Windows::UI::Color c) { return uint32_t(c.A) << 24 | c.R << 16 | c.G << 8 | c.B; };
        return AccentPair{argb(ui.GetColorValue(winrt::Windows::UI::ViewManagement::UIColorType::AccentLight2)),
                          argb(ui.GetColorValue(winrt::Windows::UI::ViewManagement::UIColorType::AccentDark1))};
    } catch (...) {
        return std::nullopt;
    }
}

// The shades Windows keeps of its accent, as a stamp of it: they change when the accent does.
struct AccentStamp {
    BYTE bytes[64];
    DWORD size = 0;  // 0: not there to read
    bool operator==(const AccentStamp& o) const { return size == o.size && memcmp(bytes, o.bytes, size) == 0; }
};

AccentStamp ReadAccentStamp() {
    AccentStamp stamp;
    DWORD size = sizeof(stamp.bytes);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent",
                     L"AccentPalette", RRF_RT_REG_BINARY, nullptr, stamp.bytes, &size) == ERROR_SUCCESS)
        stamp.size = size;
    return stamp;
}

// How long an answer of Windows' stands while its stamp stays the same: with the stamp there
// to read this only catches a change the stamp would not show, without it this is all that
// asks again.
constexpr uint64_t kWindowsAccentMs = 10 * 60 * 1000, kWindowsAccentBlindMs = 30 * 1000;

// The Windows accent, for when Bloom's settings are not there; that is looked at every few
// seconds (Tick). Asking Windows makes a UISettings, a WinRT object, so the answer is kept
// and asked for again only once the stamp changed or the time above passed; a failed answer
// is not kept. Taskbar thread.
AccentPair WindowsAccent() {
    static std::optional<AccentPair> known;
    static AccentStamp seen;
    static uint64_t askedAt = 0;
    AccentStamp stamp = ReadAccentStamp();
    uint64_t now = GetTickCount64();
    if (known && stamp == seen && now - askedAt < (stamp.size ? kWindowsAccentMs : kWindowsAccentBlindMs))
        return *known;
    known = AskWindowsAccent();
    seen = stamp;
    askedAt = now;
    return known.value_or(bloom::kDefaultAccent);
}

// ---- the look -----------------------------------------------------------------

// The add-on's own settings (pill.theme, pill.glass, pill.uiStyle), which Bloom sets
// to its theme and its glass.
struct Appearance {
    bool known = false;  // the theme is from Bloom; else the taskbar's own
    bool dark = true;
    bool glass = true;
    bloom::Style style = bloom::Style::kDefault;
};
Appearance g_look;  // taskbar thread

Appearance ReadLook() {
    Appearance look;
    PCWSTR theme = Wh_GetStringSetting(L"pill.theme");
    if (theme && (!wcscmp(theme, L"dark") || !wcscmp(theme, L"light"))) {
        look.known = true;
        look.dark = !wcscmp(theme, L"dark");
    }
    Wh_FreeStringSetting(theme);
    look.glass = Wh_GetIntSetting(L"pill.glass") != 0;
    PCWSTR style = Wh_GetStringSetting(L"pill.uiStyle");
    look.style = bloom::StyleOf(std::wstring_view(style ? style : L""));
    Wh_FreeStringSetting(style);
    return look;
}

// With the theme "system" the widget and its window follow the taskbar they are on,
// PillTaskbar's or Windows' own.
bool DarkOn(const wux::FrameworkElement& onTaskbar) {
    return g_look.known ? g_look.dark : !onTaskbar || onTaskbar.ActualTheme() != wux::ElementTheme::Light;
}

// Bloom's transparency for the glass, and the style shown with its glass at it, for the light theme and the dark one.
int g_see = bloom::kOwnSee, g_cards = bloom::kOwnCards;
bloom::Look g_looks[2];

const bloom::Look& LookOf(bool dark) {
    return g_looks[dark];
}

// What follows the accent in the style shown, for the light theme and the dark one. Kept, as
// it takes a search to work out: MixTones is called when the accent, the glass or the style changes.
AccentPair g_accent = bloom::kDefaultAccent;
bloom::Tones g_tones[2];

void MixTones() {
    for (bool dark : {false, true}) {
        g_looks[dark] = bloom::LookFor(g_look.style, dark);
        if (g_look.glass) g_looks[dark] = bloom::GlassAt(g_looks[dark], g_see, g_cards);
        g_tones[dark] = bloom::TonesFor(g_looks[dark], g_accent);
    }
}

// Read Bloom's preferences on the taskbar thread only on a change, falling back to the Windows accent without them.
bloom::PrefsFile g_bloom;
bool RefreshAccent() {
    bool changed = false;
    AccentPair accent = g_accent;
    if (g_bloom.Changed()) {
        auto prefs = g_bloom.Read();
        if (!prefs) return false;
        bloom::SetAnimation(prefs->animation);
        bloom::g_language = prefs->language;
        bool korean = prefs->language == bloom::Language::kKorean;
        bool gauge = bloom::g_gauge.exchange(prefs->gauge) != prefs->gauge;
        changed = korean != g_korean || prefs->see != g_see || prefs->cards != g_cards || gauge;
        g_korean = korean;
        g_see = prefs->see;
        g_cards = prefs->cards;
        accent = prefs->accent;
    }
    if (!g_bloom.Found()) accent = WindowsAccent();
    if (!changed && accent == g_accent) return false;
    g_accent = accent;
    MixTones();
    return true;
}

// One brush per colour for the taskbar icons, which are drawn again and again in the same
// few colours. A brush from here is shared by every element painted with it and is never
// changed. Taskbar thread; let go there too, before the unload (DropSharedBrushes).
std::unordered_map<uint32_t, wuxm::SolidColorBrush> g_sharedBrushes;

wuxm::SolidColorBrush SharedBrush(uint32_t argb) {
    if (auto it = g_sharedBrushes.find(argb); it != g_sharedBrushes.end()) return it->second;
    if (g_sharedBrushes.size() >= 64) g_sharedBrushes.clear();  // the icons use about a dozen
    return g_sharedBrushes.emplace(argb, ui::Brush(argb)).first->second;
}

void DropSharedBrushes() {
    g_sharedBrushes.clear();
}

// ============================================================================
// Memory numbers
// ============================================================================

struct Mem {
    double percent = 0;
    uint64_t total = 0, used = 0, commit = 0, commitLimit = 0, cache = 0;
};

Mem ReadMem() {
    Mem m;
    MEMORYSTATUSEX status{sizeof(status)};
    if (GlobalMemoryStatusEx(&status) && status.ullTotalPhys) {
        m.total = status.ullTotalPhys;
        m.used = status.ullTotalPhys - status.ullAvailPhys;
        m.percent = 100.0 * double(m.used) / double(m.total);
    }
    PERFORMANCE_INFORMATION perf{sizeof(perf)};
    if (GetPerformanceInfo(&perf, sizeof(perf))) {
        m.commit = uint64_t(perf.CommitTotal) * perf.PageSize;
        m.commitLimit = uint64_t(perf.CommitLimit) * perf.PageSize;
        m.cache = uint64_t(perf.SystemCache) * perf.PageSize;
    }
    return m;
}

// The processor's use since the last call, in percent of all its cores: GetSystemTimes'
// kernel time counts the idle time too. The first call has nothing to compare and gives 0.
double ReadCpu() {
    static uint64_t lastIdle = 0, lastBusy = 0;
    FILETIME idle, kernel, user;
    if (!GetSystemTimes(&idle, &kernel, &user)) {
        lastBusy = 0;
        return 0;
    }
    auto value = [](const FILETIME& f) { return (uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    uint64_t i = value(idle), busy = value(kernel) + value(user);
    uint64_t di = i - lastIdle, db = busy - lastBusy;
    bool first = !lastBusy || busy <= lastBusy || i < lastIdle;
    lastIdle = i;
    lastBusy = busy;
    if (first || di > db) return 0;
    return 100.0 * double(db - di) / double(db);
}

std::wstring Bytes(uint64_t bytes) {
    double gb = double(bytes) / (1024.0 * 1024 * 1024);
    if (gb >= 1) return Format(L"%.1f GB", gb);
    return Format(L"%.0f MB", double(bytes) / (1024.0 * 1024));
}

std::wstring Gb(uint64_t bytes) {
    return Format(L"%.1f", double(bytes) / (1024.0 * 1024 * 1024));
}

#ifdef BLOOM_WIDGET
using bloom::widget::Taskbars;
using bloom::widget::TrayPanel;
#else
// ============================================================================
// Taskbar windows and their XAML (CTaskBand::GetTaskbarHost, as PillTaskbar finds it)
// ============================================================================

void* CTaskBand_ITaskListWndSite_vftable;
void* CSecondaryTaskBand_ITaskListWndSite_vftable;
using GetTaskbarHost_t = void*(WINAPI*)(void* pThis, void** result);
GetTaskbarHost_t CTaskBand_GetTaskbarHost_Original;
GetTaskbarHost_t CSecondaryTaskBand_GetTaskbarHost_Original;
void* TaskbarHost_FrameHeight_Original;
using Decref_t = void(WINAPI*)(void* pThis);
Decref_t std__Ref_count_base__Decref_Original;

bool HookTaskbarDll() {
    HMODULE module = LoadLibraryExW(L"taskbar.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) return false;
    WindhawkUtils::SYMBOL_HOOK hooks[] = {
        {{LR"(const CTaskBand::`vftable'{for `ITaskListWndSite'})"}, &CTaskBand_ITaskListWndSite_vftable},
        {{LR"(const CSecondaryTaskBand::`vftable'{for `ITaskListWndSite'})"}, &CSecondaryTaskBand_ITaskListWndSite_vftable},
        {{LR"(public: virtual class std::shared_ptr<class TaskbarHost> __cdecl CTaskBand::GetTaskbarHost(void)const )"},
         &CTaskBand_GetTaskbarHost_Original},
        {{LR"(public: virtual class std::shared_ptr<class TaskbarHost> __cdecl CSecondaryTaskBand::GetTaskbarHost(void)const )"},
         &CSecondaryTaskBand_GetTaskbarHost_Original},
        {{LR"(public: int __cdecl TaskbarHost::FrameHeight(void)const )"}, &TaskbarHost_FrameHeight_Original},
        {{LR"(public: void __cdecl std::_Ref_count_base::_Decref(void))"}, &std__Ref_count_base__Decref_Original},
    };
    return WindhawkUtils::HookSymbols(module, hooks, ARRAYSIZE(hooks));
}

bool IsSecondary(HWND hwnd) {
    wchar_t cls[32];
    return GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) && _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0;
}

std::vector<HWND> Taskbars() {
    std::vector<HWND> list;
    for (PCWSTR cls : {L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd"}) {
        HWND hwnd = nullptr;
        while ((hwnd = FindWindowExW(nullptr, hwnd, cls, nullptr))) {
            DWORD pid = 0;
            if (GetWindowThreadProcessId(hwnd, &pid) && pid == GetCurrentProcessId()) list.push_back(hwnd);
        }
    }
    return list;
}

HWND PrimaryTaskbar() {
    auto list = Taskbars();
    return list.empty() || IsSecondary(list[0]) ? nullptr : list[0];
}

// Taskbar thread.
wux::FrameworkElement TaskbarElement(HWND hwnd) {
    bool secondary = IsSecondary(hwnd);
    void* vftable = secondary ? CSecondaryTaskBand_ITaskListWndSite_vftable : CTaskBand_ITaskListWndSite_vftable;
    auto getHost = secondary ? CSecondaryTaskBand_GetTaskbarHost_Original : CTaskBand_GetTaskbarHost_Original;
    if (!vftable || !getHost || !TaskbarHost_FrameHeight_Original || !std__Ref_count_base__Decref_Original)
        return nullptr;
    HWND band = secondary ? FindWindowExW(hwnd, nullptr, L"WorkerW", nullptr) : (HWND)GetPropW(hwnd, L"TaskbandHWND");
    void* site = band ? (void*)GetWindowLongPtrW(band, 0) : nullptr;
    for (int i = 0; site && *(void**)site != vftable; i++) {
        if (i == 20) return nullptr;
        site = (void**)site + 1;
    }
    if (!site) return nullptr;
    void* host[2]{};  // std::shared_ptr<TaskbarHost>
    getHost(site, host);
    if (!host[0]) {
        if (host[1]) std__Ref_count_base__Decref_Original(host[1]);
        return nullptr;
    }
    // 48:83EC 28 | sub rsp,28 ; 48:83C1 xx | add rcx,xx <- the element's offset in TaskbarHost.
    // Another prologue (another mod's hook, a reordered build) means another layout: no
    // element rather than a guessed field.
    const BYTE* b = (const BYTE*)TaskbarHost_FrameHeight_Original;
    if (!(b[0] == 0x48 && b[1] == 0x83 && b[2] == 0xEC && b[4] == 0x48 && b[5] == 0x83 && b[6] == 0xC1 &&
          b[7] <= 0x7F)) {
        static bool logged = false;
        if (!std::exchange(logged, true))
            Wh_Log(L"unsupported TaskbarHost::FrameHeight %02X %02X %02X %02X: no widget", b[0], b[1], b[2], b[3]);
        std__Ref_count_base__Decref_Original(host[1]);
        return nullptr;
    }
    size_t offset = b[7];
    wux::FrameworkElement element{nullptr};
    winrt::copy_from_abi(element, *(void**)((BYTE*)host[0] + offset));
    std__Ref_count_base__Decref_Original(host[1]);
    return element;
}

#endif
wux::FrameworkElement Parent(const wux::FrameworkElement& e) {
    return wuxm::VisualTreeHelper::GetParent(e).try_as<wux::FrameworkElement>();
}

template <class F>
wux::FrameworkElement FindDescendant(const wux::FrameworkElement& e, F&& visit, int depth) {
    if (!e || depth <= 0) return nullptr;
    int n = wuxm::VisualTreeHelper::GetChildrenCount(e);
    for (int i = 0; i < n; i++) {
        auto child = wuxm::VisualTreeHelper::GetChild(e, i).try_as<wux::FrameworkElement>();
        if (!child) continue;
        if (visit(child)) return child;
        if (auto found = FindDescendant(child, visit, depth - 1)) return found;
    }
    return nullptr;
}

#ifndef BLOOM_WIDGET
// The tray's panel: icons, then the clock (NotificationCenterButton). It is a StackPanel on
// the Windows builds whose taskbar can stand at a side and a Grid with a column for each
// part on the ones before. Null for anything else: its layout is not known here.
wuxc::Panel TrayPanel(HWND hwnd) {
    auto element = TaskbarElement(hwnd);
    auto root = element ? element.XamlRoot() : nullptr;
    auto content = root ? root.Content().try_as<wux::FrameworkElement>() : nullptr;
    auto frame = FindDescendant(
        content, [](auto& e) { return winrt::get_class_name(e) == L"SystemTray.SystemTrayFrame"; }, 8);
    auto panel = FindDescendant(frame, [](auto& e) { return e.Name() == L"SystemTrayFrameGrid"; }, 2);
    if (!panel) return nullptr;
    auto grid = panel.try_as<wuxc::Grid>();
    if (panel.try_as<wuxc::StackPanel>() || (grid && grid.ColumnDefinitions().Size() > 0))
        return panel.try_as<wuxc::Panel>();
    static bool logged = false;
    if (!std::exchange(logged, true)) Wh_Log(L"unsupported tray panel %s", winrt::get_class_name(panel).c_str());
    return nullptr;
}
#endif

// As a column is made (`by` 1) or taken (`by` -1) at `column` of a Grid: the children from
// there on move with it, and one lying across it grows or shrinks.
void ShiftColumns(const wuxc::Grid& grid, int column, int by) {
    for (auto child : grid.Children()) {
        auto e = child.try_as<wux::FrameworkElement>();
        if (!e) continue;
        int start = wuxc::Grid::GetColumn(e), span = wuxc::Grid::GetColumnSpan(e);
        if (by > 0 ? start >= column : start > column)
            wuxc::Grid::SetColumn(e, start + by);
        else if (start < column && start + span > column)
            wuxc::Grid::SetColumnSpan(e, std::max(1, span + by));
    }
}

// Puts `element` in the tray right before its child at `index`, or at the end past the
// last one. A StackPanel takes it by order; a Grid gets a column of the element's own
// width there.
void InsertInTray(const wuxc::Panel& tray, uint32_t index, const wux::FrameworkElement& element) {
    auto children = tray.Children();
    auto grid = tray.try_as<wuxc::Grid>();
    if (!grid) {
        children.InsertAt(std::min(index, children.Size()), element);
        return;
    }
    auto columns = grid.ColumnDefinitions();
    auto before = index < children.Size() ? children.GetAt(index).try_as<wux::FrameworkElement>() : nullptr;
    int column = before ? std::clamp(wuxc::Grid::GetColumn(before), 0, int(columns.Size())) : int(columns.Size());
    wuxc::ColumnDefinition definition;
    definition.Width(wux::GridLengthHelper::Auto());
    columns.InsertAt(column, definition);
    ShiftColumns(grid, column, 1);
    wuxc::Grid::SetColumn(element, column);
    children.Append(element);
}

// Takes `element` out of the tray; a Grid loses the column made for it.
void TakeFromTray(const wux::FrameworkElement& element) {
    auto tray = Parent(element).try_as<wuxc::Panel>();
    uint32_t index;
    if (!tray || !tray.Children().IndexOf(element, index)) return;
    tray.Children().RemoveAt(index);
    auto grid = tray.try_as<wuxc::Grid>();
    if (!grid) return;
    int column = wuxc::Grid::GetColumn(element);
    auto columns = grid.ColumnDefinitions();
    if (column < 0 || column >= int(columns.Size())) return;
    columns.RemoveAt(column);
    ShiftColumns(grid, column, -1);
}

uint32_t ClockIndex(const wuxc::Panel& tray) {
    auto children = tray.Children();
    for (uint32_t i = 0; i < children.Size(); i++) {
        auto child = children.GetAt(i).try_as<wux::FrameworkElement>();
        if (child && (child.Name() == L"NotificationCenterButton" ||
                      FindDescendant(child, [](auto& e) { return e.Name() == L"NotificationCenterButton"; }, 3)))
            return i;
    }
    return children.Size();
}

// Where the taskbar stands on its monitor. An auto-hidden one keeps only a sliver on its own
// monitor and reaches into a monitor stacked beside it, which MonitorFromWindow would pick: its
// monitor is the one it covers least (a shown one covers one alone). work is that monitor's work area.
struct TaskbarLook {
    RECT bar;
    RECT monitor;
    RECT work;
    LONG least;
};

TaskbarLook LookAtTaskbar(HWND taskbar) {
    TaskbarLook look{{}, {}, {}, LONG_MAX};
    if (!GetWindowRect(taskbar, &look.bar)) return look;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR hm, HDC, LPRECT rc, LPARAM param) -> BOOL {
            auto& l = *(TaskbarLook*)param;
            RECT part;
            if (IntersectRect(&part, &l.bar, rc)) {
                LONG area = (part.right - part.left) * (part.bottom - part.top);
                if (area < l.least) {
                    l.least = area;
                    l.monitor = *rc;
                    MONITORINFO mi{sizeof(mi)};
                    l.work = GetMonitorInfoW(hm, &mi) ? mi.rcWork : *rc;
                }
            }
            return TRUE;
        },
        (LPARAM)&look);
    return look;
}

// Whether the taskbar is at its monitor's top.
bool TaskbarOnTop(HWND taskbar) {
    auto look = LookAtTaskbar(taskbar);
    return look.least != LONG_MAX && look.bar.top + look.bar.bottom < look.monitor.top + look.monitor.bottom;
}

// -1 when the taskbar stands along its monitor's left edge, 1 along its right edge, 0 when it
// lies along the top or bottom (Windows' own always does).
int TaskbarSide(const TaskbarLook& look) {
    if (look.least == LONG_MAX || look.bar.right - look.bar.left >= look.bar.bottom - look.bar.top) return 0;
    return look.bar.left + look.bar.right < look.monitor.left + look.monitor.right ? -1 : 1;
}

// ---- running work on the taskbar thread ---------------------------------------

using bloom::tray::HoldTaskbar;

// Work posted to the taskbar thread from any other, and Stop's way there (Wh_ModBeforeUninit).
[[clang::no_destroy]] bloom::TaskbarThread g_thread{g_unloading};

// A reference to this DLL for a thread of its own, which the thread lets go of with
// FreeLibraryAndExitThread as its last step. The unload waits for such a thread only so
// long; one it stops waiting for (held in a UAC prompt, say) still has its code to come
// back to. Null when Windows gave none.
HMODULE HoldSelf() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)&HoldSelf, &self);
    return self;
}

struct WorkerJob {
    HMODULE self;
    std::function<void()> work;
};

DWORD WINAPI WorkerMain(void* param) {
    auto* job = static_cast<WorkerJob*>(param);
    HMODULE self = job->self;
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    try {
        job->work();
    } catch (...) {
        Wh_Log(L"worker failed");
    }
    delete job;  // what the work holds goes while the unload still waits
    if (SUCCEEDED(co)) CoUninitialize();
    g_pending--;
    if (self) FreeLibraryAndExitThread(self, 0);
    return 0;
}

// A worker thread the unload waits for. A plain Windows thread rather than std::thread,
// whose start code around the work would still run in this DLL after the reference goes.
bool Worker(auto work) {
    WorkerJob* job;
    try {
        job = new WorkerJob{nullptr, std::move(work)};
    } catch (...) {
        Wh_Log(L"worker job not created");
        return false;
    }
#ifndef BLOOM_WIDGET
    job->self = HoldSelf();
#endif
    g_pending++;
    if (HANDLE thread = CreateThread(nullptr, 0, WorkerMain, job, 0, nullptr)) {
        CloseHandle(thread);
        return true;
    }
    Wh_Log(L"worker not started: %u", GetLastError());
    if (job->self) FreeLibrary(job->self);
    delete job;
    g_pending--;
    return false;
}

// ============================================================================
// Processes: one snapshot of NtQuerySystemInformation(SystemProcessInformation)
// ============================================================================

// The fields this add-on reads; the layout is the documented 64-bit one.
struct ProcessInfo {
    ULONG NextEntryOffset;
    ULONG NumberOfThreads;
    LARGE_INTEGER WorkingSetPrivateSize;
    ULONG HardFaultCount;
    ULONG NumberOfThreadsHighWatermark;
    ULONGLONG CycleTime;
    LARGE_INTEGER CreateTime;
    LARGE_INTEGER UserTime;
    LARGE_INTEGER KernelTime;
    UNICODE_STRING ImageName;
    LONG BasePriority;
    HANDLE UniqueProcessId;
    HANDLE InheritedFromUniqueProcessId;
    ULONG HandleCount;
    ULONG SessionId;
};
static_assert(offsetof(ProcessInfo, ImageName) == 0x38 && offsetof(ProcessInfo, SessionId) == 0x64);

struct Proc {
    DWORD pid;
    uint64_t created, cpu, privateWs;
    std::wstring name;  // as Windows has it, "chrome.exe"
};

DWORD SessionOf(DWORD pid) {
    DWORD session = 0;
    ProcessIdToSessionId(pid, &session);
    return session;
}

// This session's processes. `buffer` is kept between calls.
std::vector<Proc> Snapshot(std::vector<BYTE>& buffer) {
    static DWORD session = SessionOf(GetCurrentProcessId());
    if (buffer.size() < 512 * 1024) buffer.resize(512 * 1024);
    ULONG needed = 0;
    NTSTATUS status;
    while ((status = NtQuerySystemInformation(SystemProcessInformation, buffer.data(), ULONG(buffer.size()), &needed)) ==
           NTSTATUS(0xC0000004L) /* STATUS_INFO_LENGTH_MISMATCH */) {
        if (buffer.size() > 64 * 1024 * 1024) return {};
        buffer.resize(std::max<size_t>(needed + 64 * 1024, buffer.size() * 2));
    }
    std::vector<Proc> list;
    if (status < 0) return list;
    for (BYTE* p = buffer.data();;) {
        auto* info = (ProcessInfo*)p;
        DWORD pid = DWORD(ULONG_PTR(info->UniqueProcessId));
        if (pid > 4 && info->SessionId == session && info->ImageName.Buffer)
            list.push_back({pid, uint64_t(info->CreateTime.QuadPart),
                            uint64_t(info->UserTime.QuadPart + info->KernelTime.QuadPart),
                            uint64_t(info->WorkingSetPrivateSize.QuadPart),
                            std::wstring(info->ImageName.Buffer, info->ImageName.Length / sizeof(wchar_t))});
        if (!info->NextEntryOffset) break;
        p += info->NextEntryOffset;
    }
    return list;
}

// Never offered for ending: Windows itself, the shell this runs in, and the add-on.
bool Protected(const std::wstring& lowerName) {
    static const std::unordered_set<std::wstring> names = {
        L"system",
        L"registry",
        L"memcompression",
        L"smss.exe",
        L"csrss.exe",
        L"wininit.exe",
        L"winlogon.exe",
        L"services.exe",
        L"lsass.exe",
        L"lsaiso.exe",
        L"svchost.exe",
        L"dwm.exe",
        L"fontdrvhost.exe",
        L"sihost.exe",
        L"explorer.exe",
        L"taskhostw.exe",
        L"ctfmon.exe",
        L"memorycleanhost.exe",
        L"memorycleanhelper.exe",
#ifdef BLOOM_WIDGET
        L"bloomwidget.exe",
#endif
        L"securityhealthservice.exe",
        L"msmpeng.exe",
        L"audiodg.exe",
        L"conhost.exe",
        L"runtimebroker.exe",
        L"startmenuexperiencehost.exe",
        L"shellexperiencehost.exe",
        L"searchhost.exe",
        L"textinputhost.exe",
        L"lockapp.exe",
        L"logonui.exe",
        L"userinit.exe",
        L"dllhost.exe",
        L"smartscreen.exe",
    };
    return names.contains(lowerName);
}

std::wstring ProcessPath(DWORD pid) {
    std::wstring path;
    if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t buffer[MAX_PATH * 2];
        DWORD size = ARRAYSIZE(buffer);
        if (QueryFullProcessImageNameW(h, 0, buffer, &size)) path.assign(buffer, size);
        CloseHandle(h);
    }
    return path;
}

// True when this (medium) process may not end it: an elevated program of the user's.
bool NeedsAdmin(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
    if (h) {
        CloseHandle(h);
        return false;
    }
    return GetLastError() == ERROR_ACCESS_DENIED;
}

uint64_t ProcessCreated(HANDLE h) {
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(h, &created, &exited, &kernel, &user)) return 0;
    return (uint64_t(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

// ============================================================================
// The admin helper: a scheduled task of this user's, run with the full token
// ============================================================================

enum class HelperState { kUnknown, kMissing, kReady, kOld };
std::atomic<HelperState> g_helper{HelperState::kUnknown};
std::atomic<bool> g_helperBusy;  // install or uninstall running

std::wstring UserSid() {
    std::wstring out;
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return out;
    BYTE buffer[256];
    DWORD size = 0;
    if (GetTokenInformation(token, TokenUser, buffer, sizeof(buffer), &size)) {
        PWSTR sid = nullptr;
        if (ConvertSidToStringSidW(((TOKEN_USER*)buffer)->User.Sid, &sid)) {
            out = sid;
            LocalFree(sid);
        }
    }
    CloseHandle(token);
    return out;
}

std::wstring InstalledHelper() {
    return KnownFolder(FOLDERID_ProgramFiles) + L"\\" + kInstallFolder + L"\\" + kHelperExe;
}

// Worker thread (COM initialized). The task of this user, or null.
winrt::com_ptr<IRegisteredTask> HelperTask() {
    winrt::com_ptr<ITaskService> service;
    if (FAILED(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER, IID_ITaskService, service.put_void())))
        return nullptr;
    VARIANT empty{};
    if (FAILED(service->Connect(empty, empty, empty, empty))) return nullptr;
    winrt::com_ptr<ITaskFolder> folder;
    BSTR folderName = SysAllocString(kTaskFolder);
    HRESULT hr = service->GetFolder(folderName, folder.put());
    SysFreeString(folderName);
    if (FAILED(hr)) return nullptr;
    winrt::com_ptr<IRegisteredTask> task;
    BSTR taskName = SysAllocString((std::wstring(kTaskPrefix) + UserSid()).c_str());
    hr = folder->GetTask(taskName, task.put());
    SysFreeString(taskName);
    return SUCCEEDED(hr) ? task : nullptr;
}

void CheckHelper() {
    bool file = GetFileAttributesW(InstalledHelper().c_str()) != INVALID_FILE_ATTRIBUTES;
    HelperState state = file && HelperTask() ? HelperState::kReady : HelperState::kMissing;
    if (state == HelperState::kReady && g_helper == HelperState::kOld) return;  // keeps the protocol verdict
    g_helper = state;
}

std::wstring NewId() {
    static std::atomic<unsigned> n;
    return Format(L"%llx-%u", NowFiletime(), unsigned(++n));
}

struct HelperResult {
    bool ran = false;  // a result came back
    bool ok = false;
    std::wstring error;
    std::vector<std::wstring> failed;
};

// Worker thread. The helper's result for `id`, or false while the file holds none.
bool ReadHelperResult(const std::wstring& id, HelperResult& result) {
    auto o = ParseObject(ReadText(DataDir() + L"\\" + kResultFile, 64 * 1024));
    if (!o || o->GetNamedString(L"id", L"") != id) return false;
    result.ran = true;
    result.ok = o->GetNamedBoolean(L"ok", false);
    result.error = o->GetNamedString(L"error", L"");
    if (auto list = o->TryLookup(L"failed"); list && list.ValueType() == wdj::JsonValueType::Array)
        for (auto v : list.GetArray())
            if (v.ValueType() == wdj::JsonValueType::String) result.failed.push_back(std::wstring(v.GetString()));
    if (result.error == L"protocol") g_helper = HelperState::kOld;
    return true;
}

// Worker thread. Runs the task with one argument and waits for its result file.
HelperResult RunHelper(const std::wstring& arg, const std::wstring& id) {
    HelperResult result;
    auto task = HelperTask();
    if (!task) {
        g_helper = HelperState::kMissing;
        return result;
    }
    // The helper puts its result into the data folder by a rename, so the folder is waited
    // on, from before the task starts, instead of reading the file ten times a second. The
    // file is still looked at every kHelperLookMs without a change, which is also when a
    // task that ended without a result is noticed; a folder that cannot be waited on is
    // read at the old pace.
    constexpr DWORD kHelperLookMs = 500, kHelperPollMs = 100, kHelperSettleMs = 20;
    constexpr uint64_t kHelperWaitMs = 60000, kHelperStateAfterMs = 2100;
    struct Watch {
        HANDLE change;
        ~Watch() {
            if (change != INVALID_HANDLE_VALUE) FindCloseChangeNotification(change);
        }
    } watch{FindFirstChangeNotificationW(
        DataDir().c_str(), FALSE,
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE)};
    VARIANT param{};
    param.vt = VT_BSTR;
    param.bstrVal = SysAllocString(arg.c_str());
    winrt::com_ptr<IRunningTask> running;
    HRESULT hr = task->Run(param, running.put());
    VariantClear(&param);
    if (FAILED(hr)) {
        Wh_Log(L"helper task did not start: %08X", hr);
        return result;
    }
    for (uint64_t start = GetTickCount64(); GetTickCount64() - start < kHelperWaitMs;) {  // a minute
        bool watching = watch.change != INVALID_HANDLE_VALUE;
        Woke woke = WaitOrUnload(watch.change, watching ? kHelperLookMs : kHelperPollMs);
        if (woke == Woke::kUnload) break;
        if (woke == Woke::kSignal) {
            if (!FindNextChangeNotification(watch.change)) {
                FindCloseChangeNotification(watch.change);
                watch.change = INVALID_HANDLE_VALUE;
            }
            // The helper's new file is in the folder a moment before it is renamed over the
            // old result: the old one is not opened in that moment, which would hold the
            // rename up.
            if (WaitOrUnload(nullptr, kHelperSettleMs) == Woke::kUnload) break;
        }
        if (ReadHelperResult(id, result)) return result;
        // Ended without a result (refused its arguments, or no rights): stop waiting.
        TASK_STATE state{};
        if (GetTickCount64() - start >= kHelperStateAfterMs && SUCCEEDED(task->get_State(&state)) &&
            state != TASK_STATE_RUNNING && state != TASK_STATE_QUEUED) {
            LONG code = 0;
            task->get_LastTaskResult(&code);
            Wh_Log(L"helper ended without a result: %d", code);
            if (code == kExitProtocol) g_helper = HelperState::kOld;
            return result;
        }
    }
    return result;
}

// Worker thread. Ends programs through the installed helper's "--ask" entry, started with
// "runas": the UAC prompt is the user's consent to end what explorer itself cannot. The
// task would need none, so it no longer takes this request. *cancelled: the prompt was
// declined.
HelperResult AskHelper(const std::wstring& arg, const std::wstring& id, HWND owner, bool* cancelled) {
    HelperResult result;
    *cancelled = false;
    std::wstring exe = InstalledHelper();
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        g_helper = HelperState::kMissing;
        return result;
    }
    std::wstring params = L"--ask " + arg;
    SHELLEXECUTEINFOW info{sizeof(info)};
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    info.hwnd = owner;
    info.lpVerb = L"runas";
    info.lpFile = exe.c_str();
    info.lpParameters = params.c_str();
    info.nShow = SW_HIDE;
    if (!ShellExecuteExW(&info) || !info.hProcess) {
        DWORD error = GetLastError();
        *cancelled = error == ERROR_CANCELLED;
        Wh_Log(L"helper --ask not started: %u", error);
        return result;
    }
    // Short waits, so an unload is not held up by a helper still ending programs.
    for (int i = 0; i < 1200 && !g_unloading; i++)  // two minutes
        if (WaitForSingleObject(info.hProcess, 100) != WAIT_TIMEOUT) break;
    DWORD code = STILL_ACTIVE;
    GetExitCodeProcess(info.hProcess, &code);
    CloseHandle(info.hProcess);
    if (code == STILL_ACTIVE || g_unloading) return result;
    if (ReadHelperResult(id, result)) return result;
    Wh_Log(L"helper ended without a result: %u", code);
    // A helper installed before "--ask" existed refuses it as unknown arguments.
    if (code == DWORD(kExitProtocol) || code == DWORD(kExitBadArgs)) g_helper = HelperState::kOld;
    return result;
}

// The add-on's folder is the user's to write, so any program of theirs could put a file of
// its own there for the UAC prompt to run elevated and the install to keep. The bundled
// helper therefore runs only when its SHA-256 is the one build.sh took of the helper it
// built. The file is opened without write or delete sharing and stays open until the
// helper has started, so it cannot be swapped after the check. Null when it is not that
// file.
HANDLE OpenBundledHelper(const std::wstring& exe) {
    HANDLE file = CreateFileW(exe.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return nullptr;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    UCHAR digest[32];
    bool hashed = BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)) &&
                  BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0));
    std::vector<BYTE> buffer(64 * 1024);
    for (DWORD got = 0; hashed;) {
        if (!ReadFile(file, buffer.data(), DWORD(buffer.size()), &got, nullptr)) hashed = false;
        if (!hashed || !got) break;  // !got: the end of the file
        hashed = BCRYPT_SUCCESS(BCryptHashData(hash, buffer.data(), got, 0));
    }
    hashed = hashed && BCRYPT_SUCCESS(BCryptFinishHash(hash, digest, sizeof(digest), 0));
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    char hex[65] = {};
    for (int i = 0; hashed && i < 32; i++) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    if (!hashed || strcmp(hex, kHelperSha256) != 0) {
        Wh_Log(L"%s is not the helper this add-on was built with", exe.c_str());
        CloseHandle(file);
        return nullptr;
    }
    return file;
}

// Worker thread: the bundled helper with "--install" or "--uninstall", elevated (one UAC prompt).
bool RunElevated(PCWSTR verbArg) {
    std::wstring exe = ModuleDir() + L"\\" + kHelperExe;
    HANDLE held = OpenBundledHelper(exe);
    if (!held) return false;
    SHELLEXECUTEINFOW info{sizeof(info)};
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    info.lpVerb = L"runas";
    info.lpFile = exe.c_str();
    info.lpParameters = verbArg;
    info.nShow = SW_HIDE;
    bool started = ShellExecuteExW(&info) && info.hProcess;
    DWORD error = GetLastError();
    CloseHandle(held);
    if (!started) {
        Wh_Log(L"helper %s not started: %u", verbArg, error);
        return false;
    }
    // Gives up on an unload: the installer goes on by itself, and its result is looked
    // for again the next time the add-on starts.
    WaitOrUnload(info.hProcess, 120000);
    DWORD code = 1;
    GetExitCodeProcess(info.hProcess, &code);
    CloseHandle(info.hProcess);
    Wh_Log(L"helper %s: %u", verbArg, code);
    return code == 0;
}

// ============================================================================
// Cleaning and ending programs (worker threads)
// ============================================================================

std::atomic<bool> g_cleaning;
void OnCleaned(uint64_t freed, bool helperUsed, bool ok);  // taskbar thread
void OnKilled(const std::wstring& key,
              const std::wstring& name,
              int killed,
              int left,
              int blocked,
              uint64_t freed,
              bool cancelled);

// Without the helper: the working sets of this user's programs this process may trim.
void TrimOwnWorkingSets(const std::vector<std::wstring>& exclude) {
    std::vector<BYTE> buffer;
    for (auto& p : Snapshot(buffer)) {
#ifdef BLOOM_WIDGET
        if (g_unloading) break;
        // The in-process widget skipped the shell and the other widgets with its own PID.
        if (!_wcsicmp(p.name.c_str(), L"explorer.exe") || !_wcsicmp(p.name.c_str(), L"BloomWidget.exe")) continue;
#endif
        if (p.pid == GetCurrentProcessId() || std::ranges::find(exclude, Lower(p.name)) != exclude.end()) continue;
        if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_QUOTA, FALSE, p.pid)) {
            EmptyWorkingSet(h);
            CloseHandle(h);
        }
    }
}

void StartClean(unsigned areas) {
    std::vector<std::wstring> exclude = g_prefs.exclude;
    if (g_cleaning.exchange(true)) return;
    bool helper = g_helper == HelperState::kReady;
    bool started = Worker([areas, exclude = std::move(exclude), helper] {
        uint64_t before = ReadMem().used;
        bool ok = true, used = false;
        if (helper) {
            std::wstring id = NewId();
            auto r = RunHelper(Format(L"v%d clean %u %s", kHelperProtocol, areas, id.c_str()), id);
            used = r.ran;
            ok = r.ran && r.ok;
        }
#ifdef BLOOM_WIDGET
        if (g_unloading) return;
#endif
        if (!used && (areas & kWorkingSets)) TrimOwnWorkingSets(exclude);
        Sleep(300);  // the counts settle
        uint64_t after = ReadMem().used;
        uint64_t freed = before > after ? before - after : 0;
        Wh_Log(L"cleaned %llu MB (helper %d, ok %d)", freed >> 20, used, ok);
        if (!g_thread.Post([freed, used, ok] { OnCleaned(freed, used, ok); })) g_cleaning = false;
    });
    if (!started) g_cleaning = false;
}

struct KillTarget {
    DWORD pid;
    uint64_t created;
    uint64_t privateWs;
};

// "Close first": the windows get WM_CLOSE, then what is still running after 3 s ends,
// unless it shows a window of its own on top (a "save changes?" question).
// owner: the window a UAC prompt belongs to, the taskbar the add-on's window opened from.
// key: the row's, which the result frees again (its name can change while this runs).
bool StartKill(const std::wstring& key, const std::wstring& name, std::vector<KillTarget> targets, HWND owner) {
    bool helper = g_helper == HelperState::kReady;
    return Worker([key, name, targets = std::move(targets), helper, owner] {
        struct Open {
            KillTarget t;
            HANDLE h;
        };
        std::vector<Open> open;
        int killed = 0, left = 0, blocked = 0;
        for (auto& t : targets) {
            HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, t.pid);
            if (h && ProcessCreated(h) == t.created)
                open.push_back({t, h});
            else if (h)
                CloseHandle(h);
            else if (GetLastError() == ERROR_ACCESS_DENIED)
                left++;  // it runs, out of this process's reach; any other error: it has ended
        }
        std::unordered_set<DWORD> pids;
        for (auto& o : open) pids.insert(o.t.pid);
        EnumWindows(
            [](HWND hwnd, LPARAM param) -> BOOL {
                DWORD pid = 0;
                GetWindowThreadProcessId(hwnd, &pid);
                if (((std::unordered_set<DWORD>*)param)->contains(pid) && IsWindowVisible(hwnd) &&
                    !GetWindow(hwnd, GW_OWNER))
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                return TRUE;
            },
            (LPARAM)&pids);
        for (int i = 0; i < 30 && !g_unloading; i++) {
            if (std::ranges::all_of(open, [](auto& o) { return WaitForSingleObject(o.h, 0) == WAIT_OBJECT_0; })) break;
            Sleep(100);
        }
        // Still running: a question on screen keeps it; the rest end.
        std::unordered_set<DWORD> asking;
        EnumWindows(
            [](HWND hwnd, LPARAM param) -> BOOL {
                DWORD pid = 0;
                GetWindowThreadProcessId(hwnd, &pid);
                if (IsWindowVisible(hwnd) && GetWindow(hwnd, GW_OWNER) && IsWindowEnabled(hwnd))
                    ((std::unordered_set<DWORD>*)param)->insert(pid);
                return TRUE;
            },
            (LPARAM)&asking);
        std::wstring adminArg;
        size_t adminCount = 0;  // at most kMaxKillTargets: more would be refused as bad arguments,
                                // which reads as a helper too old for "--ask"
        for (auto& o : open) {
            // An unload ends the wait above early, so nothing may be ended by force from there on.
            if (g_unloading) break;
            if (WaitForSingleObject(o.h, 0) == WAIT_OBJECT_0) continue;
            if (asking.contains(o.t.pid)) {
                blocked++;
            } else if (HANDLE t = OpenProcess(PROCESS_TERMINATE, FALSE, o.t.pid)) {
                if (TerminateProcess(t, 1)) WaitForSingleObject(o.h, 2000);
                CloseHandle(t);
            } else if (GetLastError() == ERROR_ACCESS_DENIED && adminCount < kMaxKillTargets) {
                adminCount++;
                adminArg += Format(L"%s%lu:%016llx", adminArg.empty() ? L"" : L",", o.t.pid, o.t.created);
            }
        }
        bool cancelled = false;
        if (!adminArg.empty() && helper && !g_unloading) {
            std::wstring id = NewId();
            AskHelper(Format(L"v%d kill %s ", kHelperProtocol, id.c_str()) + adminArg, id, owner, &cancelled);
        }
        uint64_t freed = 0;
        for (auto& o : open) {
            if (WaitForSingleObject(o.h, 0) == WAIT_OBJECT_0) {
                killed++;
                freed += o.t.privateWs;
            } else {
                left++;
            }
            CloseHandle(o.h);
        }
        g_thread.Post([key, name, killed, left, blocked, freed, cancelled] {
            OnKilled(key, name, killed, left, blocked, freed, cancelled);
        });
    });
}

// ============================================================================
// The widget: a RAM module with the percent in it, before each taskbar's clock
// ============================================================================

// 25:18, the same width as the brightness add-on's monitor next to it.
constexpr double kW = 25, kH = 18;
constexpr double kStroke = 1.3, kPinW = 1.7;
constexpr double kRailTop = kH + ui::kWidgetGap, kCell = 32;

enum class Meter { kMemory, kCpu };

struct Box4 {
    double x, y, w, h;
};
// An icon in its 25 x 18 box: a round-cornered body with the number in it, and its pins.
struct Outline {
    Box4 body;
    double radius;
    std::vector<Box4> pins;
};

// A RAM module stands on six feet, the middle one left out for the key notch. A processor
// has pins on its sides and three below.
const Outline& OutlineOf(Meter m) {
    static const Outline ram = [] {
        Outline o{{1.15, 0.95, kW - 2.3, 13.3}, 3.6, {}};
        double top = o.body.y + o.body.h - kStroke / 2;
        for (double x : {-7.0, -4.4, -1.8, 1.8, 4.4, 7.0})
            o.pins.push_back({kW / 2 + x - kPinW / 2, top, kPinW, 2.9 + kStroke / 2});
        return o;
    }();
    // The processor's body is as tall as the module's and in the same place, so the numbers
    // of the two (and of the brightness add-on's monitor) stand at one height; its side pins
    // end where the module's body does and its legs where the module's feet do (XAML strokes
    // a Rectangle inside its bounds).
    static const Outline cpu = [] {
        Box4 b = ram.body;
        double reach = 1.8;  // how far the side pins stand out of the body
        Outline o{{b.x + reach, b.y, b.w - 2 * reach, b.h}, 3.2, {}};
        double cx = o.body.x + o.body.w / 2, cy = o.body.y + o.body.h / 2;
        double right = o.body.x + o.body.w - kStroke / 2;
        for (double y : {-2.8, 2.8}) {
            o.pins.push_back({o.body.x - reach, cy + y - kPinW / 2, reach + kStroke / 2, kPinW});
            o.pins.push_back({right, cy + y - kPinW / 2, reach + kStroke / 2, kPinW});
        }
        for (double x : {-5.4, 0.0, 5.4}) o.pins.push_back({cx + x - kPinW / 2, ram.pins[0].y, kPinW, ram.pins[0].h});
        return o;
    }();
    return m == Meter::kCpu ? cpu : ram;
}

std::vector<Meter> MetersOf(Show show) {
    if (show == Show::kBoth) return {Meter::kMemory, Meter::kCpu};
    return {show == Show::kCpu ? Meter::kCpu : Meter::kMemory};
}

// The icon's colour at a percent: the taskbar's ink, amber from 80, red from 90.
uint32_t MeterColor(const bloom::Look& look, int percent) {
    auto ink = bloom::BarInkOf(look);
    return percent >= kDangerPercent ? ink.danger : percent >= kWarnPercent ? ink.warn : ink.text;
}

// Other Bloom add-ons in the tray find this one by name (the brightness add-on sits left of it).
constexpr PCWSTR kWidgetName = L"BloomAddon.memory-clean";

// The ink of bold Segoe UI text, from DirectWrite: x from the text's left edge, y from
// its baseline (up is negative), and where the baseline sits under the line's top.
struct InkBox {
    double left, top, right, bottom, baseline;
};
// The icons show few texts, so each is measured once and
// kept by text and size; a measuring that failed is not kept. Taskbar thread.
constexpr size_t kInkKept = 256;
std::optional<InkBox> MeasureInk(const std::wstring& s, double size) {
    static std::map<std::pair<std::wstring, double>, InkBox> kept;
    std::pair<std::wstring, double> key{s, size};
    if (auto it = kept.find(key); it != kept.end()) return it->second;
    winrt::com_ptr<IDWriteFactory> factory;
    winrt::com_ptr<IDWriteTextFormat> format;
    winrt::com_ptr<IDWriteTextLayout> layout;
    DWRITE_OVERHANG_METRICS o{};
    DWRITE_LINE_METRICS line{};
    UINT32 lines = 0;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(factory.put()))) ||
        FAILED(factory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                         DWRITE_FONT_STRETCH_NORMAL, float(size), L"", format.put())) ||
        FAILED(format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP)) ||
        FAILED(factory->CreateTextLayout(s.c_str(), UINT32(s.size()), format.get(), 0, 0, layout.put())) ||
        FAILED(layout->GetOverhangMetrics(&o)) || FAILED(layout->GetLineMetrics(&line, 1, &lines)) || !lines)
        return std::nullopt;
    InkBox box{-o.left, -o.top - line.baseline, o.right, o.bottom - line.baseline, line.baseline};
    if (kept.size() >= kInkKept) kept.clear();
    kept.emplace(std::move(key), box);
    return box;
}

// Puts a TextBlock on its Canvas with the ink of its text, not its line box, centred on
// (cx, cy): a line box keeps room above the digits, so centring it puts them low. XAML draws
// text pushed down to whole pixels, so the top goes on a whole pixel and the baseline is
// counted from it in whole pixels. units: pixels per canvas unit before the XAML root's scale.
void PlaceInk(const wuxc::TextBlock& text, double cx, double cy, double units = 1) {
    auto s = std::wstring(text.Text());
    double size = text.FontSize();
    text.Measure({std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity()});
    auto ink = MeasureInk(s, size);
    if (!ink) ink = InkBox{0, -0.7 * size, text.DesiredSize().Width, 0, 1.08 * size};
    double baseline = text.BaselineOffset() > 0 ? text.BaselineOffset() : ink->baseline;
    auto root = text.XamlRoot();
    double px = units * (root && root.RasterizationScale() > 0 ? root.RasterizationScale() : 1.0);
    double drop = std::ceil(baseline * px - 0.01);  // whole pixels from the top to the drawn baseline
    double goal = cy - (ink->top + ink->bottom) / 2;  // the baseline that centres the ink
    wuxc::Canvas::SetLeft(text, cx - (ink->left + ink->right) / 2);
    wuxc::Canvas::SetTop(text, std::round(goal * px - drop) / px);
    ui::FitWidgetNumber(text, ink->left, ink->right);
}

// One drawing of an icon, used on the taskbar and in the settings.
struct MeterIcon {
    Meter meter = Meter::kMemory;
    wuxc::Canvas canvas{nullptr};
    wuxs::Rectangle body{nullptr}, fill{nullptr};
    std::vector<wuxs::Rectangle> pins;
    wuxc::TextBlock text{nullptr};
    ui::Bar level;
    uint32_t levelInk = 0;
    double scale = 1;
    ui::Handlers handlers;  // the canvas's

    void Build(Meter m, double s, const bloom::Look& look) {
        meter = m;
        scale = s;
        const Outline& o = OutlineOf(m);
        canvas = wuxc::Canvas();
        canvas.Width(kW * s);
        canvas.Height((kRailTop + ui::kWidgetRail) * s);
        canvas.Background(ui::Brush(0));  // Keep the bitmap bounds independent of the current digits.
        wuxm::ScaleTransform st;
        st.ScaleX(s);
        st.ScaleY(s);
        wuxc::Canvas inner;
        inner.RenderTransform(st);
        fill = wuxs::Rectangle();
        body = wuxs::Rectangle();
        for (auto* r : {&fill, &body}) {
            r->Width(o.body.w);
            r->Height(o.body.h);
            r->RadiusX(o.radius);
            r->RadiusY(o.radius);
            wuxc::Canvas::SetLeft(*r, o.body.x);
            wuxc::Canvas::SetTop(*r, o.body.y);
        }
        body.StrokeThickness(kStroke);
        inner.Children().Append(fill);
        for (auto& p : o.pins) {
            wuxs::Rectangle pin;
            pin.Width(p.w);
            pin.Height(p.h);
            wuxc::Canvas::SetLeft(pin, p.x);
            wuxc::Canvas::SetTop(pin, p.y);
            inner.Children().Append(pin);
            pins.push_back(pin);
        }
        inner.Children().Append(body);
        text = wuxc::TextBlock();
        text.IsTextScaleFactorEnabled(false);  // part of the fixed-size glyph measured by DirectWrite
        text.FontFamily(wuxm::FontFamily(ui::kFont));
        text.FontWeight(winrt::Windows::UI::Text::FontWeights::Bold());
        inner.Children().Append(text);
        levelInk = g_tones[look.dark].accent;
        level = ui::WidgetLevel(look, levelInk, kW);
        level.root.Width(kW);
        wuxc::Canvas::SetTop(level.root, kRailTop);
        inner.Children().Append(level.root);
        canvas.Children().Append(inner);
        // The pixel grid is known once the icon is on a taskbar.
        ui::Keep(handlers, canvas.Loaded(winrt::auto_revoke, [t = text, m, s](auto&&, auto&&) { PlaceText(t, m, s); }));
    }

    static void PlaceText(const wuxc::TextBlock& t, Meter m, double s) {
        auto& b = OutlineOf(m).body;
        PlaceInk(t, b.x + b.w / 2, b.y + b.h / 2, s);
    }

    void Paint(int percent, IconStyle style, const bloom::Look& look) {
        auto& b = OutlineOf(meter).body;
        auto color = MeterColor(look, percent);
        auto brush = SharedBrush(color);
        body.Stroke(brush);
        for (auto& p : pins) p.Fill(brush);
        if (style == IconStyle::kLine) {
            fill.Visibility(wux::Visibility::Collapsed);
        } else {
            fill.Visibility(wux::Visibility::Visible);
            bool solid = style == IconStyle::kSolid;
            fill.Fill(SharedBrush(solid ? color : bloom::Faded(color, 0.16)));
            wuxm::RectangleGeometry clip;
            clip.Rect({0, 0, float(solid ? b.w : b.w * std::clamp(percent, 0, 100) / 100.0), float(b.h)});
            fill.Clip(clip);
        }
        text.Text(std::to_wstring(percent));
        text.FontSize(10);
        auto words = percent >= kDangerPercent ? look.danger.word
                     : percent >= kWarnPercent ? look.warn.word
                                               : look.text;
        text.Foreground(SharedBrush(style == IconStyle::kSolid ? bloom::OnAccent(look, color) : words));
        PlaceText(text, meter, scale);
        auto ink = percent >= kWarnPercent ? color : g_tones[look.dark].accent;
        if (ink != levelInk) level.Paint(levelInk = ink);
        level.Set(percent / 100.0);
    }
};

struct Widget {
    HWND taskbar = nullptr;
    wuxc::Grid root{nullptr};
    wuxc::Button button{nullptr};
    wuxc::StackPanel row{nullptr};
    std::vector<MeterIcon> icons;
    Show show{};
    std::vector<int> shown;  // the numbers drawn, one per icon
    IconStyle style{};
    const bloom::Look* look = nullptr;  // painted with
    double grid = 0;   // the pixel grid the numbers were placed on
    std::wstring tip;  // the tooltip and name as last set
    bool hover = false;
    bool column = false;  // the icons stand one above the other, as in a tray that is a column
    ui::Handlers handlers;  // root's
};
std::vector<std::unique_ptr<Widget>> g_widgets;  // taskbar thread
Mem g_mem;
int g_percent = 0;  // memory in use
int g_cpu = 0;      // the processor's use over the last refresh
void TogglePanel(Widget& w, std::optional<Meter> meter = {});
void OnShowChanged(bool redrawSettings = true);

int PercentOf(Meter m) {
    return m == Meter::kCpu ? g_cpu : g_percent;
}

std::wstring TipOf(Meter m) {
    if (m == Meter::kCpu) return Format(T(L"CPU %d %%", L"CPU %d%%"), g_cpu);
    return Format(T(L"메모리 %d %%, %s / %s GB", L"Memory %d%%, %s / %s GB"), g_percent, Gb(g_mem.used).c_str(),
                  Gb(g_mem.total).c_str());
}

// Whether `tray` stacks its parts in a column, as the taskbar's does at a screen's side (a
// StackPanel turned to vertical).
bool IsColumnTray(const wux::FrameworkElement& tray) {
    auto stack = tray.try_as<wuxc::StackPanel>();
    return stack && stack.Orientation() == wuxc::Orientation::Vertical;
}

// Lays the icons side by side in a tray that runs along the taskbar, one over the other in a
// tray that is a column. In the column each icon gets a 32 tall cell, centred, as the
// other add-ons' widgets are 32 tall, so the icons keep their rhythm. Checked on every
// tick and every paint, so a taskbar turned to or from a side re-lays the widget at once.
// False when the widget is in no tray.
bool LayoutWidget(Widget& w) {
    auto tray = Parent(w.root);
    if (!tray) return false;
    bool column = IsColumnTray(tray);
    if (column == w.column) return true;
    w.column = column;
    w.row.Orientation(column ? wuxc::Orientation::Vertical : wuxc::Orientation::Horizontal);
    w.row.Spacing(column ? kCell - kRailTop - ui::kWidgetRail : 15);
    w.row.HorizontalAlignment(column ? wux::HorizontalAlignment::Center : wux::HorizontalAlignment::Stretch);
    Wh_Log(L"widget on %p laid out %s", w.taskbar, column ? L"in a column" : L"in a row");
    return true;
}

// The pixel grid the widget is on: PlaceInk puts the numbers on whole pixels of it.
double GridOf(const Widget& w) {
    auto root = w.root.XamlRoot();
    return root ? root.RasterizationScale() : 0;
}

// The plate behind the icons, lit while the pointer is on them.
void PaintPlate(const Widget& w, const bloom::Look& look) {
    w.root.CornerRadius(ui::Round(bloom::Corner(look, kCell)));
    w.root.Background(SharedBrush(w.hover ? look.plane1 : 0));
}

// The tooltip and the name read out, set only when their text changed.
void ShowTip(Widget& w) {
    std::wstring tip;
    for (auto& icon : w.icons) tip += (tip.empty() ? L"" : L"\n") + TipOf(icon.meter);
    if (tip == w.tip) return;
    ui::SetTip(w.button, tip);
    w.tip = std::move(tip);
}

// Draws what changed: an icon whose number is no longer the one drawn, or every icon when
// the style, the look or the pixel grid changed or `force` says so. A tick that changes
// nothing ends at the first check, before anything is laid out or made.
void PaintWidget(Widget& w, bool force = false) {
    const bloom::Look& look = LookOf(DarkOn(w.root));
    if (w.icons.empty() || w.show != g_prefs.show || w.look != &look || force) {
        w.icons.clear();  // their handlers first
        w.row.Children().Clear();
        for (Meter m : MetersOf(g_prefs.show)) {
            w.icons.emplace_back().Build(m, 1.0, look);
            w.row.Children().Append(w.icons.back().canvas);
        }
        w.show = g_prefs.show;
        w.shown.assign(w.icons.size(), -1);
        ui::FocusRing(w.button, look, bloom::Corner(look, kCell), 0);
        force = true;
    }
    double grid = GridOf(w);
    bool all = force || w.style != g_prefs.icon || grid != w.grid;
    bool any = all;
    for (size_t i = 0; !any && i < w.icons.size(); i++) any = w.shown[i] != PercentOf(w.icons[i].meter);
    if (!any) return;
    LayoutWidget(w);
    // On another pixel grid every number is placed again, as when all were drawn each time.
    w.grid = grid;
    w.style = g_prefs.icon;
    w.look = &look;
    for (size_t i = 0; i < w.icons.size(); i++) {
        int percent = PercentOf(w.icons[i].meter);
        if (!all && w.shown[i] == percent) continue;
        w.icons[i].Paint(percent, g_prefs.icon, look);
        w.shown[i] = percent;
    }
    if (all) PaintPlate(w, look);
    ShowTip(w);
#ifdef BLOOM_WIDGET
    bloom::widget::Invalidate();
#endif
}

// The mouse came over the widget or left it. Only the fill behind the icons changes, and
// the tooltip with the figures as they are now; the icons are drawn again only as far as
// they are no longer what was drawn.
void HoverWidget(Widget& w, bool hover) {
    w.hover = hover;
    if (w.icons.empty() || w.show != g_prefs.show || w.grid != GridOf(w)) {
        PaintWidget(w, true);
        return;
    }
    PaintPlate(w, LookOf(DarkOn(w.root)));
    PaintWidget(w);
    ShowTip(w);
}

// A right click switches memory and the processor, as the setting does; with both shown
// it does nothing. Either way the taskbar's own menu stays shut.
void SwitchMeter() {
    if (g_prefs.show == Show::kBoth) return;
    g_prefs.show = g_prefs.show == Show::kMemory ? Show::kCpu : Show::kMemory;
    SavePrefs();
    OnShowChanged();
}

std::unique_ptr<Widget> BuildWidget(HWND taskbar) {
    auto w = std::make_unique<Widget>();
    w->taskbar = taskbar;
    w->root = wuxc::Grid();
    w->root.Name(kWidgetName);
    w->root.Margin({2, 0, 2, 0});
    w->root.VerticalAlignment(wux::VerticalAlignment::Center);
    w->root.Background(ui::Brush(0));
    w->row = wuxc::StackPanel();
    w->row.Orientation(wuxc::Orientation::Horizontal);
    // Two icons stand as far apart as two tray icons: the 15 between the brightness add-on's
    // icon (6 + 2) and this widget's (2 + 5).
    w->row.Spacing(15);
    wuxc::Viewbox fit;
    fit.StretchDirection(wuxc::StretchDirection::DownOnly);
    fit.VerticalAlignment(wux::VerticalAlignment::Center);
    fit.HorizontalAlignment(wux::HorizontalAlignment::Center);
    fit.Margin({5, 4, 5, 4});
    fit.Child(w->row);
    w->button = ui::impl::Plain<wuxc::Button>(w->handlers, LookOf(DarkOn(nullptr)), fit, 0);
    w->root.Children().Append(w->button);
    Widget* raw = w.get();
    auto& h = w->handlers;
    ui::Keep(h, w->root.PointerEntered(winrt::auto_revoke, [raw](auto&&, auto&&) { HoverWidget(*raw, true); }));
    ui::Keep(h, w->root.PointerExited(winrt::auto_revoke, [raw](auto&&, auto&&) { HoverWidget(*raw, false); }));
    ui::OnClick(h, w->button, [raw] { TogglePanel(*raw); });
    ui::Keep(h, w->root.RightTapped(winrt::auto_revoke, [](auto&&, wux::Input::RightTappedRoutedEventArgs const& args) {
        args.Handled(true);
        SwitchMeter();
    }));
    ui::Keep(
        h, w->root.ContextRequested(winrt::auto_revoke, [](auto&&, wux::Input::ContextRequestedEventArgs const& args) {
            args.Handled(true);
        }));
    return w;
}

// Takes the root out of its tray; the widget can go in again.
void DetachWidget(Widget& w) {
    if (w.root) TakeFromTray(w.root);
}

// For good: its handlers are revoked before XAML lets go of the elements, which can be a
// frame later, when the add-on may be unloaded.
void RemoveWidget(Widget& w) {
    w.handlers.clear();
    w.icons.clear();
    DetachWidget(w);
}

// Every taskbar gets one, before its clock; ones whose tray was rebuilt go in again.
void PlaceWidgets() {
    auto taskbars = Taskbars();
    std::erase_if(g_widgets, [&](auto& w) {
        bool gone = std::ranges::find(taskbars, w->taskbar) == taskbars.end();
        if (gone) RemoveWidget(*w);
        return gone;
    });
    for (HWND hwnd : taskbars) {
        auto it = std::ranges::find_if(g_widgets, [&](auto& w) { return w->taskbar == hwnd; });
        if (it != g_widgets.end() && Parent((*it)->root) && (*it)->root.IsLoaded()) continue;
        auto tray = TrayPanel(hwnd);
        if (!tray) {
            static bool logged = false;
            if (!std::exchange(logged, true)) Wh_Log(L"no tray panel on %p yet", hwnd);
            continue;
        }
        if (it == g_widgets.end()) {
            g_widgets.push_back(BuildWidget(hwnd));
            it = g_widgets.end() - 1;
        } else {
            DetachWidget(**it);
        }
        // A widget of an earlier load of this mod would be a stranger now.
        for (uint32_t i = tray.Children().Size(); i-- > 0;)
            if (auto e = tray.Children().GetAt(i).try_as<wux::FrameworkElement>(); e && e.Name() == kWidgetName)
                TakeFromTray(e);
        InsertInTray(tray, ClockIndex(tray), (*it)->root);
        PaintWidget(**it, true);
        Wh_Log(L"widget placed on %p", hwnd);
    }
}

// ============================================================================
// The readings for PillTaskbar's islands, which can show memory and CPU use as these
// icons (PillTaskbar's docs/addon-protocol.md): on the primary taskbar window, with a
// note there each time they change
// ============================================================================

constexpr wchar_t kFiguresProp[] = L"MemoryClean.Figures";

#ifndef BLOOM_WIDGET
UINT FiguresChangedMsg() {
    static UINT msg = RegisterWindowMessageW(L"MemoryClean.FiguresChanged");
    return msg;
}

HWND g_figuresOn = nullptr;     // the window that carries them
ULONG_PTR g_figures = 0;        // as it carries them

// The primary taskbar's window. It is looked for among the windows only once the one found
// before is gone, or is no longer a window of that class (its handle given to another).
// Taskbar thread.
HWND PrimaryTray() {
    static HWND known = nullptr;
    static ATOM cls = 0;
    if (known && IsWindow(known) && GetClassWord(known, GCW_ATOM) == cls) return known;
    known = FindWindowW(L"Shell_TrayWnd", nullptr);
    cls = known ? GetClassWord(known, GCW_ATOM) : 0;
    return known;
}
#endif

// Bits 0-7 memory use, 8-15 CPU use, 16-17 the icon style, 24 set while this runs.
// `gone`: taken off, as the add-on stops. Taskbar thread.
void PublishFigures(bool gone = false) {
#ifdef BLOOM_WIDGET
    HWND primary = gone ? nullptr : bloom::widget::window;
#else
    HWND primary = gone ? nullptr : PrimaryTray();
#endif
    ULONG_PTR value = primary ? ULONG_PTR(1) << 24 | ULONG_PTR(int(g_prefs.icon)) << 16 |
                                    ULONG_PTR(std::clamp(g_cpu, 0, 100)) << 8 |
                                    ULONG_PTR(std::clamp(g_percent, 0, 100))
                              : 0;
#ifdef BLOOM_WIDGET
    if (gone)
        RemovePropW(bloom::widget::window, kFiguresProp);
    else
        SetPropW(primary, kFiguresProp, HANDLE(value));
#else
    if (primary == g_figuresOn && value == g_figures) return;
    if (g_figuresOn && g_figuresOn != primary) {
        RemovePropW(g_figuresOn, kFiguresProp);
        PostMessageW(g_figuresOn, FiguresChangedMsg(), 0, 0);
    }
    if (primary && SetPropW(primary, kFiguresProp, HANDLE(value)))
        PostMessageW(primary, FiguresChangedMsg(), 0, 0);
    else
        primary = nullptr;
    g_figuresOn = primary;
    g_figures = primary ? value : 0;
#endif
}

// ============================================================================
// Parts of the window that only this add-on has; the rest are bloom_xaml.h's
// ============================================================================

constexpr PCWSTR kGlyphSettings = L"\uE713", kGlyphLock = L"\uE72E", kGlyphShield = L"\uEA18", kGlyphClose = L"\uE711",
                 kGlyphAdd = L"\uE710", kGlyphSearch = L"\uE721", kGlyphCheck = L"\uE73E", kGlyphWarn = L"\uE7BA";

ui::Handlers g_keep;  // the open page's

// Drops `handlers` once the event that is being handled, which can be one of theirs, has
// finished.
void LetGo(ui::Handlers& handlers) {
    if (handlers.empty()) return;
    auto old = std::make_shared<ui::Handlers>(std::move(handlers));
    handlers.clear();
    if (!g_thread.Post([old] { old->clear(); })) old->clear();
}

wux::Visibility Shown(bool v) {
    return v ? wux::Visibility::Visible : wux::Visibility::Collapsed;
}

// A memory module as an outline, for the head.
wux::FrameworkElement ModuleIcon(double size, uint32_t ink) {
    constexpr double kLine = 1.7;
    wuxc::Canvas canvas;
    canvas.Width(24);
    canvas.Height(24);
    wuxs::Rectangle body;
    body.Width(18 + kLine);
    body.Height(9 + kLine);
    body.RadiusX(2.6);
    body.RadiusY(2.6);
    body.Stroke(ui::Brush(ink));
    body.StrokeThickness(kLine);
    wuxc::Canvas::SetLeft(body, 3 - kLine / 2);
    wuxc::Canvas::SetTop(body, 7 - kLine / 2);
    canvas.Children().Append(body);
    auto stroke = [&](double x, double top, double bottom) {
        wuxs::Line line;
        line.X1(x);
        line.X2(x);
        line.Y1(top);
        line.Y2(bottom);
        line.Stroke(ui::Brush(ink));
        line.StrokeThickness(kLine);
        line.StrokeStartLineCap(wuxm::PenLineCap::Round);
        line.StrokeEndLineCap(wuxm::PenLineCap::Round);
        canvas.Children().Append(line);
    };
    for (double x : {6.0, 10.0, 14.0, 18.0}) stroke(x, 16, 19);
    for (double x : {8.0, 12.0, 16.0}) stroke(x, 10.5, 13);
    wuxc::Viewbox box;
    box.Width(size);
    box.Height(size);
    box.Child(canvas);
    return box;
}

// A program's icon once loaded, else its first letter, on a plane as an app's icon has it.
struct Tile {
    wuxc::Border root{nullptr};
    wuxc::Image image{nullptr};
    wuxc::TextBlock letter{nullptr};
};

Tile MakeTile(const bloom::Look& look, double size, const std::wstring& name) {
    Tile t;
    t.root = ui::Box(look.app * size, look.raised);
    t.root.Width(size);
    t.root.Height(size);
    t.root.VerticalAlignment(wux::VerticalAlignment::Center);
    wuxc::Grid inside;
    t.letter = ui::Text(name.empty() ? L"?" : std::wstring(1, towupper(name[0])), look.type.name);
    t.letter.HorizontalAlignment(wux::HorizontalAlignment::Center);
    t.image = wuxc::Image();
    t.image.Width(24);
    t.image.Height(24);
    inside.Children().Append(t.letter);
    inside.Children().Append(t.image);
    t.root.Child(inside);
    return t;
}

void ShowIcon(const Tile& t, const wuxm::ImageSource& source) {
    t.image.Source(source);
    t.letter.Visibility(wux::Visibility::Collapsed);
}

// Keep each independent toggle the same width when its state changes.
wuxc::Primitives::ToggleButton AreaKey(const bloom::Look& look,
                                       const std::wstring& label,
                                       bool on,
                                       std::function<void(bool)> changed) {
    double height = look.size.button, corner = bloom::Corner(look, float(height));
    auto plate = ui::MakePlate({}, corner, -height, -height);
    plate.root.MinHeight(height);
    plate.face.BorderThickness({1, 1, 1, 1});
    auto words = ui::Text(label, look.type.key.size, look.text, 600);
    words.Margin({12, 4, 12, 4});
    words.HorizontalAlignment(wux::HorizontalAlignment::Center);
    words.Measure({INFINITY, INFINITY});
    plate.root.MinWidth(std::min<double>(std::ceil(words.DesiredSize().Width), ui::Inner(look, look.size.window)));
    wuxc::Grid all;
    all.Children().Append(plate.root);
    all.Children().Append(words);
    auto key = ui::impl::Plain<wuxc::Primitives::ToggleButton>(g_keep, look, all, corner);
    key.IsThreeState(false);
    key.IsChecked(on);
    wux::Automation::AutomationProperties::SetName(key, label);
    auto weak = winrt::make_weak(key);
    auto fills = [weak, &look] {
        auto button = weak.get();
        bool lit = button && button.IsChecked() && button.IsChecked().Value();
        auto over = bloom::Flat(lit ? look.tileOnHover : look.plane1);
        return ui::Fills{bloom::Flat(lit ? look.tileOn : look.tile), over, bloom::Further(look, over)};
    };
    auto paint = [weak, words, plate, fills, &look] {
        if (auto button = weak.get()) {
            bool lit = button.IsChecked() && button.IsChecked().Value();
            ui::Weigh(words, lit ? 600 : look.type.key.weight);
            words.Foreground(ui::Brush(lit ? look.text : look.dim));
            plate.face.BorderBrush(ui::Brush(lit ? bloom::Faded(look.text, 0.35) : look.line));
            plate.Paint(button.IsPointerOver() ? fills().over : fills().rest);
        }
    };
    ui::Answer(g_keep, key, plate, fills);
    ui::OnProperty(g_keep, key, wuxc::Primitives::ToggleButton::IsCheckedProperty(), paint);
    ui::OnClick(g_keep, key, [weak, changed] {
        if (auto button = weak.get()) changed(button.IsChecked() && button.IsChecked().Value());
    });
    paint();
    return key;
}

// A field to search in on the bare panel, `height` tall: `changed` gets the lower-cased words as they are typed.
// `focus` puts the caret in it once it is on screen.
wuxc::Grid SearchField(const bloom::Look& look,
                       const bloom::Tones& tones,
                       double height,
                       const std::wstring& words,
                       std::function<void(const std::wstring&)> changed,
                       bool focus = false) {
    bloom::Surface field = look.field;
    if (!field.Lined()) field.Ring(look.line);
    auto plate = ui::MakePlate(field, bloom::Corner(look, float(height)), -60, height);
    auto row = ui::Columns({0, -1}, 8);
    row.Margin({12, 0, 12, 0});
    row.Children().Append(ui::Glyph(kGlyphSearch, 13, look.quiet));
    wuxc::TextBox box;
    ui::BareTextBox(box, look, tones, 13);
    box.PlaceholderForeground(ui::Brush(look.quiet));
    box.PlaceholderText(T(L"찾기", L"Search"));
    wux::Automation::AutomationProperties::SetName(box, box.PlaceholderText());
    box.Text(words);
    ui::Keep(g_keep, box.TextChanged(winrt::auto_revoke,
                                     [box, changed](auto&&, auto&&) { changed(std::wstring(box.Text())); }));
    if (focus)
        ui::Keep(g_keep,
                 box.Loaded(winrt::auto_revoke, [box](auto&&, auto&&) { box.Focus(wux::FocusState::Programmatic); }));
    row.Children().Append(ui::InColumn(box, 1));
    plate.root.Children().Append(row);
    ui::OnClick(g_keep, plate.root, [box] { box.Focus(wux::FocusState::Programmatic); });
    return plate.root;
}

// A quiet position marker, not a second target over the buttons. Scrolling still belongs to the viewer.
wuxc::Grid WithMarker(const bloom::Look& look, const wuxc::ScrollViewer& scroll) {
    scroll.VerticalScrollBarVisibility(wuxc::ScrollBarVisibility::Hidden);
    auto thumb = ui::Box(1.5, look.faint);
    thumb.Width(3);
    thumb.Height(0);
    thumb.IsHitTestVisible(false);
    thumb.HorizontalAlignment(wux::HorizontalAlignment::Right);
    thumb.VerticalAlignment(wux::VerticalAlignment::Top);
    wuxm::TranslateTransform place;
    thumb.RenderTransform(place);
    auto hover = std::make_shared<bool>(false);
    auto update = [weak = winrt::make_weak(scroll), thumb, place, hover] {
        auto view = weak.get();
        if (!view) return;
        double high = view.ViewportHeight(), past = view.ScrollableHeight();
        if (!*hover || high <= 0 || past <= 0) return thumb.Height(0);
        double size = std::min(high, std::max(18.0, high * high / (high + past)));
        thumb.Height(size);
        place.Y((high - size) * std::clamp(view.VerticalOffset() / past, 0.0, 1.0));
    };
    ui::OnHover(
        g_keep, scroll,
        [hover, update] {
            *hover = true;
            update();
        },
        [hover, update] {
            *hover = false;
            update();
        });
    ui::Keep(g_keep, scroll.ViewChanged(winrt::auto_revoke, [update](auto&&, auto&&) { update(); }));
    ui::Keep(g_keep, scroll.SizeChanged(winrt::auto_revoke, [update](auto&&, auto&&) { update(); }));
    wuxc::Grid both;
    both.Children().Append(scroll);
    both.Children().Append(thumb);
    return both;
}

// Rows of a Grid, each as tall as what is in it; `rest`, counted from 0, takes what is left.
void SetRows(const wuxc::Grid& grid, std::initializer_list<wux::FrameworkElement> rows, int rest) {
    int i = 0;
    for (auto& row : rows) {
        wuxc::RowDefinition line;
        line.Height(i == rest ? wux::GridLength{1, wux::GridUnitType::Star} : wux::GridLengthHelper::Auto());
        grid.RowDefinitions().Append(line);
        wuxc::Grid::SetRow(row, i++);
        grid.Children().Append(row);
    }
}

// ============================================================================
// The window: the clean page, the programs, the settings and the program picker
// ============================================================================

enum class Page { kClean, kPrograms, kSettings, kPick };

// Everything a row's drawing goes by (PaintRow): a row is drawn again only when this is no
// longer what was drawn.
struct RowLook {
    std::wstring name, cpuText, memText;
    size_t count = 0, asked = 0;  // how many processes the row stands for, and how many its question
    bool sortCpu = false, hot = false, hover = false, focused = false, locked = false, busy = false, hung = false,
         admin = false;
    bool operator==(const RowLook&) const = default;
};

struct Row {
    std::wstring key;  // ProgramKey
    std::wstring name, path;
    std::vector<KillTarget> targets;
    std::vector<KillTarget> asked;  // the ones its open question is about; empty while none is open
    uint64_t mem = 0;
    double cpu = -1;
    bool locked = false, admin = false, hung = false, iconAsked = false;
    bool hover = false, focused = false, busy = false;
    std::optional<RowLook> painted;  // as PaintRow drew it last
    wuxc::Border root{nullptr};  // holds the line, or the question once "end" is pressed
    wuxc::Grid line{nullptr};
    Tile tile;
    wuxc::TextBlock title{nullptr}, cpuText{nullptr}, memText{nullptr}, lock{nullptr};
    wuxc::StackPanel badges{nullptr};
    ui::Button kill;
    // The confirmation is only made when first shown.
    wuxc::Button cancel{nullptr}, confirm{nullptr};
    wuxc::Grid ask{nullptr};
    Tile askTile;
    wuxc::TextBlock askText{nullptr}, yesText{nullptr};
    ui::Handlers handlers;  // of all of these

    ~Row() { LetGo(handlers); }
};

// The words of the memory figure: the percent, and at its right end the CPU's use while the
// figure is pointed at, else a warning over the danger line.
struct FigureWords {
    wuxc::TextBlock number{nullptr}, unit{nullptr}, cpu{nullptr}, alert{nullptr};
};

// One reading of the running programs. The processes of one file are one program; another file
// of the same name in another folder is another one.
struct Program {
    std::wstring file, path;  // `path` is empty when Windows does not tell it
    std::vector<KillTarget> targets;
    uint64_t mem = 0;
    double cpu = 0;
    bool cpuKnown = true, admin = false, hung = false;
};
struct Reading {
    std::map<std::wstring, Program> programs;  // by ProgramKey
    size_t processes = 0;
};

struct PanelState {
    HWND taskbar = nullptr;
    const bloom::Look* look = nullptr;
    const bloom::Tones* tones = nullptr;
    wuxc::Flyout flyout{nullptr};
    wuxc::Border bubble{nullptr}, headHost{nullptr}, pageHost{nullptr};
    ui::Handlers headKeep;
    ui::Segment tabs;
    Page page = Page::kClean;
    bool cpuView = false;  // A CPU-cell press does not overwrite the user's saved sort choice.
    bool dismissing = false;
    bool ByCpu() const { return cpuView || g_prefs.sortCpu; }
    double room = INFINITY;  // the tallest the window may be on its monitor
    // clean page
    FigureWords words;          // null while another page is shown
    ui::Meter meter;            // the figure with its gauge
    ui::Meter commitMeter;      // the commit with its own
    double share = -1;          // what the gauge shows; below 0 before the first
    std::optional<bool> alert;  // drawn over the danger line; none before the first
    bool cpuShown = false;
    wuxc::ContentControl figure{nullptr}, details{nullptr};
    wuxc::TextBlock usage{nullptr}, commit{nullptr}, cache{nullptr};
    wuxc::Grid cacheLine{nullptr};
    wuxc::TextBlock detailsTip{nullptr};  // whose words change while it is open
    std::wstring figureName;
    wux::FrameworkElement notice{nullptr};
    wuxc::TextBlock noticeText{nullptr}, last{nullptr}, autoLine{nullptr};
    ui::Button cleanButton;
    // programs page
    wuxc::StackPanel list{nullptr};
    wuxc::TextBlock foot{nullptr}, none{nullptr}, toast{nullptr}, toastMark{nullptr}, colMem{nullptr};
    wuxc::Grid toastBox{nullptr};
    std::wstring filter, pickerFilter;
    std::map<std::wstring, std::unique_ptr<Row>> rows;
    std::vector<std::wstring> order;
    std::vector<BYTE> buffer;
    std::unordered_map<DWORD, std::pair<uint64_t, uint64_t>> lastCpu;  // pid -> (created, cpu time)
    uint64_t lastCpuAt = 0;
    winrt::Windows::System::DispatcherQueueTimer firstSample{nullptr};
    winrt::Windows::System::DispatcherQueueTimer::Tick_revoker sampled;
    std::unordered_map<std::wstring, double> tickCpu;  // key -> CPU % at the last tick, -1 when not known yet
    std::unordered_map<std::wstring, std::wstring> known;  // key -> the program's own name
    struct Seen {
        uint64_t created;
        bool admin;  // needs admin to end
        std::wstring path;
    };
    std::unordered_map<DWORD, Seen> seen;  // pid -> what is asked of a process once
    // the picker
    std::map<std::wstring, std::wstring> running;  // lower-case file name -> file name, as the page was opened
    // Revoked before Hide: Closed comes after it, by when an unload may have freed the handler.
    wuxc::Primitives::FlyoutBase::Opened_revoker opened;
    wuxc::Primitives::FlyoutBase::Closing_revoker closing;
    wuxc::Primitives::FlyoutBase::Closed_revoker closed;
    bloom::DewShade shade;  // the window's shadows, while the flyout is open
};
std::unique_ptr<PanelState> g_panel;

void CALLBACK ShadeMoved(HWINEVENTHOOK, DWORD, HWND window, LONG object, LONG, DWORD, DWORD) {
    if (object == OBJID_WINDOW && g_panel && window == g_panel->shade.popup) g_panel->shade.Follow();
}
uint64_t g_panelClosedAt = 0;
std::optional<Meter> g_closedMeter;

std::optional<Meter> ShownMeter() {
    if (g_panel->page == Page::kClean) return Meter::kMemory;
    if (g_panel->page == Page::kPrograms && g_panel->ByCpu()) return Meter::kCpu;
    return {};
}
// The last program ending's result, shown on the programs page until the window closes. One
// that comes in while it is closed (a UAC prompt takes the focus) shows the next time it opens.
std::wstring g_toastText;
bool g_toastDone = false;  // it ended

void ShowPage(Page page);
void RefreshClean(bool move = false);
void RefreshPrograms(bool tick = false);
void DrawPrograms(Reading& reading);
void DropIconJobs();

std::wstring BaseName(const std::wstring& file) {
    std::wstring s = file;
    if (Lower(s).ends_with(L".exe")) s.resize(s.size() - 4);
    if (!s.empty()) s[0] = towupper(s[0]);
    return s;
}

// What tells one program from another: its whole path, or its file name when the path is not
// known, in lower case.
std::wstring ProgramKey(const std::wstring& path, const std::wstring& file) {
    return Lower(path.empty() ? file : path);
}

// The program's own name, once its icon has been read, else its file's.
std::wstring NameOf(const std::wstring& key, const std::wstring& file) {
    auto known = g_panel->known.find(key);
    return known == g_panel->known.end() ? BaseName(file) : known->second;
}

// The name for all programs whose file is called `file`, which an exclusion holds for: their own
// where the ones read so far share it, else the file's.
std::wstring NameOfAll(const std::wstring& file) {
    std::wstring end = L"\\" + Lower(file), name;
    for (auto& [key, own] : g_panel->known) {
        if (!(L"\\" + key).ends_with(end)) continue;
        if (!name.empty() && name != own) return BaseName(file);
        name = own;
    }
    return name.empty() ? BaseName(file) : name;
}

// The pages other than the clean one: the panel's outer height.
constexpr double kTall = 560;

// ---- what the clean page says -----------------------------------------------------

// The local time of a FILETIME, which counts in UTC.
SYSTEMTIME LocalTime(uint64_t at) {
    FILETIME time{DWORD(at), DWORD(at >> 32)};
    SYSTEMTIME utc{}, local{};
    FileTimeToSystemTime(&time, &utc);
    SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local);
    return local;
}

// When memory was last cleaned and how much that freed: the time of day, with the date when it
// was not today.
std::wstring LastLine() {
    if (!g_prefs.lastCleanAt) return T(L"아직 정리하지 않음", L"Not cleaned yet");
    SYSTEMTIME at = LocalTime(g_prefs.lastCleanAt), now = LocalTime(NowFiletime());
    std::wstring time = Format(L"%d:%02d", at.wHour, at.wMinute), freed = Bytes(g_prefs.lastFreed);
    if (at.wYear == now.wYear && at.wMonth == now.wMonth && at.wDay == now.wDay)
        return g_korean ? time + L"에 " + freed + L" 비움" : L"Freed " + freed + L" at " + time;
    static constexpr PCWSTR kMonths[] = {L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun",
                                         L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"};
    return g_korean ? Format(L"%d월 %d일 %s에 %s 비움", at.wMonth, at.wDay, time.c_str(), freed.c_str())
                    : Format(L"Freed %s on %s %d at %s", freed.c_str(), kMonths[(at.wMonth + 11) % 12], at.wDay,
                             time.c_str());
}

// When it cleans by itself; empty while it does not.
std::wstring AutoLine() {
    if (g_prefs.autoPercentOn && g_prefs.autoIntervalOn)
        return Format(T(L"%d%%를 넘거나 %d분마다 자동 정리", L"Auto over %d%% or every %d min"), g_prefs.autoPercent,
                      g_prefs.autoMinutes);
    if (g_prefs.autoPercentOn)
        return Format(T(L"%d%%를 넘으면 자동 정리", L"Auto cleanup over %d%%"), g_prefs.autoPercent);
    if (g_prefs.autoIntervalOn)
        return Format(T(L"%d분마다 자동 정리", L"Auto cleanup every %d min"), g_prefs.autoMinutes);
    return {};
}

std::wstring UsageLine() {
    return Format(L"%s / %s GB", Gb(g_mem.used).c_str(), Gb(g_mem.total).c_str());
}

std::wstring CommitAmount() {
    return Format(L"%s / %s GB", Gb(g_mem.commit).c_str(), Gb(g_mem.commitLimit).c_str());
}

PCWSTR CommitLabel() {
    return T(L"커밋", L"Committed");
}

PCWSTR CacheLabel() {
    return T(L"시스템 캐시", L"System cache");
}

std::wstring DetailsTip() {
    return std::wstring(T(L"커밋 (페이지 파일 포함)", L"Committed (incl. page file)")) + L" " + CommitAmount() + L"\n" +
           CacheLabel() + L" " + Bytes(g_mem.cache);
}

void InstallHelper(bool remove) {
    if (g_helperBusy.exchange(true)) return;
    bool started = Worker([remove] {
        RunElevated(remove ? L"--uninstall" : L"--install");
        g_helper = HelperState::kUnknown;
        CheckHelper();
        g_helperBusy = false;
        g_thread.Post([] {
            if (g_panel) ShowPage(g_panel->page);
        });
    });
    if (!started) g_helperBusy = false;
}

// ---- the clean page ---------------------------------------------------------------

// The CPU's use shows while the pointer is on the memory figure, or the keyboard is.
void ShowCpu(bool shown) {
    if (!g_panel || g_panel->cpuShown == shown) return;
    g_panel->cpuShown = shown;
    RefreshClean();
}

// The size of the system cache shows while the pointer is on the commit, in the place of its gauge.
void ShowCache(bool shown) {
    if (!g_panel || !g_panel->cacheLine) return;
    auto& p = *g_panel;
    p.cacheLine.Visibility(Shown(shown));
    p.commitMeter.bar.root.Opacity(shown ? 0 : 1);  // which keeps its height
}

// Keyboard focus and hover each reveal the additional reading, even if the other one leaves.
wuxc::ContentControl FigureStop(const bloom::Look& look, const wuxc::Panel& content, bool cache) {
    content.Background(ui::Brush(0));
    wuxc::ContentControl stop;
    stop.HorizontalAlignment(wux::HorizontalAlignment::Stretch);
    stop.HorizontalContentAlignment(wux::HorizontalAlignment::Stretch);
    stop.IsTabStop(true);
    ui::FocusRing(stop, look, look.corner.row, 4);
    stop.Content(content);
    auto weak = winrt::make_weak(stop);
    auto hover = std::make_shared<bool>(false);
    auto update = [weak, cache, hover] {
        auto control = weak.get();
        if (!control || !g_panel || control != (cache ? g_panel->details : g_panel->figure)) return;
        bool show = *hover || control.FocusState() == wux::FocusState::Keyboard;
        if (cache)
            ShowCache(show);
        else
            ShowCpu(show);
    };
    ui::OnHover(
        g_keep, stop,
        [hover, update] {
            *hover = true;
            update();
        },
        [hover, update] {
            *hover = false;
            update();
        });
    ui::Keep(g_keep, stop.GotFocus(winrt::auto_revoke, [update](auto&&, auto&&) { update(); }));
    ui::Keep(g_keep, stop.LostFocus(winrt::auto_revoke, [update](auto&&, auto&&) { update(); }));
    ui::Keep(g_keep, stop.KeyDown(winrt::auto_revoke, [cache](auto&&, wux::Input::KeyRoutedEventArgs const& args) {
        using winrt::Windows::System::VirtualKey;
        if (!g_panel || (args.Key() != VirtualKey::Space && args.Key() != VirtualKey::Enter)) return;
        args.Handled(true);
        if (cache && g_panel->cacheLine)
            ShowCache(g_panel->cacheLine.Visibility() != wux::Visibility::Visible);
        else if (!cache)
            ShowCpu(!g_panel->cpuShown);
    }));
    return stop;
}

// Reserve the cache line even while the common level occupies its place.
wuxc::ContentControl AddCommit(const bloom::Look& look, const bloom::Tones& tones) {
    auto& p = *g_panel;
    auto line = [&](PCWSTR label, wuxc::TextBlock& amount) {
        auto row = ui::Columns({-1, 0}, 8);
        row.Children().Append(ui::Text(label, look.type.note));
        amount = ui::Text(L"", look.type.amount);
        wux::Documents::Typography::SetNumeralAlignment(amount, wux::FontNumeralAlignment::Tabular);
        row.Children().Append(ui::InColumn(amount, 1));
        return row;
    };
    auto commit = line(CommitLabel(), p.commit);
    commit.Measure({INFINITY, INFINITY});
    double height = std::max<double>(18, std::ceil(commit.DesiredSize().Height));
    p.commitMeter = ui::MakeMeter(look, tones.accent, commit, height);
    p.cacheLine = line(CacheLabel(), p.cache);
    p.cacheLine.Height(height);
    p.cacheLine.Margin({0, height, 0, 0});
    auto root = p.commitMeter.root;
    root.MinHeight(2 * height);
    root.Children().Append(p.cacheLine);
    ShowCache(false);
    return FigureStop(look, root, true);
}

// The percent, at its right end what that is in GB, its gauge, and under it the commit.
wux::FrameworkElement AddFigure(const bloom::Look& look, const bloom::Tones& tones) {
    auto& p = *g_panel;
    const auto& type = look.type.figure;
    auto& w = p.words;
    w.number = ui::Figure(std::to_wstring(g_percent), type);
    w.number.Measure({INFINITY, INFINITY});
    double line = std::max<double>(type.size, std::ceil(w.number.DesiredSize().Height));
    w.unit = ui::Unit(L"%", look.type.unit, line);
    w.cpu = ui::Unit(L"", look.type.aside, line);
    w.alert = ui::Glyph(kGlyphWarn, look.size.icon, look.danger.mark);
    p.usage = ui::Unit(L"", look.type.aside, line);
    auto left = ui::HStack(2);
    left.Height(line);
    left.VerticalAlignment(wux::VerticalAlignment::Center);
    left.Children().Append(w.number);
    left.Children().Append(w.unit);
    auto right = ui::Columns({0, 0}, 8);
    right.Height(line);
    right.Children().Append(w.alert);
    right.Children().Append(w.cpu);
    right.Children().Append(ui::InColumn(p.usage, 1));
    for (auto& value : {w.cpu, p.usage})
        wux::Documents::Typography::SetNumeralAlignment(value, wux::FontNumeralAlignment::Tabular);
    // A long capacity and the CPU reading share the room left by the main percentage.
    wuxc::Viewbox fit;
    fit.StretchDirection(wuxc::StretchDirection::DownOnly);
    fit.HorizontalAlignment(wux::HorizontalAlignment::Right);
    fit.VerticalAlignment(wux::VerticalAlignment::Center);
    fit.Child(right);
    auto row = ui::Columns({0, -1}, 8);
    row.Children().Append(left);
    row.Children().Append(ui::InColumn(fit, 1));
    p.meter = ui::MakeMeter(look, tones.accent, row, std::max<double>(look.size.figureRow, line));
    p.figure = FigureStop(look, p.meter.root, false);
    p.details = AddCommit(look, tones);
    auto both = ui::VStack(look.size.apart);
    both.Children().Append(p.figure);
    both.Children().Append(p.details);
    return both;
}

// Without the helper only part is cleaned: said over the button, with the way to get the rest.
void AddNotice(const wuxc::StackPanel& page, const bloom::Look& look, const bloom::Tones& tones) {
    auto& p = *g_panel;
    auto note = ui::MakePlate({.fill = bloom::Flat(look.raised)}, look.corner.card, -60, -40);
    auto row = ui::Columns({0, -1, 0}, 9);
    row.Margin({12, 12, 12, 12});
    row.Children().Append(ui::Glyph(kGlyphShield, look.size.icon, look.warn.mark));
    p.noticeText = ui::Wrapped(L"", look.type.note.size, look.dim);
    row.Children().Append(ui::InColumn(p.noticeText, 1));
    auto install = ui::MakeButton(
        g_keep, look, tones, ui::Kind::kPlain, L"", T(L"설치", L"Install"), [] { InstallHelper(false); },
        look.size.button);
    install.root.VerticalAlignment(wux::VerticalAlignment::Center);
    row.Children().Append(ui::InColumn(install.root, 2));
    note.root.Children().Append(row);
    note.root.Margin({0, 0, 0, 12});
    p.notice = note.root;
    page.Children().Append(note.root);
}

wux::FrameworkElement BuildClean(const bloom::Look& look, const bloom::Tones& tones) {
    auto& p = *g_panel;
    auto above = AddFigure(look, tones);
    ui::SetTip(look, p.details, DetailsTip());
    p.detailsTip = wuxc::ToolTipService::GetToolTip(p.details).as<wuxc::ToolTip>().Content().as<wuxc::TextBlock>();

    const ui::Kind kind = look.calm ? ui::Kind::kPlain : ui::Kind::kMain;
    auto below = ui::VStack(0);
    AddNotice(below, look, tones);
    p.cleanButton = ui::MakeButton(
        g_keep, look, tones, kind, L"", T(L"지금 정리", L"Clean Now"),
        [] {
            if (g_cleaning) return;
            StartClean(g_prefs.areas);
            RefreshClean();
        },
        look.size.main);
    below.Children().Append(p.cleanButton.root);
    p.last = ui::Text(L"", look.type.note);
    p.last.HorizontalAlignment(wux::HorizontalAlignment::Center);
    p.last.Margin({0, look.size.apart, 0, 0});
    below.Children().Append(p.last);
    p.autoLine = ui::Wrapped(L"", look.type.note);
    p.autoLine.TextAlignment(wux::TextAlignment::Center);
    p.autoLine.Margin({0, 3, 0, 0});
    below.Children().Append(p.autoLine);
    return ui::Groups(look, {{.content = above}, {.content = below, .flush = true}});
}

// The memory figure as g_mem, g_percent and g_cpu have it. `move`: come there from what was
// shown, after a cleaning.
void RefreshFigure(bool move) {
    auto& p = *g_panel;
    const bloom::Look& look = *p.look;
    auto& w = p.words;
    bool alert = g_percent >= kDangerPercent;
    w.number.Text(std::to_wstring(g_percent));
    w.cpu.Text(Format(L"CPU %d%%", g_cpu));
    w.cpu.Visibility(Shown(p.cpuShown));
    w.alert.Visibility(Shown(alert && !p.cpuShown));
    if (p.alert != alert) {
        p.alert = alert;
        w.number.Foreground(ui::Brush(alert ? look.danger.word : look.type.figure.ink));
        ui::Weigh(w.number, alert ? 600 : look.type.figure.weight);
        p.meter.bar.Paint(alert ? look.danger.mark : p.tones->accent);
    }
    double from = std::exchange(p.share, g_mem.percent / 100);
    if (move && from >= 0)
        p.meter.bar.Move(from, p.share);
    else
        p.meter.bar.Set(p.share);
}

void RefreshClean(bool move) {
    if (!g_panel || !g_panel->words.number) return;
    auto& p = *g_panel;
    RefreshFigure(move);
    auto say = [](const wuxc::TextBlock& text, const std::wstring& words) {
        if (words != text.Text()) text.Text(words);
    };
    auto usage = UsageLine();
    bool usedChanged = usage != p.usage.Text();
    if (usedChanged) p.usage.Text(usage);
    say(p.commit, CommitAmount());
    say(p.cache, Bytes(g_mem.cache));
    p.commitMeter.bar.Set(g_mem.commitLimit ? double(g_mem.commit) / double(g_mem.commitLimit) : 0);
    using wux::Automation::AutomationProperties;
    std::wstring info = DetailsTip();
    if (info != p.detailsTip.Text() || p.figureName.empty()) {
        say(p.detailsTip, info);
        AutomationProperties::SetName(p.details, std::wstring(CommitLabel()) + L" " + CommitAmount());
        AutomationProperties::SetHelpText(p.details, info);
    }
    std::wstring name = Format(T(L"메모리 %d%%, CPU %d%%", L"Memory %d%%, CPU %d%%"), g_percent, g_cpu);
    if (usedChanged || name != p.figureName) {
        AutomationProperties::SetName(p.figure, p.figureName = name);
        AutomationProperties::SetHelpText(p.figure, usage + L", " + std::wstring(p.words.cpu.Text()));
    }

    bool old = g_helper == HelperState::kOld;
    p.notice.Visibility(Shown(old || g_helper == HelperState::kMissing));
    auto note = ui::Unbroken(old ? T(L"도우미를 다시 설치해야 합니다", L"Helper needs reinstalling")
                                 : T(L"도우미가 없어 일부만 비웁니다", L"Helper missing, only part is freed"));
    if (note != p.noticeText.Text()) {
        p.noticeText.Text(note);
        ui::SetTip(
            *p.look, p.notice,
            old ? T(L"관리자 도우미를 다시 설치해야 합니다.", L"The administrator helper needs to be reinstalled.")
                : T(L"관리자 도우미가 없어 내 프로그램의 작업 집합만 비웁니다.",
                    L"Without the administrator helper, only working sets of your own apps are cleaned."));
    }
    bool cleaning = g_cleaning;
    PCWSTR action = cleaning ? T(L"정리 중", L"Cleaning") : T(L"지금 정리", L"Clean Now");
    if (p.cleanButton.root.IsEnabled() == cleaning) {
        say(p.cleanButton.label, action);
        AutomationProperties::SetName(p.cleanButton.root, action);
        p.cleanButton.root.IsEnabled(!cleaning);
        p.cleanButton.root.Opacity(cleaning ? 0.6 : 1.0);
    }
    say(p.last, LastLine());
    std::wstring automatic = AutoLine();
    say(p.autoLine, ui::Unbroken(automatic));
    p.autoLine.Visibility(Shown(!automatic.empty()));
}

// ---- programs page ---------------------------------------------------------------

constexpr double kColMem = 64, kColGap = 8, kRowPad = 8;
constexpr double kHotCpu = 30;  // a program at this many percent stands out

void PaintRow(Row& r);

// A row's handlers can outlive it for a moment (LetGo), so they look their row up by key when
// they run.
Row* FindRow(const std::wstring& key) {
    if (!g_panel) return nullptr;
    auto it = g_panel->rows.find(key);
    return it == g_panel->rows.end() ? nullptr : it->second.get();
}

// The End key keeps its place in the tab order even while the pointer is elsewhere.
void AddKill(Row& r) {
    r.handlers.plain = g_keep.plain;
    r.kill =
        ui::IconButton(r.handlers, *g_panel->look, *g_panel->tones, kGlyphClose, T(L"끝내기", L"End"), [key = r.key] {
            if (Row* row = FindRow(key); row && !row->locked && !row->busy && !row->targets.empty()) {
                bool keyboard = row->kill.root.FocusState() == wux::FocusState::Keyboard;
                row->asked = row->targets;
                PaintRow(*row);
                if (keyboard) row->cancel.Focus(wux::FocusState::Keyboard);
            }
        });
    r.kill.root.VerticalAlignment(wux::VerticalAlignment::Center);
    r.line.Children().Append(ui::InColumn(r.kill.root, 2));
    auto focus = [key = r.key](bool on) {
        if (Row* row = FindRow(key)) {
            row->focused = on;
            PaintRow(*row);
        }
    };
    ui::Keep(r.handlers, r.kill.root.GotFocus(winrt::auto_revoke, [focus](auto&&, auto&&) { focus(true); }));
    ui::Keep(r.handlers, r.kill.root.LostFocus(winrt::auto_revoke, [focus](auto&&, auto&&) { focus(false); }));
}

// Ending cannot be undone: it stands by itself on the left in red words, and Cancel, which is safe, is the bright one.
void AddQuestion(Row& r) {
    const bloom::Look& look = *g_panel->look;
    const bloom::Tones& tones = *g_panel->tones;
    r.ask = ui::MakePlate({.fill = bloom::Flat(look.leadPane)}, look.corner.card, -90, -44).root;
    r.ask.Margin({kRowPad, 3, kRowPad, 5});
    auto stack = ui::VStack(look.size.room);
    stack.Margin({look.size.room, look.size.room, look.size.room, look.size.room});
    auto question = ui::Columns({0, -1}, 8);
    r.askTile = MakeTile(look, 24, r.name);
    r.askTile.root.VerticalAlignment(wux::VerticalAlignment::Top);
    if (auto icon = r.tile.image.Source()) ShowIcon(r.askTile, icon);
    question.Children().Append(r.askTile.root);
    auto words = ui::VStack(2);
    r.askText = ui::Wrapped(L"", look.type.name);
    ui::Weigh(r.askText, look.type.name.weight);
    r.askText.LineHeight(19);
    words.Children().Append(r.askText);
    words.Children().Append(
        ui::Wrapped(T(L"창을 먼저 닫고, 3초 뒤에도 남은 것만 끝냅니다. 저장을 묻는 창이 뜨면 두고 알려 드립니다.",
                      L"Tries closing windows first and force-ends only what remains after 3 seconds. If a "
                      L"save prompt appears, it is left open and you will be notified."),
                    look.type.note));
    question.Children().Append(ui::InColumn(words, 1));
    stack.Children().Append(question);
    auto buttons = ui::Columns({0, -1, 0}, 8);
    auto no = ui::MakeButton(
        r.handlers, look, tones, ui::Kind::kMain, L"", T(L"취소", L"Cancel"),
        [key = r.key] {
            if (Row* row = FindRow(key)) {
                bool keyboard = row->cancel.FocusState() == wux::FocusState::Keyboard;
                row->asked.clear();
                PaintRow(*row);
                if (keyboard) row->kill.root.Focus(wux::FocusState::Keyboard);
            }
        },
        look.size.button);
    auto yes = ui::MakeButton(
        r.handlers, look, tones, ui::Kind::kDanger, L"", T(L"끝내기", L"End"),
        [key = r.key] {
            Row* row = FindRow(key);
            if (!row || row->asked.empty()) return;
            auto asked = std::exchange(row->asked, {});
            row->busy = StartKill(key, row->name, std::move(asked), g_panel->taskbar);
            PaintRow(*row);
        },
        look.size.button);
    r.cancel = no.root;
    r.confirm = yes.root;
    r.yesText = yes.label;
    buttons.Children().Append(yes.root);
    buttons.Children().Append(ui::InColumn(no.root, 2));
    stack.Children().Append(buttons);
    r.ask.Children().Append(stack);
}

void PaintRow(Row& r) {
    const bloom::Look& look = *g_panel->look;
    bool sortCpu = g_panel->ByCpu();
    bool hot = r.cpu >= kHotCpu;
    // The list is gone through every tick, and most rows read the same as the tick before.
    RowLook now{r.name,
                r.cpu < 0    ? L"—"
                : r.cpu < 10 ? Format(L"%.1f%%", r.cpu)
                             : Format(L"%.0f%%", r.cpu),
                Bytes(r.mem),
                r.targets.size(),
                r.asked.size(),
                sortCpu,
                hot,
                r.hover,
                r.focused,
                r.locked,
                r.busy,
                r.hung,
                r.admin};
    if (r.painted && *r.painted == now) return;
    bool asking = !r.asked.empty();
    if (asking && !r.ask) AddQuestion(r);
    bool active = r.hover || r.focused;
    r.line.Background(ui::Brush(active && !r.locked ? look.plane1 : 0));
    r.line.Opacity(r.locked ? 0.55 : r.busy ? 0.6 : 1.0);
    r.kill.root.Visibility(Shown(!r.locked && !r.busy));
    r.kill.root.Opacity(active ? 1 : 0);
    r.lock.Visibility(Shown(r.locked));
    r.badges.Children().Clear();
    auto badge = [&](const std::wstring& text, bool warn) {
        uint32_t ink = warn ? look.warn.word : look.dim;
        auto row = ui::HStack(4);
        if (warn) row.Children().Append(ui::Glyph(kGlyphWarn, 11, ink));
        row.Children().Append(ui::Text(text, 12, ink));
        auto b = ui::Box(bloom::Corner(look, 18), look.plane1);
        b.Height(18);
        b.Padding({7, 0, 7, 0});
        b.Child(row);
        r.badges.Children().Append(b);
    };
    if (r.targets.size() > 1) badge(Format(T(L"%d개", L"%d"), int(r.targets.size())), false);
    if (r.hung) badge(T(L"응답 없음", L"Not responding"), true);
    if (r.admin) r.badges.Children().Append(ui::Glyph(kGlyphShield, 12, look.faint));
    if (!r.painted || r.painted->name != r.name) {
        r.title.Text(r.name);
        ui::SetTip(look, r.title, r.name);
        wux::Automation::AutomationProperties::SetName(r.kill.root, std::wstring(T(L"끝내기", L"End")) + L" " + r.name);
    }
    r.cpuText.Text(L"CPU " + now.cpuText);
    r.cpuText.Foreground(ui::Brush(hot ? look.warn.word : sortCpu ? look.text : look.dim));
    ui::Weigh(r.cpuText, hot ? 600 : 400);
    r.memText.Text(now.memText);
    r.memText.Foreground(ui::Brush(sortCpu ? look.dim : look.text));
    if (asking) {
        bool several = r.asked.size() > 1;
        auto title = several ? Format(T(L"%s %d개를 끝낼까요?", L"End %s (%d)?"), r.name.c_str(), int(r.asked.size()))
                             : Format(T(L"%s를 끝낼까요?", L"End %s?"), r.name.c_str());
        r.askText.Text(ui::Unbroken(title));
        r.yesText.Text(several ? T(L"모두 끝내기", L"End all") : T(L"끝내기", L"End"));
        wux::Automation::AutomationProperties::SetName(r.confirm, r.yesText.Text());
        wux::Automation::AutomationProperties::SetHelpText(r.cancel, title);
        wux::Automation::AutomationProperties::SetHelpText(r.confirm, title);
    }
    bool swap = !r.painted || asking != (r.painted->asked > 0);
    r.painted = std::move(now);
    // Detaching the previous line may itself raise LostFocus.
    if (swap) r.root.Child(asking ? r.ask : r.line);
}

std::unique_ptr<Row> BuildRow(const std::wstring& key, const std::wstring& name) {
    const bloom::Look& look = *g_panel->look;
    auto r = std::make_unique<Row>();
    r->key = key;
    r->name = name;
    r->root = wuxc::Border();

    r->line = ui::Columns({look.size.seat, -1, look.size.iconButton, kColMem}, kColGap);
    r->line.Height(look.size.rowTwo);
    r->line.Padding({kRowPad, 0, kRowPad, 0});
    r->line.CornerRadius(ui::Round(look.corner.row));
    r->tile = MakeTile(look, look.size.seat, name);
    r->line.Children().Append(r->tile.root);

    auto middle = ui::VStack(1);
    middle.VerticalAlignment(wux::VerticalAlignment::Center);
    // The badges stand right after the name, which gives way to them.
    auto nameLine = ui::Columns({-1, 0}, 0);
    nameLine.HorizontalAlignment(wux::HorizontalAlignment::Left);
    r->title = ui::Text(name, look.type.row);
    r->badges = ui::HStack(4);
    r->badges.Margin({6, 0, 0, 0});
    nameLine.Children().Append(r->title);
    nameLine.Children().Append(ui::InColumn(r->badges, 1));
    middle.Children().Append(nameLine);
    r->cpuText = ui::Text(L"", look.type.note);
    middle.Children().Append(r->cpuText);
    r->line.Children().Append(ui::InColumn(middle, 1));
    r->memText = ui::Text(L"", look.type.name.size, look.text);
    r->memText.HorizontalAlignment(wux::HorizontalAlignment::Right);
    wux::Documents::Typography::SetNumeralAlignment(r->memText, wux::FontNumeralAlignment::Tabular);
    r->line.Children().Append(ui::InColumn(r->memText, 3));
    r->lock = ui::Glyph(kGlyphLock, 12, look.faint);
    r->line.Children().Append(ui::InColumn(r->lock, 2));
    AddKill(*r);
    auto hover = [key](bool on) {
        if (Row* row = FindRow(key)) {
            row->hover = on;
            PaintRow(*row);
        }
    };
    ui::OnHover(r->handlers, r->line, [hover] { hover(true); }, [hover] { hover(false); });

    return r;
}

// A page of a search and the list under it, which has the region down to the panel's foot, `room` over and under it.
wux::FrameworkElement UnderSearch(const bloom::Look& look,
                                  const wux::FrameworkElement& search,
                                  const wux::FrameworkElement& list,
                                  double room) {
    auto region = ui::Region(look, list, room, true);
    region.Margin({-ui::Reach(look), look.size.apart, -ui::Reach(look), 0});
    wuxc::Grid page;
    page.Margin({0, look.size.underHead, 0, 0});
    SetRows(page, {search, region}, 1);
    return page;
}

wux::FrameworkElement BuildPrograms(const bloom::Look& look, const bloom::Tones& tones) {
    auto& p = *g_panel;
    auto tools = ui::Columns({-1, 0}, 8);
    tools.Children().Append(SearchField(look, tones, look.size.main, p.filter, [](const std::wstring& text) {
        if (!g_panel) return;
        g_panel->filter = text;
        RefreshPrograms();
    }));
    auto sort =
        ui::MakeSegment(g_keep, look, {T(L"메모리순", L"By memory"), T(L"CPU순", L"By CPU")}, g_panel->ByCpu() ? 1 : 0,
                        [](int i) {
                            g_panel->cpuView = false;
                            g_prefs.sortCpu = i == 1;
                            SavePrefs();
                            RefreshPrograms();
                        },
                        {.pad = 8});
    g_keep.push_back(sort.s);
    sort.root.VerticalAlignment(wux::VerticalAlignment::Center);
    tools.Children().Append(ui::InColumn(sort.root, 1));

    auto cols = ui::Columns({-1, kColMem}, kColGap);  // over the rows' columns
    cols.Margin({look.size.seat + kColGap, 0, 0, 4});
    auto head = [&](const std::wstring& name, int column) {
        auto text = ui::Text(name, look.type.note);
        if (column) text.HorizontalAlignment(wux::HorizontalAlignment::Right);
        cols.Children().Append(ui::InColumn(text, column));
        return text;
    };
    head(T(L"프로그램", L"Programs"), 0);
    p.colMem = head(T(L"메모리", L"Memory"), 1);

    p.list = ui::VStack(1);
    p.none = ui::Text(T(L"찾는 프로그램이 없습니다", L"No matching programs found"), look.type.row.size, look.faint);
    p.none.HorizontalAlignment(wux::HorizontalAlignment::Center);
    p.none.Visibility(wux::Visibility::Collapsed);
    wuxc::Grid lists;
    lists.Margin({-kRowPad, 0, -kRowPad, 0});
    lists.Children().Append(WithMarker(look, ui::Scrolled(p.list, INFINITY)));
    lists.Children().Append(p.none);

    p.toastBox = ui::MakePlate(look.card, look.corner.note, -60, -36).root;
    p.toastBox.Margin({0, 8, 0, 2});
    auto toastRow = ui::Columns({0, -1}, 10);
    toastRow.Margin({12, 9, 12, 9});
    p.toastMark = ui::Glyph(L"", 13, 0);
    toastRow.Children().Append(p.toastMark);
    p.toast = ui::Wrapped(L"", look.type.note.size, look.text);
    toastRow.Children().Append(ui::InColumn(p.toast, 1));
    p.toastBox.Children().Append(toastRow);

    wuxc::Border footLine;
    footLine.BorderThickness({0, 1, 0, 0});
    footLine.BorderBrush(ui::Brush(look.line));
    footLine.Padding({0, 10, 0, 0});
    footLine.Margin({0, 8, 0, 0});
    p.foot = ui::Text(L"", look.type.note);
    footLine.Child(p.foot);

    wuxc::Grid programs;
    SetRows(programs, {cols, lists, p.toastBox, footLine}, 1);
    return UnderSearch(look, tools, programs, 10);
}

// Worker: icon pixels and the file's description for one program.
using Pixels = std::vector<uint32_t>;

bool IconPixels(const std::wstring& path, int size, Pixels* pixels) {
    winrt::com_ptr<IShellItem> item;
    winrt::com_ptr<IShellItemImageFactory> factory;
    HBITMAP bitmap = nullptr;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(item.put()))) ||
        FAILED(item->QueryInterface(IID_PPV_ARGS(factory.put()))) ||
        FAILED(factory->GetImage({size, size}, SIIGBF_ICONONLY, &bitmap)))
        return false;
    BITMAPINFO info{{sizeof(BITMAPINFOHEADER), size, -size, 1, 32, BI_RGB}};
    pixels->assign(size * size, 0);
    HDC dc = GetDC(nullptr);
    bool ok = GetDIBits(dc, bitmap, 0, size, pixels->data(), &info, DIB_RGB_COLORS) == size;
    ReleaseDC(nullptr, dc);
    DeleteObject(bitmap);
    if (!ok) return false;
    if (std::none_of(pixels->begin(), pixels->end(), [](uint32_t p) { return p >> 24; })) {
        for (uint32_t& p : *pixels) p |= 0xFF000000;
    } else {
        // Straight alpha drawn as premultiplied leaves a light fringe.
        auto straight = [](uint32_t p) {
            uint32_t a = p >> 24;
            return ((p >> 16) & 255) > a || ((p >> 8) & 255) > a || (p & 255) > a;
        };
        if (std::any_of(pixels->begin(), pixels->end(), straight))
            for (uint32_t& p : *pixels) {
                uint32_t a = p >> 24, out = a << 24;
                for (int s = 0; s < 24; s += 8) out |= (((p >> s) & 255) * a + 127) / 255 << s;
                p = out;
            }
    }
    return true;
}

std::wstring Description(const std::wstring& path) {
    DWORD ignored = 0, size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (!size || size > 1024 * 1024) return {};
    std::vector<BYTE> data(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data())) return {};
    struct Lang {
        WORD language, codepage;
    }* langs = nullptr;
    UINT bytes = 0;
    if (!VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", (void**)&langs, &bytes) || bytes < sizeof(Lang))
        return {};
    wchar_t* text = nullptr;
    UINT chars = 0;
    std::wstring key = Format(L"\\StringFileInfo\\%04x%04x\\FileDescription", langs[0].language, langs[0].codepage);
    if (!VerQueryValueW(data.data(), key.c_str(), (void**)&text, &chars) || !chars) return {};
    std::wstring out(text, wcsnlen(text, chars));
    while (!out.empty() && out.back() == L' ') out.pop_back();
    return out.size() <= 40 ? out : std::wstring();
}

wuxm::ImageSource ToBitmap(const Pixels& pixels, int size) {
    wuxm::Imaging::WriteableBitmap bitmap(size, size);
    auto buffer = bitmap.PixelBuffer();
    winrt::com_ptr<::Windows::Storage::Streams::IBufferByteAccess> access;
    BYTE* bytes = nullptr;
    if (buffer.Capacity() < pixels.size() * 4 ||
        FAILED(reinterpret_cast<::IUnknown*>(winrt::get_abi(buffer))
                   ->QueryInterface(winrt::guid_of<::Windows::Storage::Streams::IBufferByteAccess>(), access.put_void())) ||
        FAILED(access->Buffer(&bytes)))
        return nullptr;
    memcpy(bytes, pixels.data(), pixels.size() * 4);
    buffer.Length(uint32_t(pixels.size() * 4));
    bitmap.Invalidate();
    return bitmap;
}

// The listed programs' icons and descriptions are read by one worker thread, one after
// the other in the order asked for (the list's, from the top), not by a thread for each
// row. The worker starts with the first request and ends once nothing waits; the unload
// waits for it as for any worker.
struct IconJob {
    std::wstring key, path;
    uint64_t generation;
};
uint64_t g_iconGeneration;  // taskbar thread: a new list may already have a row with the same key
std::mutex g_iconLock;
std::deque<IconJob> g_iconJobs;  // under g_iconLock
bool g_iconWorker = false;       // a worker is reading them; under g_iconLock

void IconWorker() try {
    for (;;) {
        IconJob job;
        {
            std::lock_guard lock(g_iconLock);
            if (g_iconJobs.empty() || g_unloading) {
                g_iconWorker = false;
                return;
            }
            job = std::move(g_iconJobs.front());
            g_iconJobs.pop_front();
        }
        constexpr int kSize = 32;
        Pixels pixels;
        bool icon = IconPixels(job.path, kSize, &pixels);
        std::wstring name = Description(job.path);
        g_thread.Post([key = std::move(job.key), pixels = std::move(pixels), icon, name, generation = job.generation] {
            if (!g_panel || generation != g_iconGeneration) return;
            if (!name.empty()) g_panel->known[key] = name;
            auto it = g_panel->rows.find(key);
            if (it == g_panel->rows.end()) return;
            Row& r = *it->second;
            if (!name.empty()) r.name = name;
            if (icon)
                if (auto source = ToBitmap(pixels, kSize)) {
                    ShowIcon(r.tile, source);
                    if (r.askTile.root) ShowIcon(r.askTile, source);
                }
            PaintRow(r);
        });
    }
} catch (...) {
    std::lock_guard lock(g_iconLock);
    g_iconWorker = false;
    throw;
}

// The window closed, or its list is built anew: what still waits is not read. The worker
// finishes the one it is at and ends.
void DropIconJobs() {
    g_iconGeneration++;
    std::lock_guard lock(g_iconLock);
    g_iconJobs.clear();
}

void LoadIcon(Row& r) {
    if (r.iconAsked || r.path.empty()) return;
    bool start = false;
    {
        std::lock_guard lock(g_iconLock);
        g_iconJobs.push_back({r.key, r.path, g_iconGeneration});
        r.iconAsked = true;
        start = !std::exchange(g_iconWorker, true);
    }
    if (start && !Worker(IconWorker)) {
        std::lock_guard lock(g_iconLock);
        g_iconWorker = false;
        g_iconJobs.pop_back();
        r.iconAsked = false;
    }
}

// What runs now, for the programs page. `tick`: the timer's refresh or a page just built, which
// measure the CPU anew. The others (a letter typed in the search field, the sort, a program
// ended) show the last tick's figures: measured over the moment since it, they would jump
// between 0 and much more.
Reading ReadPrograms(bool tick) {
    auto& p = *g_panel;
    auto procs = Snapshot(p.buffer);
    uint64_t now = NowFiletime();
    double elapsed = p.lastCpuAt ? double(now - p.lastCpuAt) : 0;
    static double cores = std::max<DWORD>(1, GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    std::unordered_map<DWORD, std::pair<uint64_t, uint64_t>> nowCpu;
    std::unordered_set<DWORD> hung;
    EnumWindows(
        [](HWND hwnd, LPARAM param) -> BOOL {
            if (IsWindowVisible(hwnd) && !GetWindow(hwnd, GW_OWNER) && IsHungAppWindow(hwnd)) {
                DWORD pid = 0;
                GetWindowThreadProcessId(hwnd, &pid);
                ((std::unordered_set<DWORD>*)param)->insert(pid);
            }
            return TRUE;
        },
        (LPARAM)&hung);

    Reading reading;
    reading.processes = procs.size();
    for (auto& proc : procs) {
        auto [it, fresh] = p.seen.try_emplace(proc.pid);
        auto& [created, admin, path] = it->second;
        if (fresh || created != proc.created) it->second = {proc.created, NeedsAdmin(proc.pid), ProcessPath(proc.pid)};
        auto& g = reading.programs[ProgramKey(path, proc.name)];
        g.file = proc.name;
        g.path = path;
        g.targets.push_back({proc.pid, proc.created, proc.privateWs});
        g.mem += proc.privateWs;
        if (tick) {
            nowCpu[proc.pid] = {proc.created, proc.cpu};
            auto last = p.lastCpu.find(proc.pid);
            if (elapsed > 0 && last != p.lastCpu.end() && last->second.first == proc.created)
                g.cpu += 100.0 * double(proc.cpu - last->second.second) / (elapsed * cores);
            else if (!(elapsed > 0 && last == p.lastCpu.end()))  // a new process shows its share next time
                g.cpuKnown = false;
        }
        g.hung |= hung.contains(proc.pid);
        g.admin |= admin;
    }
    if (tick) {
        if (p.seen.size() != nowCpu.size())
            std::erase_if(p.seen, [&](const auto& entry) { return !nowCpu.contains(entry.first); });
        p.lastCpu = std::move(nowCpu);
        p.lastCpuAt = now;
        p.tickCpu.clear();
        for (auto& [key, g] : reading.programs) p.tickCpu[key] = elapsed > 0 && g.cpuKnown ? g.cpu : -1;
    }
    return reading;
}

// Keeps an open question to the processes it was asked about, as `r.targets` now has them: the
// ones that ended drop out of it, and with the last of them it closes. One that started since
// is another program, whatever its file is called.
void KeepAsked(Row& r) {
    std::vector<KillTarget> still;
    for (auto& t : r.targets)
        if (std::ranges::any_of(r.asked, [&](auto& a) { return a.pid == t.pid && a.created == t.created; }))
            still.push_back(t);
    r.asked = std::move(still);
}

// The list as `reading` has it, which it takes the processes from.
void DrawPrograms(Reading& reading) {
    auto& p = *g_panel;
    const bloom::Look& look = *p.look;

    // The programs the filter lets through, with what they are sorted by, in the reading's
    // order (by key). No row is made yet: only the ones the list has room for get one.
    struct Item {
        const std::wstring* key;
        Program* program;
        std::wstring name;
        uint64_t mem;
        double cpu;
        size_t index;  // its place in the reading's order, which equal ones keep
    };
    std::vector<Item> items;
    items.reserve(reading.programs.size());
    const auto filter = Lower(p.filter);
    for (auto& [key, g] : reading.programs) {
        std::wstring name = NameOf(key, g.file);
        if (!filter.empty() && Lower(name).find(filter) == std::wstring::npos &&
            Lower(g.file).find(filter) == std::wstring::npos)
            continue;
        auto cpu = p.tickCpu.find(key);  // a program started since the last tick shows "—" until the next
        items.push_back({&key, &g, std::move(name), g.mem, cpu == p.tickCpu.end() ? -1 : cpu->second, items.size()});
    }
    // Rows of programs that ended, or that the filter no longer lets through, go. A row
    // that only fell off the end of the list stays as it is, for when it comes back.
    for (auto it = p.rows.begin(); it != p.rows.end();) {
        auto at = std::lower_bound(items.begin(), items.end(), it->first,
                                   [](const Item& item, const std::wstring& key) { return *item.key < key; });
        it = at == items.end() || *at->key != it->first ? p.rows.erase(it) : std::next(it);
    }
    // The list's part of them, in the order a stable sort of all would give.
    bool cpu = g_panel->ByCpu();
    constexpr size_t kListed = 60;
    size_t listed = std::min(items.size(), kListed);
    std::partial_sort(items.begin(), items.begin() + listed, items.end(), [cpu](const Item& a, const Item& b) {
        if (cpu && a.cpu != b.cpu) return a.cpu > b.cpu;
        if (a.mem != b.mem) return a.mem > b.mem;
        return a.index < b.index;
    });
    items.resize(listed);
    std::vector<std::wstring> order;
    order.reserve(items.size());
    for (auto& item : items) {
        const std::wstring& key = *item.key;
        auto& row = p.rows[key];
        if (!row) row = BuildRow(key, item.name);
        Row& r = *row;
        r.name = std::move(item.name);
        r.path = std::move(item.program->path);
        r.targets = std::move(item.program->targets);
        KeepAsked(r);
        r.mem = item.mem;
        r.cpu = item.cpu;
        r.locked = Protected(Lower(item.program->file));
        r.admin = item.program->admin && !r.locked;
        r.hung = item.program->hung;
        PaintRow(r);
        order.push_back(key);
    }
    if (order != p.order) {
        // A CPU tick may sort a row out from under the keyboard. Follow that exact button, never its position.
        wuxc::Button held{nullptr};
        for (auto& key : order) {
            auto& row = *p.rows[key];
            for (auto& button : {row.kill.root, row.cancel, row.confirm})
                if (button && button.FocusState() == wux::FocusState::Keyboard) held = button;
        }
        p.list.Children().Clear();
        for (auto& key : order) p.list.Children().Append(p.rows[key]->root);
        p.order = order;
        if (held) held.Focus(wux::FocusState::Keyboard);
    }
    p.none.Visibility(Shown(order.empty()));
    p.colMem.Foreground(ui::Brush(cpu ? look.faint : look.text));
    p.foot.Text(Format(T(L"실행 중 %d개, 커밋 %s / %s GB", L"%d running, committed %s / %s GB"), int(reading.processes),
                       Gb(g_mem.commit).c_str(), Gb(g_mem.commitLimit).c_str()));
    p.toastBox.Visibility(Shown(!g_toastText.empty()));
    p.toast.Text(ui::Unbroken(g_toastText));
    p.toastMark.Text(g_toastDone ? kGlyphCheck : kGlyphWarn);
    p.toastMark.Foreground(ui::Brush(g_toastDone ? look.ok.mark : look.warn.mark));
}

// See ReadPrograms for `tick`.
void RefreshPrograms(bool tick) {
    if (!g_panel || g_panel->page != Page::kPrograms || !g_panel->list) return;
    auto& p = *g_panel;
    const bool first = tick && !p.lastCpuAt;
    auto reading = ReadPrograms(tick);
    // CPU share needs two snapshots. Do not wait a full refresh interval for the first figures.
    if (first) {
        p.firstSample = g_thread.Queue().CreateTimer();
        p.firstSample.IsRepeating(false);
        p.firstSample.Interval(std::chrono::milliseconds(200));
        p.sampled = p.firstSample.Tick(winrt::auto_revoke, [](auto&& timer, auto&&) {
            if (g_panel && !g_panel->dismissing && g_panel->firstSample == timer) RefreshPrograms(true);
        });
        p.firstSample.Start();
    }
    DrawPrograms(reading);
    for (auto& key : p.order) LoadIcon(*p.rows[key]);
}

// ---- settings page and the program picker -------------------------------------------

wuxc::TextBlock Help(const bloom::Look& look, const std::wstring& words) {
    auto t = ui::Wrapped(words, look.type.note);
    t.Margin({0, 8, 0, 0});
    return t;
}

// Keep the segment in place while its preview changes between memory and CPU.
wux::FrameworkElement IconStyles(const bloom::Look& look, const wuxc::Grid& icons) {
    int on = int(g_prefs.icon);
    auto choice = ui::MakeSegment(g_keep, look, {L"", L"", L""}, on, [](int i) {
        g_prefs.icon = IconStyle(i);
        SavePrefs();
        OnShowChanged(false);
    });
    PCWSTR names[] = {T(L"선", L"Outline"), T(L"채움", L"Fill"), T(L"꽉 채움", L"Solid")};
    icons.IsHitTestVisible(false);
    for (int i = 0; i < 3; i++) ui::SetTip(look, choice.s->keys[i], names[i]);
    wuxc::Grid both;
    both.Children().Append(choice.root);
    both.Children().Append(icons);
    return both;
}

void PreviewIcons(const bloom::Look& look, const wuxc::Grid& icons, ui::Handlers& handlers) {
    handlers.clear();
    icons.Children().Clear();
    Meter sample = g_prefs.show == Show::kCpu ? Meter::kCpu : Meter::kMemory;
    double scale = std::min(1.0, (look.size.cell - 4) / (kRailTop + ui::kWidgetRail));
    for (int i = 0; i < 3; i++) {
        MeterIcon icon;
        icon.Build(sample, scale, look);
        handlers.insert(handlers.end(), icon.handlers.begin(), icon.handlers.end());
        icon.Paint(PercentOf(sample), IconStyle(i), look);
        icon.canvas.HorizontalAlignment(wux::HorizontalAlignment::Center);
        icon.canvas.VerticalAlignment(wux::VerticalAlignment::Center);
        icons.Children().Append(ui::InColumn(icon.canvas, i));
    }
}

// A key for each of `areas` (its bit and its name), in rows as wide as the page. `last` shows
// the key that comes on when the last one is turned off; the page's keys share it.
struct Area {
    unsigned bit;
    PCWSTR name;
};
void AddAreas(const wuxc::StackPanel& page,
              const bloom::Look& look,
              double width,
              double top,
              const std::shared_ptr<std::function<void(bool)>>& last,
              std::initializer_list<Area> areas) {
    constexpr double kGap = 6;
    wuxc::StackPanel row{nullptr};
    double used = 0;
    for (auto [bit, name] : areas) {
        auto change = [bit = bit, last](bool on) {
            g_prefs.areas = on ? g_prefs.areas | bit : g_prefs.areas & ~bit;
            if (!g_prefs.areas) {
                g_prefs.areas = kWorkingSets;
                (*last)(true);
            }
            SavePrefs();
        };
        auto key = AreaKey(look, name, (g_prefs.areas & bit) != 0, change);
        key.MaxWidth(width);
        key.Measure({INFINITY, INFINITY});
        double widest = key.DesiredSize().Width;
        if (!row || used + kGap + widest > width) {
            row = ui::HStack(kGap);
            row.Margin({0, page.Children().Size() ? top : 0, 0, 0});
            page.Children().Append(row);
            top = kGap;
            used = -kGap;
        }
        used += kGap + widest;
        if (bit == kWorkingSets)
            *last = [weak = winrt::make_weak(key)](bool show) {
                if (auto sets = weak.get()) sets.IsChecked(show);
            };
        row.Children().Append(key);
    }
}

wux::FrameworkElement BuildSettings(const bloom::Look& look, const bloom::Tones& tones) {
    auto icon = ui::VStack(8);
    auto icons = ui::Columns({-1, -1, -1}, 0);
    auto preview = std::make_shared<ui::Handlers>();
    PreviewIcons(look, icons, *preview);
    auto shows = ui::MakeSegment(g_keep, look, {T(L"메모리", L"Memory"), L"CPU", T(L"메모리+CPU", L"Memory + CPU")},
                                 int(g_prefs.show), [&look, icons, preview](int i) {
                                     g_prefs.show = Show(i);
                                     SavePrefs();
                                     OnShowChanged(false);
                                     PreviewIcons(look, icons, *preview);
                                 });
    icon.Children().Append(shows.root);
    icon.Children().Append(IconStyles(look, icons));

    double inner = ui::Inner(look, look.size.window);
    auto areas = ui::VStack(0);
    auto last = std::make_shared<std::function<void(bool)>>();
    AddAreas(areas, look, inner, 0, last,
             {{kWorkingSets, T(L"작업 집합", L"Working sets")},
              {kSystemFileCache, T(L"시스템 파일 캐시", L"System file cache")},
              {kLowPriorityStandby, T(L"낮은 우선순위 대기", L"Low-priority standby list")},
              {kCombine, T(L"메모리 합치기", L"Combine memory pages")},
              {kRegistryCache, T(L"레지스트리 캐시", L"Registry cache")}});
    areas.Children().Append(Help(look, T(L"잠깐 멈칫할 수 있습니다. 자동 정리에서는 빠집니다",
                                         L"May cause a brief freeze. Skipped in auto cleanup")));
    AddAreas(areas, look, inner, 8, last,
             {{kStandby, T(L"대기 목록 전체", L"Full standby list")},
              {kModified, T(L"수정된 페이지", L"Modified page list")}});

    auto number = [&](int& value, int lo, int hi, PCWSTR unit, const std::wstring& name) {
        ui::NumberSpec spec{.value = value, .lo = lo, .hi = hi, .unit = unit, .height = look.size.main};
        spec.changed = [&value](int v) {
            value = v;
            SavePrefs();
        };
        auto field = ui::MakeNumberField(g_keep, look, tones, spec);
        wux::Automation::AutomationProperties::SetName(field.box, name);
        return field.root;
    };
    auto turn = [&](bool& value, const std::wstring& name) {
        auto s = ui::Switch(g_keep, look, tones, value, [&value](bool on) {
            value = on;
            SavePrefs();
        });
        wux::Automation::AutomationProperties::SetName(s, name);
        return s;
    };
    std::wstring over = T(L"사용률이 넘으면", L"When usage exceeds"),
                 every = T(L"일정한 간격마다", L"At regular intervals");
    auto automatic = ui::Rows(
        look, {ui::OptionRow(look, nullptr, over, T(L"30초에 한 번까지", L"At most once every 30 seconds"),
                             {number(g_prefs.autoPercent, 50, 99, L"%", over), turn(g_prefs.autoPercentOn, over)}),
               ui::OptionRow(look, nullptr, every, L"",
                             {number(g_prefs.autoMinutes, 1, 1440, T(L"분", L"min"), every),
                              turn(g_prefs.autoIntervalOn, every)})});

    auto excluded = ui::VStack(0);
    if (!g_prefs.exclude.empty()) {
        std::vector<wux::FrameworkElement> rows;
        for (auto& file : g_prefs.exclude) {
            std::wstring name = NameOfAll(file);
            auto row = ui::Columns({24, -1, 0, 0}, 10);
            row.Height(look.size.row);
            row.Children().Append(MakeTile(look, 24, name).root);
            row.Children().Append(ui::InColumn(ui::Text(name, look.type.row), 1));
            row.Children().Append(ui::InColumn(ui::Text(file, look.type.note), 2));
            auto remove = ui::IconButton(g_keep, look, tones, kGlyphClose, T(L"제거", L"Remove"), [key = file] {
                std::erase(g_prefs.exclude, key);
                SavePrefs();
                ShowPage(Page::kSettings);
            });
            remove.glyph.FontSize(12);
            remove.root.VerticalAlignment(wux::VerticalAlignment::Center);
            remove.root.Margin({0, 0, -ui::PastIcon(look), 0});
            row.Children().Append(ui::InColumn(remove.root, 3));
            rows.push_back(row);
        }
        excluded.Children().Append(ui::Rows(look, rows));
    }
    auto add =
        ui::MakeButton(g_keep, look, tones, ui::Kind::kPlain, kGlyphAdd,
                       T(L"실행 중인 프로그램에서 추가", L"Add from running programs"), [] { ShowPage(Page::kPick); });
    add.glyph.FontSize(12);
    add.root.Margin({0, g_prefs.exclude.empty() ? 0.0 : 8.0, 0, 0});
    excluded.Children().Append(add.root);
    excluded.Children().Append(Help(
        look,
        T(L"예외 프로그램은 작업 집합을 비우지 않습니다. 대기 목록과 파일 캐시는 시스템 전체라 예외 없이 비웁니다.",
          L"Excluded programs keep their working sets intact. Standby lists and file caches "
          L"apply system-wide and are always cleaned.")));

    bool ready = g_helper == HelperState::kReady;
    wux::FrameworkElement lead{nullptr};
    if (ready) {
        wuxs::Ellipse lamp;
        lamp.Width(8);
        lamp.Height(8);
        lamp.Fill(ui::Brush(look.ok.mark));
        lead = lamp;
    } else {
        lead = ui::Glyph(kGlyphShield, 15, look.faint);
    }
    auto helperButton = ui::MakeButton(
        g_keep, look, tones, ui::Kind::kPlain, L"", ready ? T(L"제거", L"Remove") : T(L"설치", L"Install"),
        [ready] { InstallHelper(ready); }, 30);
    auto helper =
        ui::OptionRow(look, lead,
                      ready                           ? T(L"설치됨", L"Installed")
                      : g_helper == HelperState::kOld ? T(L"다시 설치 필요", L"Reinstall required")
                                                      : T(L"없음", L"None"),
                      ready ? T(L"정리할 때만 잠깐 실행되고 끝납니다", L"Runs briefly only during cleanup and exits")
                            : T(L"정리할 때만 잠깐 실행됩니다\n설치할 때 UAC를 한 번 묻습니다",
                                L"Runs briefly only during cleanup\nPrompts for UAC once during installation"),
                      {helperButton.root});

    return ui::Groups(look, {{.content = icon,
                              .title = T(L"작업표시줄 아이콘", L"Taskbar icon"),
                              .end = T(L"우클릭으로 전환", L"Right-click to switch")},
                             {.content = areas,
                              .title = T(L"정리할 곳", L"Areas to Clean"),
                              .end = T(L"지금 정리와 자동 정리", L"Manual & auto cleanup")},
                             {.content = automatic, .title = T(L"자동 정리", L"Auto cleanup"), .rows = true},
                             {.content = excluded,
                              .title = T(L"예외 프로그램", L"Excluded programs"),
                              .end = Format(T(L"%d개", L"%d"), int(g_prefs.exclude.size()))},
                             {.content = helper, .title = T(L"관리자 도우미", L"Administrator helper"), .rows = true}});
}

// Running programs that can be left alone and are not yet.
std::map<std::wstring, std::wstring> ReadRunning() {
    std::map<std::wstring, std::wstring> names;
    for (auto& proc : Snapshot(g_panel->buffer)) {
        std::wstring key = Lower(proc.name);
        if (!Protected(key) && PlainExeName(key) && std::ranges::find(g_prefs.exclude, key) == g_prefs.exclude.end())
            names[key] = proc.name;
    }
    return names;
}

// Those programs to pick from, narrowed by name or file name as the search is typed; a press
// adds one.
wux::FrameworkElement BuildPicker(const bloom::Look& look, const bloom::Tones& tones) {
    auto& p = *g_panel;
    auto list = ui::VStack(1);
    struct Entry {
        wuxc::Button row;
        std::wstring text;  // lower-case label and file name
    };
    auto entries = std::make_shared<std::vector<Entry>>();
    for (auto& [key, file] : p.running) {
        std::wstring label = NameOfAll(file);
        auto line = ui::Columns({24, -1, 0}, 10);
        line.Height(look.size.row);
        line.Children().Append(MakeTile(look, 24, label).root);
        line.Children().Append(ui::InColumn(ui::Text(label, look.type.row), 1));
        auto fileName = ui::Text(key, look.type.note);
        fileName.MaxWidth(136);
        line.Children().Append(ui::InColumn(fileName, 2));
        auto row = ui::RowKey(g_keep, look, line, label + L" " + key, [key = key] {
                       if (g_prefs.exclude.size() < 200) g_prefs.exclude.push_back(key);
                       SavePrefs();
                       ShowPage(Page::kSettings);
                   }).root;
        row.Margin({});
        list.Children().Append(row);
        entries->push_back({row, Lower(label) + L"\n" + key});
    }
    auto none = ui::Text(T(L"찾는 프로그램이 없습니다", L"No matching programs found"), look.type.row.size, look.faint);
    none.HorizontalAlignment(wux::HorizontalAlignment::Center);
    none.Visibility(wux::Visibility::Collapsed);
    auto filter = [entries, none](const std::wstring& words) {
        const auto text = Lower(words);
        bool any = false;
        for (auto& e : *entries) {
            bool shown = text.empty() || e.text.find(text) != std::wstring::npos;
            e.row.Visibility(Shown(shown));
            any |= shown;
        }
        none.Visibility(Shown(!any && !entries->empty()));
    };
    auto search = SearchField(
        look, tones, look.size.main, p.pickerFilter,
        [filter](const std::wstring& words) {
            if (!g_panel || g_panel->page != Page::kPick) return;
            g_panel->pickerFilter = words;
            filter(words);
        },
        true);
    if (!p.pickerFilter.empty()) filter(p.pickerFilter);
    wuxc::Grid lists;
    auto scroll = WithMarker(look, ui::Scrolled(list, INFINITY));
    scroll.Margin({-kRowPad, 0, -kRowPad, 0});
    lists.Children().Append(scroll);
    lists.Children().Append(none);
    return UnderSearch(look, search, lists, 4);
}

// ---- the frame ---------------------------------------------------------------------

bool WithTabs(Page page) {
    return page == Page::kClean || page == Page::kPrograms;
}

wux::FrameworkElement BuildHead(const bloom::Look& look, const bloom::Tones& tones, Page page) {
    auto& keep = g_panel->headKeep;
    auto button = [&](PCWSTR glyph, PCWSTR tip, Page to) {
        return ui::IconButton(keep, look, tones, glyph, tip, [to] { ShowPage(to); }).root;
    };
    PCWSTR programs = T(L"프로그램", L"Programs"), settings = T(L"정리 설정", L"Cleaner Settings");
    if (WithTabs(page)) {
        auto gear = button(kGlyphSettings, settings, Page::kSettings);
        auto seat = ui::Seat(look, ModuleIcon(look.size.headIcon, look.text));
        auto head = ui::Head(look, seat, T(L"메모리", L"Memory"), {ui::HeadButtons(look, {gear})});
        g_panel->tabs =
            ui::MakeSegment(keep, look, {T(L"정리", L"Clean"), programs}, page == Page::kPrograms ? 1 : 0, [](int i) {
                Page target = i ? Page::kPrograms : Page::kClean;
                if (g_panel && g_panel->page != target) ShowPage(target);
            });
        auto top = ui::VStack(look.size.underHead);
        top.Children().Append(head);
        top.Children().Append(g_panel->tabs.root);
        return top;
    }
    Page to = page == Page::kPick ? Page::kSettings : Page::kClean;
    return ui::Head(look, ui::BackButton(keep, look, tones, T(L"뒤로", L"Back"), [to] { ShowPage(to); }),
                    page == Page::kPick ? T(L"예외로 둘 프로그램", L"Programs to Exclude") : settings, {});
}

// Draws a page from what is known already; ShowPage reads what it needs first.
void DrawPage(Page page) {
    auto& p = *g_panel;
    const bloom::Look& look = *p.look;
    const bloom::Tones& tones = *p.tones;
    bool keepTabs = p.headHost.Child() && p.tabs.root && p.page != page && WithTabs(page);
    p.page = page;
    p.words = {};
    p.cacheLine = nullptr;
    p.share = -1;
    p.alert.reset();
    p.cpuShown = false;
    p.figureName.clear();
    if (p.list) {
        p.rows.clear();
        p.order.clear();
        DropIconJobs();
        p.list = nullptr;
    }
    LetGo(g_keep);
    wux::FrameworkElement content{nullptr};
    switch (page) {
        case Page::kClean:
            content = BuildClean(look, tones);
            break;
        case Page::kPrograms:
            content = BuildPrograms(look, tones);
            break;
        case Page::kSettings:
            content = BuildSettings(look, tones);
            break;
        case Page::kPick:
            content = BuildPicker(look, tones);
            break;
    }
    bool listed = page == Page::kPrograms || page == Page::kPick;  // its list scrolls in a window of one height
    if (keepTabs) {
        // The initiating radio button already moved the plate. Do not interrupt its motion.
        int on = page == Page::kPrograms ? 1 : 0;
        if (p.tabs.s->on != on) p.tabs.Select(on, p.tabs.root.IsLoaded());
    } else {
        LetGo(p.headKeep);
        p.tabs = {};
        p.headHost.Child(BuildHead(look, tones, page));
    }
    p.bubble.Height(listed ? std::min(ui::BubbleWidth(kTall), p.room) : NAN);
    RefreshClean();  // before the clean page is measured, with all its lines
    if (listed) {
        p.pageHost.Child(content);
    } else {
        double most = page == Page::kSettings ? std::min(ui::BubbleWidth(kTall), p.room) : p.room;
        double room = ui::PageRoom(look, most);
        if (WithTabs(page)) room = std::max(0.0, room - look.size.segment - look.size.underHead);
        auto fit = ui::FitRoom(look, content, ui::Inner(look, look.size.window), room);
        if (auto cut = fit.try_as<wuxc::Border>()) {
            if (auto scroll = cut.Child().try_as<wuxc::ScrollViewer>()) {
                cut.Child(nullptr);
                cut.Child(WithMarker(look, scroll));
            }
        }
        p.pageHost.Child(fit);
    }
    ui::FitBubble(look, g_look.glass, p.bubble);
}

void ShowPage(Page page) {
    if (!g_panel) return;
    auto& p = *g_panel;
    if (page == Page::kPrograms && p.page != page) {
        p.lastCpuAt = 0;
        p.lastCpu.clear();
    }
    if (page == Page::kPick) {
        if (p.page != page) p.pickerFilter.clear();
        p.running = ReadRunning();
    }
    ui::Repage(p.bubble, [page] {
        DrawPage(page);
        RefreshPrograms(!g_panel->lastCpuAt);
    });
}

// The window's content, on `page`, for the theme `dark` and the state in g_mem, g_prefs and
// g_helper.
void BuildBubble(bool dark, Page page = Page::kClean) {
    auto& p = *g_panel;
    p.look = &LookOf(dark);
    p.tones = &g_tones[dark];
    p.headHost = wuxc::Border();
    p.pageHost = wuxc::Border();
    wuxc::Grid frame;
    SetRows(frame, {p.headHost, p.pageHost}, 1);
    p.bubble = ui::Bubble(*p.look, g_look.glass, p.look->size.window, frame);
    DrawPage(page);
}

void ClosePanel() {
    if (!g_panel) return;
    g_closedMeter = ShownMeter();
    auto panel = std::move(g_panel);
    g_panelClosedAt = GetTickCount64();
    g_toastText.clear();
    HoldTaskbar(nullptr);
    LetGo(panel->headKeep);
    LetGo(g_keep);
    DropIconJobs();
    panel->opened.revoke();
    panel->closing.revoke();
    panel->closed.revoke();
    panel->shade.Drop();
    try {
        if (panel->flyout) panel->flyout.Hide();
    } catch (...) {
    }
}

// One window of Bloom's add-ons at a time.
constexpr PCWSTR kFlyoutClass = L"Bloom.Addon.memory-clean.Flyout";
ui::FlyoutRule g_rule;  // taskbar thread

HINSTANCE ThisModule() {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&ThisModule, &module);
    return module;
}

// Opens the window on the screen's side of a taskbar along the monitor's left (side -1) or right
// (side 1) edge, kGap clear of the taskbar's edge as for a taskbar along the top or bottom.
// Along the taskbar it is centred on the widget but kept kGap inside the monitor's work area.
void ShowFlyoutBeside(Widget& w, const wuxc::Flyout& flyout, const TaskbarLook& look, int side) {
    constexpr double kGap = 8;
    double toEdge = 0, shift = 0;
    try {
        if (auto root = w.root.XamlRoot()) {
            auto box = w.root.TransformToVisual(nullptr).TransformBounds(
                {0, 0, float(w.root.ActualWidth()), float(w.root.ActualHeight())});
            toEdge = std::max(0.0, side < 0 ? root.Size().Width - (box.X + box.Width) : double(box.X));
            double scale = root.RasterizationScale();
            auto content = flyout.Content().try_as<wux::FrameworkElement>();
            if (content && scale > 0) {
                content.Measure({float(content.Width()), INFINITY});
                double center = look.bar.top / scale + box.Y + box.Height / 2,
                       half = content.DesiredSize().Height / 2;
                double top = look.work.top / scale + kGap, bottom = look.work.bottom / scale - kGap;
                if (center + half > bottom) shift = bottom - (center + half);
                if (center + shift - half < top) shift = top - (center - half);
            }
        }
    } catch (...) {
    }
    wuxc::Primitives::FlyoutShowOptions options;
    options.Placement(side < 0 ? wuxc::Primitives::FlyoutPlacementMode::Right
                               : wuxc::Primitives::FlyoutPlacementMode::Left);
    options.Position(wf::IReference<wf::Point>(wf::Point{
        float(side < 0 ? w.root.ActualWidth() + toEdge + kGap : -(toEdge + kGap)),
        float(w.root.ActualHeight() / 2 + shift)}));
    flyout.ShowAt(w.root, options);
}

// Opens the window over the widget, or under it when the taskbar is at the top, kGap clear
// of the taskbar's edge rather than of the widget in its middle: the widget's distance to
// that edge is measured in the taskbar's XAML root. Sideways it is centred on the widget but
// kept kGap inside the monitor, as Windows' tray windows are near the screen's corner; so are
// its wider pages, which open round the same middle.
void ShowFlyout(Widget& w, const wuxc::Flyout& flyout, double widest) {
    auto look = LookAtTaskbar(w.taskbar);
    if (int side = TaskbarSide(look)) {
        ShowFlyoutBeside(w, flyout, look, side);
        return;
    }
    constexpr double kGap = 8;
    bool below = TaskbarOnTop(w.taskbar);
    double toEdge = 0, shift = 0;
    try {
        if (auto root = w.root.XamlRoot()) {
            auto box = w.root.TransformToVisual(nullptr).TransformBounds(
                {0, 0, float(w.root.ActualWidth()), float(w.root.ActualHeight())});
            toEdge = std::max(0.0, below ? root.Size().Height - (box.Y + box.Height) : double(box.Y));
            RECT bar{};
            MONITORINFO mi{sizeof(mi)};
            double scale = root.RasterizationScale();
            auto content = flyout.Content().try_as<wux::FrameworkElement>();
            if (content && scale > 0 && GetWindowRect(w.taskbar, &bar) &&
                GetMonitorInfoW(MonitorFromWindow(w.taskbar, MONITOR_DEFAULTTONEAREST), &mi)) {
                double center = bar.left / scale + box.X + box.Width / 2, half = std::max(content.Width(), widest) / 2;
                double left = mi.rcMonitor.left / scale + kGap, right = mi.rcMonitor.right / scale - kGap;
                if (center + half > right) shift = right - (center + half);
                if (center + shift - half < left) shift = left - (center - half);
            }
        }
    } catch (...) {
    }
    wuxc::Primitives::FlyoutShowOptions options;
    options.Placement(below ? wuxc::Primitives::FlyoutPlacementMode::Bottom : wuxc::Primitives::FlyoutPlacementMode::Top);
    options.Position(wf::IReference<wf::Point>(wf::Point{
        float(w.root.ActualWidth() / 2 + shift),
        float(below ? w.root.ActualHeight() + toEdge + kGap : -(toEdge + kGap))}));
    flyout.ShowAt(w.root, options);
}

void TogglePanel(Widget& w, std::optional<Meter> meter) {
    const bool cpu = meter == Meter::kCpu;
    const auto page = cpu ? Page::kPrograms : Page::kClean;
    if (g_panel && g_panel->dismissing) ClosePanel();
    if (g_panel) {
        if (!meter || meter == ShownMeter())
            ClosePanel();
        else {
            g_panel->cpuView = cpu;
            ShowPage(page);
        }
        return;
    }
    if ((!meter || meter == g_closedMeter) && GetTickCount64() - g_panelClosedAt < 300) return;
    if (RefreshAccent())
        for (auto& widget : g_widgets) PaintWidget(*widget, true);
    g_rule.CloseOthers();
    HoldTaskbar(w.taskbar);
    g_panel = std::make_unique<PanelState>();
    auto& p = *g_panel;
    p.taskbar = w.taskbar;
    g_mem = ReadMem();
    auto bar = LookAtTaskbar(w.taskbar);
    p.room = ui::FlyoutRoom(w.root, bar.monitor, bar.work, bar.bar, TaskbarSide(bar) != 0);
    p.cpuView = cpu;
    BuildBubble(DarkOn(w.root), page);
    if (cpu) RefreshPrograms(true);
    p.flyout = ui::BareFlyout(p.bubble);
    p.opened = p.flyout.Opened(winrt::auto_revoke, [](auto&&, auto&&) {
        ui::AllowHostBackdrop();
        if (!g_panel) return;
        const bloom::Look& look = *g_panel->look;
        g_panel->shade.Show(g_panel->bubble, g_panel->taskbar, ui::ShadowInk(look), ShadeMoved, g_thread.Queue(),
                            ui::ShadowForm(look));
    });
    // The shadows go as the window starts to: Closed comes only once it has faded out.
    p.closing = p.flyout.Closing(winrt::auto_revoke, [](wf::IInspectable const& sender, auto&&) {
        if (g_panel && g_panel->flyout == sender.try_as<wuxc::Flyout>()) {
            g_panel->dismissing = true;
            g_panel->shade.Drop();
        }
    });
    p.closed = p.flyout.Closed(winrt::auto_revoke, [](wf::IInspectable const& sender, auto&&) {
        if (g_panel && g_panel->flyout == sender.try_as<wuxc::Flyout>()) {
            // The state, with this handler's revoker, goes once this event has finished.
            g_closedMeter = ShownMeter();
            auto old = std::make_shared<std::unique_ptr<PanelState>>(std::move(g_panel));
            if (!g_thread.Post([old] { old->reset(); })) old->reset();
            g_panelClosedAt = GetTickCount64();
            g_toastText.clear();
            HoldTaskbar(nullptr);
            LetGo(g_keep);
            DropIconJobs();
        }
    });
    ShowFlyout(w, p.flyout, ui::BubbleWidth(p.look->size.window));
    Worker([] {
        CheckHelper();
        g_thread.Post([] {
            if (g_panel && g_panel->page == Page::kClean) RefreshClean();
        });
    });
}

// ============================================================================
// Ticks: the number, the widget's place, the window's numbers, automatic cleaning
// ============================================================================

void OnCleaned(uint64_t freed, bool helperUsed, bool ok) {
    g_cleaning = false;
    // prefs.json is written whole: what another writer (Bloom's settings page) put there and
    // the watch has not read yet is read first, or this write would put the older values back.
    // CheckPrefsChanged then finds nothing new, so what it would draw is drawn here.
    uint64_t stamp = PrefsStamp();
    bool changed = stamp && stamp != g_prefsStamp;
    if (changed) LoadPrefs();
    g_prefs.lastCleanAt = NowFiletime();
    g_prefs.lastFreed = freed;
    // Not over a file that has not been read (g_prefsRead): the read that succeeds keeps the two
    // values and writes them.
    if (g_prefsRead || Missing(DataDir() + L"\\" + kPrefsFile)) SavePrefs();
    (void)helperUsed;
    (void)ok;
    g_mem = ReadMem();
    g_percent = int(g_mem.percent + 0.5);
    RefreshClean(true);
    if (changed) OnShowChanged();
}

// Says how ending `name` went.
void SetToast(const std::wstring& name, int killed, int left, int blocked, uint64_t freed, bool cancelled) {
    g_toastDone = !blocked && !left;
    if (blocked)
        g_toastText = Format(T(L"%s: 저장 확인 창이 떠 있어 닫지 않았습니다", L"%s: Left open because a save prompt is showing"),
                             name.c_str());
    else if (left && cancelled)
        g_toastText = Format(T(L"%s: 관리자 확인이 취소되어 끝내지 않았습니다", L"%s: Not ended because administrator confirmation was canceled"),
                             name.c_str());
    else if (left)
        g_toastText = Format(T(L"%s: %d개를 끝내지 못했습니다 (관리자 도우미 필요)", L"%s: Could not end %d (administrator helper required)"),
                             name.c_str(), left);
    else if (!killed)
        g_toastText = Format(T(L"%s 프로그램은 이미 끝났습니다", L"%s had already ended"), name.c_str());
    else
        g_toastText = Format(T(L"%s %d개를 끝냈습니다. %s 돌아옴", L"Ended %s (%d), %s back"), name.c_str(), killed,
                             Bytes(freed).c_str());
}

void OnKilled(const std::wstring& key,
              const std::wstring& name,
              int killed,
              int left,
              int blocked,
              uint64_t freed,
              bool cancelled) {
    SetToast(name, killed, left, blocked, freed, cancelled);
    if (Row* row = FindRow(key)) row->busy = false;
    RefreshPrograms();
}

winrt::Windows::System::DispatcherQueueTimer g_timer{nullptr};
winrt::Windows::System::DispatcherQueueTimer g_prefsTimer{nullptr};
ui::Handlers g_timerHandlers;  // both timers' Tick
int g_tick = 0;
int g_refreshSeconds = 2;

// An integer setting held to its range (settings.schema.json states the same range).
int Clamped(PCWSTR name, int lo, int hi) {
    return std::clamp(Wh_GetIntSetting(name), lo, hi);
}
uint64_t g_lastAutoAt = 0;  // GetTickCount64

// With the theme "system" the open window turns with the taskbar it opened from: it is drawn
// again on the page it shows. The widgets see to themselves as they are painted.
void FollowTheme() {
    if (!g_panel) return;
    auto& p = *g_panel;
    auto w = std::ranges::find_if(g_widgets, [&](auto& w) { return w->taskbar == p.taskbar; });
    if (w == g_widgets.end() || !(*w)->root.IsLoaded()) return;  // outside a tray it has no theme to go by
    bool dark = DarkOn((*w)->root);
    if (dark == p.look->dark) return;
    BuildBubble(dark, p.page);
    p.flyout.Content(p.bubble);
    p.shade.ink = ui::ShadowInk(*p.look);
    p.shade.drawn = {};  // so that Follow draws them again
    p.shade.Follow();
}

void CheckPrefsChanged();

void Tick() {
    if (g_unloading) return;
    bloom::tray::CheckPrefs(CheckPrefsChanged);
    g_tick++;
    bool restyled = RefreshAccent();
    if (g_panel && restyled) ui::Repage(g_panel->bubble, [] { DrawPage(g_panel->page); });
    g_mem = ReadMem();
    g_percent = int(g_mem.percent + 0.5);
    g_cpu = std::clamp(int(ReadCpu() + 0.5), 0, 100);
    if (g_tick % 5 == 1) PlaceWidgets();
    // One look at each widget's tray tells both that it is still in one and how it lies.
    // The layout is seen to here, as PaintWidget ends early when no number changed.
    bool placed = true;
    for (auto& w : g_widgets) placed = LayoutWidget(*w) && placed;
    if (!placed) {
        PlaceWidgets();
        for (auto& w : g_widgets) LayoutWidget(*w);
    }
    for (auto& w : g_widgets) PaintWidget(*w, restyled);
    PublishFigures();
    FollowTheme();
    if (g_panel) {
        g_panel->shade.Follow();
        RefreshClean();
        RefreshPrograms(true);
    }
    // Automatic cleaning, never twice within 30 s; never the lists that can stall, so none at
    // all when those are the only areas picked.
    uint64_t now = GetTickCount64();
    unsigned areas = g_prefs.areas & ~(kStandby | kModified);
    bool due = false;
    if (g_prefs.autoPercentOn && g_mem.percent >= g_prefs.autoPercent) due = true;
    if (g_prefs.autoIntervalOn &&
        NowFiletime() - g_prefs.lastCleanAt >= uint64_t(g_prefs.autoMinutes) * 60 * 10'000'000ull)
        due = true;
    if (due && areas && !g_cleaning && now - g_lastAutoAt >= 30'000) {
        g_lastAutoAt = now;
        Wh_Log(L"auto clean at %d%%", g_percent);
        StartClean(areas);
    }
}

// The runtime watches prefs.json alongside values.json. This timer runs only
// while the file is there but could not be read.

// LoadPrefs leaves the stamp at 0 when another writer held the file: that read is owed and
// is tried each second, as it was when every look came a second apart.
void PacePrefsTimer() {
    if (!g_prefsTimer) return;
    bool owed = !g_prefsStamp && PrefsStamp();
    if (owed && !g_prefsTimer.IsRunning()) g_prefsTimer.Start();
    if (!owed && g_prefsTimer.IsRunning()) g_prefsTimer.Stop();
}

// prefs.json changed under us: read it again and redraw. The picker keeps its place.
void CheckPrefsChanged() {
    if (g_unloading) return;
    uint64_t stamp = PrefsStamp();
    if (stamp && stamp != g_prefsStamp) {
        LoadPrefs();
        for (auto& w : g_widgets) PaintWidget(*w, true);
        PublishFigures();
        if (g_panel && g_panel->page != Page::kPick) ShowPage(g_panel->page);
    }
    PacePrefsTimer();
}

// What the icons show or how they look changed (the settings, a right click): the
// widgets draw again, PillTaskbar's islands hear of it, and the open settings page
// shows it.
void OnShowChanged(bool redrawSettings) {
    for (auto& w : g_widgets) PaintWidget(*w, true);
    PublishFigures();
    if (redrawSettings && g_panel && g_panel->page == Page::kSettings) ShowPage(Page::kSettings);
}

void Start() {
    if (!g_thread.Take()) {
        Wh_Log(L"no dispatcher queue on the taskbar thread");
        return;
    }
    LoadPrefs();
    g_look = ReadLook();
    MixTones();
    RefreshAccent();
    if (!g_rule.Start(ThisModule(), kFlyoutClass, [] {
            if (!g_unloading) ClosePanel();
        }))
        Wh_Log(L"no flyout window: %u", GetLastError());
    g_mem = ReadMem();
    g_percent = int(g_mem.percent + 0.5);
    ReadCpu();  // the first reading, for the first tick to compare with
    PlaceWidgets();
    PublishFigures();
    auto queue = g_thread.Queue();
    g_timer = queue.CreateTimer();
    g_timer.Interval(std::chrono::seconds(g_refreshSeconds));
    ui::Keep(g_timerHandlers, g_timer.Tick(winrt::auto_revoke, [](auto&&, auto&&) { Tick(); }));
    g_timer.Start();
    g_prefsTimer = queue.CreateTimer();
    g_prefsTimer.Interval(std::chrono::seconds(1));
    ui::Keep(g_timerHandlers, g_prefsTimer.Tick(winrt::auto_revoke, [](auto&&, auto&&) { CheckPrefsChanged(); }));
    PacePrefsTimer();
}

// Everything this DLL handed to XAML or the dispatcher is revoked or dropped here, on the
// taskbar thread, before the unload goes on.
void Stop() {
    if (g_timer) g_timer.Stop();
    if (g_prefsTimer) g_prefsTimer.Stop();
    g_timerHandlers.clear();  // while the timers are still held, so the revokers reach them
    g_timer = nullptr;
    g_prefsTimer = nullptr;
    ClosePanel();
    g_rule.Stop();
    PublishFigures(true);
    for (auto& w : g_widgets) {
        try {
            RemoveWidget(*w);
        } catch (...) {  // its taskbar's XAML is gone already
            Wh_Log(L"widget not taken out: %08X", winrt::to_hresult());
        }
    }
    g_widgets.clear();
    DropSharedBrushes();
}

// The whole unload has 8 s (kRuntimeUnloadMs in PillTaskbar's common/addon_protocol.h): the
// worker threads get what is left of the first six, the posted work a second after them, and
// the runtime's own waits the last one.
constexpr DWORD kWorkersMs = 6000, kPostedMs = 1000;
uint64_t g_unloadAt = 0;  // GetTickCount64 as the unload began

}  // namespace

#ifndef BLOOM_WIDGET
BOOL Wh_ModInit() {
    Wh_Log(L">");
    g_refreshSeconds = Clamped(L"widget.refreshSeconds", 1, 10);
    if (!HookTaskbarDll()) {
        Wh_Log(L"taskbar symbols missing");
        return FALSE;
    }
    return TRUE;
}

void Wh_ModAfterInit() {
    Wh_Log(L">");
    bloom::tray::StartOn<Start>(PrimaryTaskbar());
    Worker([] { CheckHelper(); });
}

void Wh_ModBeforeUninit() {
    Wh_Log(L">");
    g_unloadAt = GetTickCount64();
    g_unloading = true;
    if (g_unloadEvent) SetEvent(g_unloadEvent);  // wakes every thread that waits with WaitOrUnload
    g_thread.Finish(Stop);
}

void Wh_ModUninit() {
    Wh_Log(L">");
    while (g_pending > 0 && GetTickCount64() - g_unloadAt < kWorkersMs) Sleep(10);  // workers look at g_unloading
    g_thread.Drain(kPostedMs);
    if (g_pending <= 0 && g_unloadEvent) {
        CloseHandle(g_unloadEvent);
        g_unloadEvent = nullptr;
    }
}

void Bloom_PrefsChanged() {
    bloom::tray::PostPrefs(g_thread, CheckPrefsChanged);
}
#endif

BOOL Wh_ModSettingsChanged(BOOL* bReload) {
    *bReload = FALSE;
    int seconds = Clamped(L"widget.refreshSeconds", 1, 10);
    Appearance look = ReadLook();
    g_thread.Post([seconds, look] {
        g_refreshSeconds = seconds;
        if (g_timer) g_timer.Interval(std::chrono::seconds(seconds));
        g_look = look;
        MixTones();
        for (auto& w : g_widgets) PaintWidget(*w, true);
        PublishFigures();
        ClosePanel();  // the window opens again in the new look
    });
    return TRUE;
}
