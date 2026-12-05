// ==WindhawkMod==
// @id              memory-clean
// @name            Memory Clean
// @description     Memory and CPU use next to the taskbar clock; frees memory and ends programs
// @version         0.2.0
// @author          Hyeon
// @include         explorer.exe
// @architecture    x86-64
// @compilerOptions -lcomctl32 -ldwmapi -ldwrite -lgdi32 -lntdll -lole32 -loleaut32 -lpsapi -lruntimeobject -lshell32 -lshlwapi -ltaskschd -luuid -lversion
// ==/WindhawkMod==

// SPDX-License-Identifier: GPL-3.0-only
// Source code is published under The GNU General Public License v3.0.
// Third-party sources and licenses: THIRD_PARTY.md in the repository root.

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
    $description: 위젯과 창의 라이트·다크. Bloom 애드온으로 쓰면 Bloom의 테마를 따릅니다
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
    - dew: 이슬
  $name: 모양
*/
// ==/WindhawkModSettings==

#include <windows.h>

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
#include <thread>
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
#include <winrt/Windows.UI.Xaml.Interop.h>
#include <winrt/Windows.UI.Xaml.Media.Imaging.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.Shapes.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/base.h>

#include <windhawk_utils.h>

#include "../common/memclean_protocol.h"
#include "bloom_accent.h"

namespace wf = winrt::Windows::Foundation;
namespace wdj = winrt::Windows::Data::Json;
namespace wux = winrt::Windows::UI::Xaml;
namespace wuxc = winrt::Windows::UI::Xaml::Controls;
namespace wuxm = winrt::Windows::UI::Xaml::Media;
namespace wuxs = winrt::Windows::UI::Xaml::Shapes;
using winrt::box_value;
using namespace memclean;

namespace {

// ============================================================================
// Basics: unloading, language, paths, files
// ============================================================================

std::atomic<bool> g_unloading;
std::atomic<int> g_pending;  // queued taskbar work and worker threads still running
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

bool g_korean = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_KOREAN;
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
    static std::mutex lock;
    static std::wstring local;
    std::lock_guard guard(lock);
    if (local.empty()) local = KnownFolder(FOLDERID_LocalAppData);
    return local + L"\\" + kDataFolder;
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
uint64_t PrefsStamp() {
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExW((DataDir() + L"\\" + kPrefsFile).c_str(), GetFileExInfoStandard, &data)) return 0;
    return (uint64_t(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime;
}

void LoadPrefs() {
    Prefs p;
    g_prefsStamp = PrefsStamp();  // before the read: a write in between shows as a change
    bool older = true;
    std::wstring path = DataDir() + L"\\" + kPrefsFile;
    auto text = ReadText(path);
    // Only a missing file gets the defaults written. A file that is there but cannot be read
    // just now (another writer holds it) or does not parse keeps what is in memory and on
    // disk, so the user's list is never replaced by the defaults.
    if (!text) {
        DWORD error = GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
            g_prefsStamp = 0;  // the prefs check a second later reads it again
            return;
        }
    }
    auto parsed = ParseObject(text);
    if (text && !parsed) return;  // read again once the file changes
    if (auto& o = parsed) {
        auto& obj = *o;
        p.icon = IconStyle(std::clamp(int(obj.GetNamedNumber(L"icon", 1)), 0, 2));
        p.show = Show(std::clamp(int(obj.GetNamedNumber(L"show", 0)), 0, 2));
        p.areas = unsigned(obj.GetNamedNumber(L"areas", kDefaultAreas)) & kAllAreas;
        p.autoPercentOn = obj.GetNamedBoolean(L"autoPercentOn", false);
        p.autoPercent = std::clamp(int(obj.GetNamedNumber(L"autoPercent", 90)), 50, 99);
        p.autoIntervalOn = obj.GetNamedBoolean(L"autoIntervalOn", false);
        p.autoMinutes = std::clamp(int(obj.GetNamedNumber(L"autoMinutes", 30)), 1, 1440);
        p.sortCpu = obj.GetNamedBoolean(L"sortCpu", false);
        p.lastCleanAt = uint64_t(obj.GetNamedNumber(L"lastCleanAt", 0));
        p.lastFreed = uint64_t(obj.GetNamedNumber(L"lastFreed", 0));
        older = int(obj.GetNamedNumber(L"v", 1)) < kPrefsVersion;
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
    g_prefs = p;
    if (older) SavePrefs();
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
    if (!WriteText(DataDir() + L"\\" + kPrefsFile, std::wstring(obj.Stringify())))
        Wh_Log(L"prefs not written: %u", GetLastError());
    else
        g_prefsStamp = PrefsStamp();
}

// ============================================================================
// Look: Bloom's light or dark and glass, as Bloom hands them to its add-ons
// ============================================================================

// Bloom's design tokens: zinc greys, one ink whose alpha makes every overlay, and the
// accent picked in Bloom (ReadAccent), Bloom's default rose until it is read.
struct DewInk;
struct Palette {
    uint32_t win, pop, btn, btnHover, fg, muted, faint, ok, warn, dangerText, dangerBtn, hilite, ink, accent;
    uint32_t ramInk, ramWarn, ramDanger;  // the taskbar icon, as the taskbar add-on colours its usage
    double tintOpacity, tintLuminosity;
    const DewInk* dew = nullptr;  // what the Dew look adds; none in the default look
};
Palette kDark{0xFF18181B, 0xFF27272A, 0xFF3F3F46, 0xFF52525B, 0xFFECEDEE, 0xFFA1A1AA, 0x99ECEDEE,
                        0xFF17C964, 0xFFF7B750, 0xFFE77578, 0xFFC62F35, 0x14FFFFFF, 0x00FFFFFF, bloom::kDefaultAccent.dark,
                        0xFFECEDEE, 0xFFF7B750, 0xFFE5484D, 0.75, 0.85};
Palette kLight{0xFFF4F4F5, 0xFFFAFAFA, 0xFFFFFFFF, 0xFFF4F4F5, 0xFF11181C, 0xFF3F3F46, 0xFF52525B,
                         0xFF0E793C, 0xFF62420E, 0xFFB3363A, 0xFFDC3E42, 0x99FAFAFA, 0x00111111, bloom::kDefaultAccent.light,
                         0xFF11181C, 0xFFB7791F, 0xFFDC3E42, 0.75, 0.9};
constexpr double kWarnPercent = 80, kDangerPercent = 90;

// ---- the Dew look ---------------------------------------------------------------
// Bloom's style 이슬 (Dew), for the window only; the taskbar icon stays as it is. The glass is
// frosted, with a dark line outside it and a rim inside that is bright at the top, and it
// casts two soft shadows (DewShade). What
// stands on it is a raised face: a lighter fill with a 1 px light along its top and no
// outline. A well (a segment's ground) is sunk under a shade instead. A control up to 36
// tall is a capsule; modules sit kDewGap inside the window and take its corner less that.

struct DewInk {
    uint32_t edge, rimTop, rimMid, rimLow;  // the line outside the glass; the rim, from its top down
    uint32_t mod, lift;                     // a module's fill; the light along a raised face's top
    // The shade along the bottom of a small button. It stands on a module, and in the light
    // theme its fill and its top light are all but the module's own: the shade is its shape.
    uint32_t smallLow;
    // A segment's well and its chosen item; the shade over the well's top and the one under the item.
    uint32_t seg, segOn, wellShade, onShade;
    // A bar's track; a switch's track while off, its knob and the shade under it; the line between a module's rows.
    uint32_t thin, off, knob, knobShade, div;
    // The chosen fill under words (SelectionShade of the accent), the light along its top, the shade along its bottom.
    uint32_t sel, selTop, selLow;
    uint32_t castWide, castFoot;  // the window's shadows: the wide one under it, the short one at its foot
    uint32_t knobOn;              // the knob of a switch that is on (KnobOn)
};
DewInk kDewInkDark{0x8C040408, 0x3DFFFFFF, 0x12FFFFFF, 0x0AFFFFFF, 0x12FFFFFF, 0x1CFFFFFF, 0,
                   0x12FFFFFF, 0x30FFFFFF, 0x3D040408, 0x2E040408, 0x2BFFFFFF, 0x33FFFFFF, 0xFFF4F4F5,
                   0x4D040408, 0x12FFFFFF, 0xFFCB3967, 0x2EFFFFFF, 0x1F040408, 0x80060414, 0x4D060414, 0xFFF4F4F5};
DewInk kDewInkLight{0x21111111, 0xF0F8F8F8, 0x80F8F8F8, 0x4DF8F8F8, 0x94FAFAFA, 0xE6FAFAFA, 0x2E040408,
                    0x11111111, 0xFFFAFAFA, 0x17040408, 0x2E040408, 0x1C111111, 0x26111111, 0xFFFAFAFA,
                    0x4D040408, 0x0F111111, 0xFFCB3967, 0x33FAFAFA, 0x1A040408, 0x3828183C, 0x1F28183C, 0xFFFAFAFA};
// The palettes of the Dew look: the frost as win and pop (a little less see-through than the
// default window's glass), a raised control as btn, the quieter words a step stronger than
// on the default window. The rest is the default's.
Palette kDewDark{0xFF202025, 0xFF202025, 0x1FFFFFFF, 0x2BFFFFFF, 0xFFECEDEE, 0xFFCDCDD5, 0xFFBDBDC7,
                 0xFF17C964, 0xFFF7B750, 0xFFE77578, 0xFFC62F35, 0x14FFFFFF, 0x00FFFFFF, bloom::kDefaultAccent.dark,
                 0xFFECEDEE, 0xFFF7B750, 0xFFE5484D, 0.78, 0.9, &kDewInkDark};
Palette kDewLight{0xFFF2F2F6, 0xFFF2F2F6, 0xD1FAFAFA, 0xF2FAFAFA, 0xFF11181C, 0xFF3F3F46, 0xFF4C4C55,
                  0xFF0E793C, 0xFF62420E, 0xFFB3363A, 0xFFDC3E42, 0x99FAFAFA, 0x00111111, bloom::kDefaultAccent.light,
                  0xFF11181C, 0xFFB7791F, 0xFFDC3E42, 0.8, 0.92, &kDewInkLight};
constexpr uint32_t kOnSel = 0xFFFAFAFA;  // words on the chosen fill
constexpr uint32_t kDeepInk = 0xFF18181B;  // the dark ink drawn on a pale accent
constexpr double kDewWindow = 16, kDewGap = 4, kDewModule = kDewWindow - kDewGap, kDewCapsuleMax = 36;
// The window's shadows, as Bloom's own Dew windows cast theirs: how far down each lies and
// how far it fades out from there (twice a Gaussian's deviation).
struct DewCast {
    double down, blur;
};
constexpr DewCast kDewWide{28, 70}, kDewFoot{2, 8};
// How far the shadows' window reaches past the glass, in the wide one's blurs. At one blur the
// wide shadow still darkens white by about 3 levels, a straight cut that shows; here it is
// under half a level.
constexpr double kDewReach = 1.35;

// OKLCH: lightness 0 to 1, chroma, hue in degrees. A colour darkened here keeps the hue it
// is seen as.
struct Oklch {
    double l, c, h;
};

constexpr double kPi = 3.14159265358979323846;

Oklch ToOklch(uint32_t argb) {
    auto linear = [](BYTE v) {
        double x = v / 255.0;
        return x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4);
    };
    double r = linear(BYTE(argb >> 16)), g = linear(BYTE(argb >> 8)), b = linear(BYTE(argb));
    double l = std::cbrt(0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b);
    double m = std::cbrt(0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b);
    double s = std::cbrt(0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b);
    double a = 1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s;
    double bb = 0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s;
    double hue = std::atan2(bb, a) * 180 / kPi;
    return {0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s, std::sqrt(a * a + bb * bb), hue < 0 ? hue + 360 : hue};
}

// The linear sRGB of (l, c, h) into `rgb`; false when sRGB cannot show it.
bool OklchFits(double l, double c, double h, double rgb[3]) {
    double rad = h * kPi / 180, a = c * std::cos(rad), b = c * std::sin(rad);
    auto cube = [](double v) { return v * v * v; };
    double l3 = cube(l + 0.3963377774 * a + 0.2158037573 * b);
    double m3 = cube(l - 0.1055613458 * a - 0.0638541728 * b);
    double s3 = cube(l - 0.0894841775 * a - 1.2914855480 * b);
    rgb[0] = 4.0767416621 * l3 - 3.3077115913 * m3 + 0.2309699292 * s3;
    rgb[1] = -1.2684380046 * l3 + 2.6097574011 * m3 - 0.3413193965 * s3;
    rgb[2] = -0.0041960863 * l3 - 0.7034186147 * m3 + 1.7076147010 * s3;
    return std::all_of(rgb, rgb + 3, [](double v) { return v >= -1e-6 && v <= 1 + 1e-6; });
}

// The sRGB colour at (l, c, h); past what sRGB shows at this lightness, the most chroma it
// does show there, found by halving.
uint32_t FromOklch(double l, double c, double h) {
    double rgb[3];
    if (!OklchFits(l, c, h, rgb)) {
        double lo = 0, hi = c;
        for (int i = 0; i < 20; i++) {
            double mid = (lo + hi) / 2;
            (OklchFits(l, mid, h, rgb) ? lo : hi) = mid;
        }
        OklchFits(l, lo, h, rgb);
    }
    auto byte = [](double v) {
        double x = std::clamp(v, 0.0, 1.0);
        return uint32_t(std::lround((x <= 0.0031308 ? 12.92 * x : 1.055 * std::pow(x, 1 / 2.4) - 0.055) * 255));
    };
    return 0xFF000000u | byte(rgb[0]) << 16 | byte(rgb[1]) << 8 | byte(rgb[2]);
}

// WCAG contrast of two opaque colours.
double Contrast(uint32_t a, uint32_t b) {
    auto luminance = [](uint32_t argb) {
        auto linear = [](BYTE v) {
            double x = v / 255.0;
            return x <= 0.03928 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * linear(BYTE(argb >> 16)) + 0.7152 * linear(BYTE(argb >> 8)) + 0.0722 * linear(BYTE(argb));
    };
    double x = luminance(a), y = luminance(b);
    return (std::max(x, y) + 0.05) / (std::min(x, y) + 0.05);
}

constexpr double kSelContrast = 4.5, kSelStandOut = 1.4, kShadeStep = 0.01;

// The chosen fill, by Bloom's own formula: the accent, darkened a step of OKLCH lightness
// at a time along its own hue until kOnSel words reach 4.5:1 on it (rose #E04E78 becomes
// #CB3967); one dark enough already stays as it is.
uint32_t SelectionShade(uint32_t accent) {
    uint32_t c = accent | 0xFF000000u;
    if (Contrast(c, kOnSel) >= kSelContrast) return c;
    Oklch o = ToOklch(c);
    for (int k = 1; o.l - k * kShadeStep > 0; k++) {
        c = FromOklch(o.l - k * kShadeStep, o.c, o.h);
        if (Contrast(c, kOnSel) >= kSelContrast) return c;
    }
    return 0xFF000000u;
}

// The same in the theme shown. On the dark glass a shade that barely differs from it
// (gray's, a dark colour of one's own) is lifted to the lightest the words still read on.
uint32_t SelectionShade(uint32_t accent, bool dark) {
    uint32_t c = SelectionShade(accent);
    if (!dark || Contrast(c, kDewDark.pop) >= kSelStandOut) return c;
    Oklch o = ToOklch(c);
    uint32_t best = c;
    for (int k = 1; o.l + k * kShadeStep < 1; k++) {
        uint32_t lighter = FromOklch(o.l + k * kShadeStep, o.c, o.h);
        if (Contrast(lighter, kOnSel) < kSelContrast) break;
        best = lighter;
    }
    return best;
}

// What is drawn on the accent itself, as Bloom's own ink on it: the theme's own ink, or the
// other one where a pale or deep accent leaves it under 3:1 and the other reads better.
uint32_t OnAccent(uint32_t accent, bool dark) {
    uint32_t ink = dark ? kDeepInk : kOnSel, other = dark ? kOnSel : kDeepInk;
    double own = Contrast(ink, accent);
    return own >= 3 || own >= Contrast(other, accent) ? ink : other;
}

// The knob of a switch that is on: the light knob, or where the accent is too close to it to
// show it (gray, a pale colour of one's own: under kSelStandOut) the ink drawn on the accent,
// as Bloom's own switch does.
uint32_t KnobOn(const DewInk& d, uint32_t accent, bool dark) {
    return Contrast(d.knob, accent) >= kSelStandOut ? d.knob : OnAccent(accent, dark);
}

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

AccentPair ReadAccent() {
    if (auto o = ParseObject(ReadText(bloom::SettingsPath(), 4 * 1024 * 1024))) {
        auto key = std::wstring(o->GetNamedString(bloom::kSettingsAccent, bloom::kAccentPresets[0].key));
        auto custom = std::wstring(o->GetNamedString(bloom::kSettingsAccentCustom, L""));
        return bloom::ResolveAccent(key, custom).value_or(bloom::kDefaultAccent);
    }
    return WindowsAccent();
}

// Puts the accent into the palettes; true when it changed. The Dew look's chosen fill is
// shaded from the light theme's accent in both themes, as Bloom's selected rows are.
bool ApplyAccent(const AccentPair& a) {
    if (kDark.accent == a.dark && kLight.accent == a.light) return false;
    kDark.accent = kDewDark.accent = a.dark;
    kLight.accent = kDewLight.accent = a.light;
    kDewInkDark.sel = SelectionShade(a.light, true);
    kDewInkLight.sel = SelectionShade(a.light, false);
    kDewInkDark.knobOn = KnobOn(kDewInkDark, a.dark, true);
    kDewInkLight.knobOn = KnobOn(kDewInkLight, a.light, false);
    return true;
}

// Bloom's settings file is looked at again only when its time changed. While it is not
// there the accent is Windows', which WindowsAccent keeps between the looks.
FILETIME g_bloomSettingsTime{};
bool RefreshAccent() {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    FILETIME t{};
    if (GetFileAttributesExW(bloom::SettingsPath().c_str(), GetFileExInfoStandard, &data)) t = data.ftLastWriteTime;
    bool there = t.dwLowDateTime || t.dwHighDateTime;
    if (there && !CompareFileTime(&t, &g_bloomSettingsTime)) return false;
    g_bloomSettingsTime = t;
    return ApplyAccent(there ? ReadAccent() : WindowsAccent());
}

struct Look {
    bool known = false;  // from Bloom; else the taskbar's own theme
    bool dark = true;
    bool glass = true;
    bool dew = false;  // Bloom's style is 이슬 (Dew)
};
Look g_look;

// The add-on's own settings (pill.theme, pill.glass, pill.uiStyle), which Bloom sets to its
// theme, glass and style. With "system" the widget follows the taskbar it sits on,
// PillTaskbar's or Windows' own. A style other than "dew", or none (an older Bloom writes
// none), is the default look.
Look ReadLook() {
    Look look;
    PCWSTR theme = Wh_GetStringSetting(L"pill.theme");
    if (theme && (!wcscmp(theme, L"dark") || !wcscmp(theme, L"light"))) {
        look.known = true;
        look.dark = !wcscmp(theme, L"dark");
    }
    Wh_FreeStringSetting(theme);
    look.glass = Wh_GetIntSetting(L"pill.glass") != 0;
    PCWSTR style = Wh_GetStringSetting(L"pill.uiStyle");
    look.dew = style && !wcscmp(style, L"dew");
    Wh_FreeStringSetting(style);
    return look;
}

const Palette& PaletteFor(const wux::FrameworkElement& onTaskbar) {
    bool dark = g_look.known ? g_look.dark
                             : !onTaskbar || onTaskbar.ActualTheme() != wux::ElementTheme::Light;
    return dark ? kDark : kLight;
}

// The palette the window is drawn with: the widget's, or the Dew look's of the same theme.
const Palette& WindowPalette(const wux::FrameworkElement& onTaskbar) {
    const Palette& c = PaletteFor(onTaskbar);
    return !g_look.dew ? c : &c == &kLight ? kDewLight : kDewDark;
}

bool IsLight(const Palette& c) {
    return &c == &kLight || &c == &kDewLight;
}

wuxm::SolidColorBrush Brush(uint32_t argb) {
    return wuxm::SolidColorBrush(winrt::Windows::UI::Color{BYTE(argb >> 24), BYTE(argb >> 16), BYTE(argb >> 8), BYTE(argb)});
}

// One brush per colour for the taskbar icons, which are drawn again and again in the same
// few colours. A brush from here is shared by every element painted with it and is never
// changed. Taskbar thread; let go there too, before the unload (DropSharedBrushes).
std::unordered_map<uint32_t, wuxm::SolidColorBrush> g_sharedBrushes;

wuxm::SolidColorBrush SharedBrush(uint32_t argb) {
    if (auto it = g_sharedBrushes.find(argb); it != g_sharedBrushes.end()) return it->second;
    if (g_sharedBrushes.size() >= 64) g_sharedBrushes.clear();  // the icons use about a dozen
    return g_sharedBrushes.emplace(argb, Brush(argb)).first->second;
}

void DropSharedBrushes() {
    g_sharedBrushes.clear();
}

// A Thickness or CornerRadius boxed by XAML itself. box_value boxes these XAML structs in
// this DLL, and a style or resource dictionary that keeps the box would release it after
// the DLL is unloaded.
wf::IInspectable XamlBox(wux::Thickness t) {
    wuxc::Border b;
    b.Padding(t);
    return b.GetValue(wuxc::Border::PaddingProperty());
}

wf::IInspectable XamlBox(wux::CornerRadius r) {
    wuxc::Border b;
    b.CornerRadius(r);
    return b.GetValue(wuxc::Border::CornerRadiusProperty());
}

uint32_t WithAlpha(uint32_t argb, BYTE alpha) {
    return (argb & 0x00FFFFFF) | (uint32_t(alpha) << 24);
}

// The ink at a percent of alpha: the tokens' w5, w8, w10, w15, w25.
uint32_t Ink(const Palette& c, int percent) {
    return WithAlpha(c.ink, BYTE(percent * 255 / 100));
}

wuxm::Brush GlassBrush(const Palette& c) {
    if (!g_look.glass) return Brush(c.pop);
    auto color = Brush(c.pop).Color();
    wuxm::AcrylicBrush glass;
    glass.BackgroundSource(wuxm::AcrylicBackgroundSource::HostBackdrop);
    glass.TintColor(color);
    glass.TintOpacity(c.tintOpacity);
    glass.TintLuminosityOpacity(c.tintLuminosity);
    glass.FallbackColor(color);
    return glass;
}

// Bars are the accent, solid; above 90 % the usage bar turns red.
uint32_t BarColor(const Palette& c, double percent) {
    return percent >= kDangerPercent ? c.dangerBtn : c.accent;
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
    if (!GetSystemTimes(&idle, &kernel, &user)) return 0;
    auto value = [](const FILETIME& f) { return (uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    uint64_t i = value(idle), busy = value(kernel) + value(user);
    uint64_t di = i - lastIdle, db = busy - lastBusy;
    bool first = !lastBusy;
    lastIdle = i;
    lastBusy = busy;
    if (first || !db || di > db) return 0;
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
    EnumWindows(
        [](HWND hwnd, LPARAM param) -> BOOL {
            wchar_t cls[32];
            DWORD pid = 0;
            if (GetWindowThreadProcessId(hwnd, &pid) && pid == GetCurrentProcessId() &&
                GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) &&
                (_wcsicmp(cls, L"Shell_TrayWnd") == 0 || _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0))
                ((std::vector<HWND>*)param)->push_back(hwnd);
            return TRUE;
        },
        (LPARAM)&list);
    std::ranges::stable_partition(list, [](HWND h) { return !IsSecondary(h); });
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

UINT RunMsg() {
    static UINT msg = RegisterWindowMessageW(L"MemoryClean_Run");
    return msg;
}

// An auto-hiding taskbar stays out while the window is open on it, as it does for
// Windows' own tray windows: the tray's hide check (timer 2, as TrayUI::_SetAutoHideTimer
// sets it) skips its ticks then. While the taskbar is in front Windows keeps it out by
// itself, so those ticks go on.
constexpr UINT_PTR kTrayHideTimer = 2;
HWND g_holdTaskbar;  // taskbar thread

LRESULT CALLBACK TaskbarSubclass(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, DWORD_PTR) {
    if (msg == WM_TIMER && wParam == kTrayHideTimer && hwnd == g_holdTaskbar && GetForegroundWindow() != hwnd)
        return 0;
    if (msg == RunMsg() && lParam) {
        try {
            (*(std::function<void()>*)lParam)();
        } catch (...) {
            Wh_Log(L"taskbar work failed: %08X", winrt::to_hresult());
        }
        return 0;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

HWND g_subclassed;

// Holds `taskbar` out (null lets go). Called on the taskbar thread.
void HoldTaskbar(HWND taskbar) {
    if (g_holdTaskbar == taskbar) return;
    if (g_holdTaskbar && g_holdTaskbar != g_subclassed)
        WindhawkUtils::RemoveWindowSubclassFromAnyThread(g_holdTaskbar, TaskbarSubclass);
    g_holdTaskbar = nullptr;
    if (taskbar && (taskbar == g_subclassed ||
                    WindhawkUtils::SetWindowSubclassFromAnyThread(taskbar, TaskbarSubclass, 0)))
        g_holdTaskbar = taskbar;
}

// Runs `work` on the window's thread and waits for it.
bool RunOn(HWND hwnd, std::function<void()> work) {
    if (!hwnd) return false;
    if (g_subclassed != hwnd) {
        if (g_subclassed) WindhawkUtils::RemoveWindowSubclassFromAnyThread(g_subclassed, TaskbarSubclass);
        g_subclassed = nullptr;
        if (!WindhawkUtils::SetWindowSubclassFromAnyThread(hwnd, TaskbarSubclass, 0)) return false;
        g_subclassed = hwnd;
    }
    SendMessageW(hwnd, RunMsg(), 0, (LPARAM)&work);
    return true;
}

winrt::Windows::System::DispatcherQueue g_queue{nullptr};  // the taskbar thread's, set there

// Runs `work` on the taskbar thread later, from any thread.
bool Post(std::function<void()> work) {
    auto queue = g_queue;
    if (g_unloading || !queue) return false;
    g_pending++;
    bool queued = false;
    try {
        queued = queue.TryEnqueue([work = std::move(work)]() mutable {
            if (!g_unloading) {
                try {
                    work();
                } catch (...) {
                    Wh_Log(L"posted work failed: %08X", winrt::to_hresult());
                }
            }
            work = nullptr;  // what it holds (revokers among them) goes while the unload still waits
            g_pending--;
        });
    } catch (...) {
    }
    if (!queued) g_pending--;
    return queued;
}

// A worker thread the unload waits for.
void Worker(std::function<void()> work) {
    g_pending++;
    std::thread([work = std::move(work)] {
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        try {
            work();
        } catch (...) {
            Wh_Log(L"worker failed");
        }
        if (SUCCEEDED(co)) CoUninitialize();
        g_pending--;
    }).detach();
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
        L"system", L"registry", L"memcompression", L"smss.exe", L"csrss.exe", L"wininit.exe", L"winlogon.exe",
        L"services.exe", L"lsass.exe", L"lsaiso.exe", L"svchost.exe", L"dwm.exe", L"fontdrvhost.exe", L"sihost.exe",
        L"explorer.exe", L"taskhostw.exe", L"ctfmon.exe", L"memorycleanhost.exe", L"memorycleanhelper.exe",
        L"securityhealthservice.exe", L"msmpeng.exe", L"audiodg.exe", L"conhost.exe", L"runtimebroker.exe",
        L"startmenuexperiencehost.exe", L"shellexperiencehost.exe", L"searchhost.exe", L"textinputhost.exe",
        L"lockapp.exe", L"logonui.exe", L"userinit.exe", L"dllhost.exe", L"smartscreen.exe",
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
    int killed = 0;
};

// Worker thread. The helper's result for `id`, or false while the file holds none.
bool ReadHelperResult(const std::wstring& id, HelperResult& result) {
    auto o = ParseObject(ReadText(DataDir() + L"\\" + kResultFile, 64 * 1024));
    if (!o || o->GetNamedString(L"id", L"") != id) return false;
    result.ran = true;
    result.ok = o->GetNamedBoolean(L"ok", false);
    result.error = o->GetNamedString(L"error", L"");
    result.killed = int(o->GetNamedNumber(L"killed", 0));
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

// Worker thread: the bundled helper with "--install" or "--uninstall", elevated (one UAC prompt).
bool RunElevated(PCWSTR verbArg) {
    std::wstring exe = ModuleDir() + L"\\" + kHelperExe;
    SHELLEXECUTEINFOW info{sizeof(info)};
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    info.lpVerb = L"runas";
    info.lpFile = exe.c_str();
    info.lpParameters = verbArg;
    info.nShow = SW_HIDE;
    if (!ShellExecuteExW(&info) || !info.hProcess) {
        Wh_Log(L"helper %s not started: %u", verbArg, GetLastError());
        return false;
    }
    WaitForSingleObject(info.hProcess, 120000);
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
void OnKilled(const std::wstring& name, int killed, int left, int blocked, uint64_t freed, bool cancelled);

// Without the helper: the working sets of this user's programs this process may trim.
void TrimOwnWorkingSets(const std::vector<std::wstring>& exclude) {
    std::vector<BYTE> buffer;
    for (auto& p : Snapshot(buffer)) {
        if (p.pid == GetCurrentProcessId() || std::ranges::find(exclude, Lower(p.name)) != exclude.end()) continue;
        if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_QUOTA, FALSE, p.pid)) {
            EmptyWorkingSet(h);
            CloseHandle(h);
        }
    }
}

void StartClean(unsigned areas) {
    if (g_cleaning.exchange(true)) return;
    std::vector<std::wstring> exclude = g_prefs.exclude;
    bool helper = g_helper == HelperState::kReady;
    Worker([areas, exclude, helper] {
        uint64_t before = ReadMem().used;
        bool ok = true, used = false;
        if (helper) {
            std::wstring id = NewId();
            auto r = RunHelper(Format(L"v%d clean %u %s", kHelperProtocol, areas, id.c_str()), id);
            used = r.ran;
            ok = r.ran && r.ok;
        }
        if (!used && (areas & kWorkingSets)) TrimOwnWorkingSets(exclude);
        Sleep(300);  // the counts settle
        uint64_t after = ReadMem().used;
        uint64_t freed = before > after ? before - after : 0;
        Wh_Log(L"cleaned %llu MB (helper %d, ok %d)", freed >> 20, used, ok);
        if (!Post([freed, used, ok] { OnCleaned(freed, used, ok); })) g_cleaning = false;
    });
}

struct KillTarget {
    DWORD pid;
    uint64_t created;
    uint64_t privateWs;
};

// "Close first": the windows get WM_CLOSE, then what is still running after 3 s ends,
// unless it shows a window of its own on top (a "save changes?" question).
// owner: the window a UAC prompt belongs to, the taskbar the add-on's window opened from.
void StartKill(const std::wstring& name, std::vector<KillTarget> targets, HWND owner) {
    bool helper = g_helper == HelperState::kReady;
    Worker([name, targets, helper, owner] {
        struct Open {
            KillTarget t;
            HANDLE h;
        };
        std::vector<Open> open;
        for (auto& t : targets) {
            HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, t.pid);
            if (h && ProcessCreated(h) == t.created)
                open.push_back({t, h});
            else if (h)
                CloseHandle(h);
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
        int killed = 0, blocked = 0;
        uint64_t freed = 0;
        std::wstring adminArg;
        size_t adminCount = 0;  // at most kMaxKillTargets: more would be refused as bad arguments,
                                // which reads as a helper too old for "--ask"
        for (auto& o : open) {
            if (WaitForSingleObject(o.h, 0) == WAIT_OBJECT_0) {
                killed++;
                freed += o.t.privateWs;
            } else if (asking.contains(o.t.pid)) {
                blocked++;
            } else if (HANDLE t = OpenProcess(PROCESS_TERMINATE, FALSE, o.t.pid)) {
                if (TerminateProcess(t, 1) && WaitForSingleObject(o.h, 2000) == WAIT_OBJECT_0) {
                    killed++;
                    freed += o.t.privateWs;
                }
                CloseHandle(t);
            } else if (GetLastError() == ERROR_ACCESS_DENIED && adminCount < kMaxKillTargets) {
                adminCount++;
                adminArg += Format(L"%s%lu:%016llx", adminArg.empty() ? L"" : L",", o.t.pid, o.t.created);
            }
        }
        bool cancelled = false;
        if (!adminArg.empty() && helper) {
            std::wstring id = NewId();
            auto r = AskHelper(Format(L"v%d kill %s ", kHelperProtocol, id.c_str()) + adminArg, id, owner, &cancelled);
            killed += r.killed;
        }
        int left = 0;
        for (auto& o : open) {
            if (WaitForSingleObject(o.h, 0) != WAIT_OBJECT_0) left++;
            CloseHandle(o.h);
        }
        Post([name, killed, left, blocked, freed, cancelled] { OnKilled(name, killed, left, blocked, freed, cancelled); });
    });
}

// ============================================================================
// The widget: a RAM module with the percent in it, before each taskbar's clock
// ============================================================================

// 25:18, the same width as the brightness add-on's monitor next to it.
constexpr double kW = 25, kH = 18;
constexpr double kStroke = 1.3, kPinW = 1.7;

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
uint32_t MeterColor(const Palette& c, int percent) {
    return percent >= kDangerPercent ? c.ramDanger : percent >= kWarnPercent ? c.ramWarn : c.ramInk;
}

// The number's size in box units: three digits get smaller.
double NumberSize(int percent) {
    return percent >= 100 ? 7.8 : 10;
}
constexpr PCWSTR kFont = L"Segoe UI, Malgun Gothic";  // Bloom's own pair
// Other Bloom add-ons in the tray find this one by name (the brightness add-on sits left of it).
constexpr PCWSTR kWidgetName = L"BloomAddon.memory-clean";

winrt::Windows::UI::Text::FontWeight Weight(int weight) {
    return {uint16_t(weight)};
}

// The ink of bold Segoe UI text, from DirectWrite: x from the text's left edge, y from
// its baseline (up is negative), and where the baseline sits under the line's top.
struct InkBox {
    double left, top, right, bottom, baseline;
};
// The icons show few texts (a number, in one of two sizes), so each is measured once and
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

// Event revokers: an element's handlers are revoked when these go, so a handler in this
// DLL never outlives it in XAML.
using Handlers = std::vector<std::shared_ptr<void>>;

template <class R>
void Hold(Handlers& handlers, R&& revoker) {
    handlers.push_back(std::make_shared<std::decay_t<R>>(std::forward<R>(revoker)));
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
}

// One drawing of an icon, used on the taskbar and in the settings.
struct MeterIcon {
    Meter meter = Meter::kMemory;
    wuxc::Canvas canvas{nullptr};
    wuxs::Rectangle body{nullptr}, fill{nullptr};
    std::vector<wuxs::Rectangle> pins;
    wuxc::TextBlock text{nullptr};
    double scale = 1;
    Handlers handlers;  // the canvas's

    void Build(Meter m, double s) {
        meter = m;
        scale = s;
        const Outline& o = OutlineOf(m);
        canvas = wuxc::Canvas();
        canvas.Width(kW * s);
        canvas.Height(kH * s);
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
        text.FontFamily(wuxm::FontFamily(kFont));
        text.FontWeight(winrt::Windows::UI::Text::FontWeights::Bold());
        inner.Children().Append(text);
        canvas.Children().Append(inner);
        // The pixel grid is known once the icon is on a taskbar.
        Hold(handlers, canvas.Loaded(winrt::auto_revoke, [t = text, m, s](auto&&, auto&&) { PlaceText(t, m, s); }));
    }

    static void PlaceText(const wuxc::TextBlock& t, Meter m, double s) {
        auto& b = OutlineOf(m).body;
        PlaceInk(t, b.x + b.w / 2, b.y + b.h / 2, s);
    }

    void Paint(int percent, IconStyle style, const Palette& c) {
        auto& b = OutlineOf(meter).body;
        uint32_t color = MeterColor(c, percent);
        auto brush = SharedBrush(color);
        body.Stroke(brush);
        for (auto& p : pins) p.Fill(brush);
        if (style == IconStyle::kLine) {
            fill.Visibility(wux::Visibility::Collapsed);
        } else {
            fill.Visibility(wux::Visibility::Visible);
            bool solid = style == IconStyle::kSolid;
            fill.Fill(SharedBrush(solid ? color : WithAlpha(color, 0x47)));
            wuxm::RectangleGeometry clip;
            clip.Rect({0, 0, float(solid ? b.w : b.w * std::clamp(percent, 0, 100) / 100.0), float(b.h)});
            fill.Clip(clip);
        }
        text.Text(std::to_wstring(percent));
        text.FontSize(NumberSize(percent));
        text.Foreground(SharedBrush(style == IconStyle::kSolid ? c.win : color));
        PlaceText(text, meter, scale);
    }
};

struct Widget {
    HWND taskbar = nullptr;
    wuxc::Grid root{nullptr};
    wuxc::StackPanel row{nullptr};
    std::vector<MeterIcon> icons;
    Show show{};
    std::vector<int> shown;  // the numbers drawn, one per icon
    IconStyle style{};
    const Palette* palette = nullptr;
    double grid = 0;   // the pixel grid the numbers were placed on
    std::wstring tip;  // the tooltip and name as last set
    bool hover = false;
    bool column = false;  // the icons stand one above the other, as in a tray that is a column
    Handlers handlers;  // root's
};
std::vector<std::unique_ptr<Widget>> g_widgets;  // taskbar thread
Mem g_mem;
int g_percent = 0;  // memory in use
int g_cpu = 0;      // the processor's use over the last refresh
void TogglePanel(Widget& w);
void OnShowChanged();

int PercentOf(Meter m) {
    return m == Meter::kCpu ? g_cpu : g_percent;
}

std::wstring TipOf(Meter m) {
    if (m == Meter::kCpu) return Format(T(L"CPU %d %%", L"CPU %d%%"), g_cpu);
    return Format(T(L"메모리 %d %% · %s / %s GB", L"Memory %d%% · %s / %s GB"), g_percent, Gb(g_mem.used).c_str(),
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
    constexpr double kCell = 32, kPad = (kCell - kH) / 2;
    w.row.Orientation(column ? wuxc::Orientation::Vertical : wuxc::Orientation::Horizontal);
    w.row.Spacing(column ? kCell - kH : 15);
    w.row.HorizontalAlignment(column ? wux::HorizontalAlignment::Center : wux::HorizontalAlignment::Stretch);
    w.root.Padding(column ? wux::Thickness{5, kPad, 5, kPad} : wux::Thickness{5, 4, 5, 4});
    Wh_Log(L"widget on %p laid out %s", w.taskbar, column ? L"in a column" : L"in a row");
    return true;
}

// The pixel grid the widget is on: PlaceInk puts the numbers on whole pixels of it.
double GridOf(const Widget& w) {
    auto root = w.root.XamlRoot();
    return root ? root.RasterizationScale() : 0;
}

uint32_t HoverFill(const Widget& w) {
    return w.hover ? 0x2E7F7F7F : 0;
}

// The tooltip and the name read out, set only when their text changed.
void ShowTip(Widget& w) {
    std::wstring tip;
    for (auto& icon : w.icons) tip += (tip.empty() ? L"" : L"\n") + TipOf(icon.meter);
    if (tip == w.tip) return;
    wuxc::ToolTipService::SetToolTip(w.root, box_value(tip));
    wux::Automation::AutomationProperties::SetName(w.root, tip);
    w.tip = std::move(tip);
}

// Draws what changed: an icon whose number is no longer the one drawn, or every icon when
// the style, the palette or the pixel grid changed or `force` says so. A tick that changes
// nothing ends at the first check, before anything is laid out or made.
void PaintWidget(Widget& w, bool force = false) {
    const Palette& c = PaletteFor(w.root);
    if (w.icons.empty() || w.show != g_prefs.show) {
        w.icons.clear();  // their handlers first
        w.row.Children().Clear();
        for (Meter m : MetersOf(g_prefs.show)) {
            w.icons.emplace_back().Build(m, 1.0);
            w.row.Children().Append(w.icons.back().canvas);
        }
        w.show = g_prefs.show;
        w.shown.assign(w.icons.size(), -1);
        force = true;
    }
    bool all = force || w.style != g_prefs.icon || w.palette != &c;
    bool any = all;
    for (size_t i = 0; !any && i < w.icons.size(); i++) any = w.shown[i] != PercentOf(w.icons[i].meter);
    if (!any) return;
    LayoutWidget(w);
    // On another pixel grid every number is placed again, as when all were drawn each time.
    double grid = GridOf(w);
    if (grid != w.grid) all = true;
    w.grid = grid;
    w.style = g_prefs.icon;
    w.palette = &c;
    for (size_t i = 0; i < w.icons.size(); i++) {
        int percent = PercentOf(w.icons[i].meter);
        if (!all && w.shown[i] == percent) continue;
        w.icons[i].Paint(percent, g_prefs.icon, c);
        w.shown[i] = percent;
    }
    if (all) w.root.Background(SharedBrush(HoverFill(w)));
    ShowTip(w);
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
    w.root.Background(SharedBrush(HoverFill(w)));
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
    w->root.Padding({5, 4, 5, 4});
    w->root.Margin({2, 0, 2, 0});
    w->root.CornerRadius({6, 6, 6, 6});
    w->root.VerticalAlignment(wux::VerticalAlignment::Center);
    w->root.Background(Brush(0));
    w->row = wuxc::StackPanel();
    w->row.Orientation(wuxc::Orientation::Horizontal);
    // Two icons stand as far apart as two tray icons: the 15 between the brightness add-on's
    // icon (6 + 2) and this widget's (2 + 5).
    w->row.Spacing(15);
    w->root.Children().Append(w->row);
    Widget* raw = w.get();
    auto& h = w->handlers;
    Hold(h, w->root.PointerEntered(winrt::auto_revoke, [raw](auto&&, auto&&) { HoverWidget(*raw, true); }));
    Hold(h, w->root.PointerExited(winrt::auto_revoke, [raw](auto&&, auto&&) { HoverWidget(*raw, false); }));
    Hold(h, w->root.Tapped(winrt::auto_revoke, [raw](auto&&, wux::Input::TappedRoutedEventArgs const& args) {
        args.Handled(true);
        TogglePanel(*raw);
    }));
    Hold(h, w->root.RightTapped(winrt::auto_revoke, [](auto&&, wux::Input::RightTappedRoutedEventArgs const& args) {
        args.Handled(true);
        SwitchMeter();
    }));
    Hold(h, w->root.ContextRequested(winrt::auto_revoke,
                                     [](auto&&, wux::Input::ContextRequestedEventArgs const& args) { args.Handled(true); }));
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

// Bits 0-7 memory use, 8-15 CPU use, 16-17 the icon style, 24 set while this runs.
// `gone`: taken off, as the add-on stops. Taskbar thread.
void PublishFigures(bool gone = false) {
    HWND primary = gone ? nullptr : PrimaryTray();
    ULONG_PTR value = primary ? ULONG_PTR(1) << 24 | ULONG_PTR(int(g_prefs.icon)) << 16 |
                                    ULONG_PTR(std::clamp(g_cpu, 0, 100)) << 8 |
                                    ULONG_PTR(std::clamp(g_percent, 0, 100))
                              : 0;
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
}


// ============================================================================
// Parts: Bloom-style buttons, segments, keys, switch, number box, panels
// ============================================================================

constexpr double kInner = 326;  // the window's 348 less its border and padding

const Palette* g_c = &kDark;  // the palette the open window is drawn with

constexpr PCWSTR kGlyphSettings = L"\uE713",
                 kGlyphBack = L"\uE72B",
                 kGlyphPower = L"\uE7E8",
                 kGlyphLock = L"\uE72E",
                 kGlyphShield = L"\uEA18",
                 kGlyphClose = L"\uE711",
                 kGlyphAdd = L"\uE710",
                 kGlyphSearch = L"\uE721",
                 kGlyphCheck = L"\uE73E",
                 kGlyphChevron = L"\uE76C",
                 kGlyphWarn = L"\uE7BA",
                 kGlyphAuto = L"\uE916",
                 kGlyphBlock = L"\uE8F8";

wuxc::TextBlock Text(const std::wstring& s, double size, uint32_t color, int weight = 400) {
    wuxc::TextBlock t;
    t.Text(s);
    t.FontFamily(wuxm::FontFamily(kFont));
    t.FontSize(size);
    t.Foreground(Brush(color));
    if (weight != 400) t.FontWeight(Weight(weight));
    t.TextTrimming(wux::TextTrimming::CharacterEllipsis);
    t.VerticalAlignment(wux::VerticalAlignment::Center);
    return t;
}

wuxc::TextBlock Wrapped(const std::wstring& s, double size, uint32_t color) {
    auto t = Text(s, size, color);
    t.TextWrapping(wux::TextWrapping::Wrap);
    t.TextTrimming(wux::TextTrimming::None);
    return t;
}

// A glyph from Segoe Fluent Icons (Segoe MDL2 Assets on older systems).
wuxc::TextBlock Glyph(PCWSTR glyph, double size, uint32_t color) {
    wuxc::TextBlock t;
    t.Text(glyph);
    t.FontFamily(wuxm::FontFamily(L"Segoe Fluent Icons, Segoe MDL2 Assets"));
    t.FontSize(size);
    t.Foreground(Brush(color));
    t.VerticalAlignment(wux::VerticalAlignment::Center);
    t.HorizontalAlignment(wux::HorizontalAlignment::Center);
    return t;
}

// The clean button's mark: two four-pointed stars.
wux::FrameworkElement Sparkle(uint32_t color) {
    wuxc::Canvas canvas;
    canvas.Width(14);
    canvas.Height(14);
    canvas.VerticalAlignment(wux::VerticalAlignment::Center);
    auto star = [&](double cx, double cy, double r, double in) {
        wuxs::Polygon polygon;
        wuxm::PointCollection points;
        for (int i = 0; i < 8; i++) {
            double a = i * 3.14159265358979 / 4 - 3.14159265358979 / 2, d = i % 2 ? in : r;
            points.Append({float(cx + d * cos(a)), float(cy + d * sin(a))});
        }
        polygon.Points(points);
        polygon.Fill(Brush(color));
        canvas.Children().Append(polygon);
    };
    star(5.5, 5.5, 5.2, 1.2);
    star(11, 11, 2.8, 0.7);
    return canvas;
}

wuxc::Border Box(double radius, uint32_t background) {
    wuxc::Border b;
    b.CornerRadius({radius, radius, radius, radius});
    b.Background(Brush(background));
    return b;
}

// ---- the Dew look's faces -----------------------------------------------------------

// `def` in the default look, `dew` in the Dew look.
double Pick(const Palette& c, double def, double dew) {
    return c.dew ? dew : def;
}

wux::Thickness Pick(const Palette& c, wux::Thickness def, wux::Thickness dew) {
    return c.dew ? dew : def;
}

// The corner of a control `height` tall: `def` in the default look; in the Dew look a
// capsule's up to kDewCapsuleMax and a module's above it.
double ControlRadius(const Palette& c, double def, double height) {
    return !c.dew ? def : height <= kDewCapsuleMax ? height / 2 : kDewModule;
}

// The window's content width: 326, or in the Dew look what its glass leaves kDewGap inside
// the line and the rim.
double Inner(const Palette& c) {
    return c.dew ? 348 - 2 * (1 + kDewGap) : kInner;
}

// A brush that runs down an element through `stops` (place 0 to 1, colour).
wuxm::Brush Downward(std::initializer_list<std::pair<double, uint32_t>> stops) {
    wuxm::LinearGradientBrush brush;
    brush.StartPoint({0, 0});
    brush.EndPoint({0, 1});
    for (auto [place, argb] : stops) {
        wuxm::GradientStop stop;
        stop.Offset(place);
        stop.Color(Brush(argb).Color());
        brush.GradientStops().Append(stop);
    }
    return brush;
}

// Makes `face` a face of the Dew look: `fill` with a 1 px line along its top (`top`: a
// light on a raised face, a shade over a well) and along its bottom (`low`, none by
// default), the fill reaching under both.
void Face(const wuxc::Border& face, uint32_t fill, uint32_t top, uint32_t low = 0) {
    face.Background(Brush(fill));
    face.BorderThickness({0, 1, 0, 1});
    face.BorderBrush(Downward({{0, top}, {0.5, top}, {0.5, low}, {1, low}}));
    face.BackgroundSizing(wuxc::BackgroundSizing::OuterBorderEdge);
}

// A panel's box: w5, radius 12. In the Dew look a module, raised on the glass.
wuxc::Border ModuleBox(const Palette& c) {
    auto box = Box(12, Ink(c, 5));
    if (c.dew) Face(box, c.dew->mod, c.dew->lift);
    return box;
}

// A list on the page: as it is, or in the Dew look inside a module with its rows kDewGap in.
wux::UIElement Listed(const Palette& c, const wux::UIElement& list) {
    if (!c.dew) return list;
    auto box = ModuleBox(c);
    box.Padding({kDewGap, kDewGap - 1, kDewGap, kDewGap - 1});
    box.MinHeight(52);
    box.Child(list);
    return box;
}

wuxc::StackPanel HStack(double spacing) {
    wuxc::StackPanel s;
    s.Orientation(wuxc::Orientation::Horizontal);
    s.Spacing(spacing);
    return s;
}

wuxc::StackPanel VStack(double spacing) {
    wuxc::StackPanel s;
    s.Spacing(spacing);
    return s;
}

wux::GridLength Px(double v) {
    return {v, wux::GridUnitType::Pixel};
}

// Columns: > 0 pixels, 0 auto, < 0 star.
wuxc::Grid Columns(std::initializer_list<double> widths, double spacing) {
    wuxc::Grid g;
    g.ColumnSpacing(spacing);
    for (double w : widths) {
        wuxc::ColumnDefinition col;
        col.Width(w > 0 ? Px(w) : w == 0 ? wux::GridLengthHelper::Auto() : wux::GridLength{-w, wux::GridUnitType::Star});
        g.ColumnDefinitions().Append(col);
    }
    return g;
}

template <class E>
E InColumn(E e, int column) {
    wuxc::Grid::SetColumn(e, column);
    return e;
}

// Handlers of the window's elements, revoked when the page is rebuilt or the window
// closes: a handler holding its own element would otherwise keep it alive for good.
Handlers g_keep;

template <class R>
void Keep(R&& revoker) {
    Hold(g_keep, std::forward<R>(revoker));
}

// Drops the page's handlers once the event that asked for it has finished.
void ReleaseHandlers() {
    if (g_keep.empty()) return;
    auto old = std::make_shared<std::vector<std::shared_ptr<void>>>(std::move(g_keep));
    g_keep.clear();
    if (!Post([old] { old->clear(); })) old->clear();
}

template <class E, class F>
void OnClick(const E& e, F&& action) {
    Keep(e.Tapped(winrt::auto_revoke, [action = std::forward<F>(action)](auto&&, wux::Input::TappedRoutedEventArgs const& args) {
        args.Handled(true);
        action();
    }));
}

template <class E, class In, class Out>
void OnHover(const E& e, In&& enter, Out&& leave) {
    Keep(e.PointerEntered(winrt::auto_revoke, [enter = std::forward<In>(enter)](auto&&, auto&&) { enter(); }));
    Keep(e.PointerExited(winrt::auto_revoke, [leave = std::forward<Out>(leave)](auto&&, auto&&) { leave(); }));
}

// ---- buttons ------------------------------------------------------------------------

enum class Kind { kSolid, kGhost, kOutline, kDanger };

struct Button {
    wuxc::Border root{nullptr};
    wuxc::TextBlock glyph{nullptr}, label{nullptr};
};

// Height 32 (28 small), radius 8. An empty label makes a 28 square icon button. In the Dew
// look a capsule, raised unless it is a ghost; an outlined one is raised like a solid one.
Button MakeButton(Kind kind, PCWSTR glyph, const std::wstring& label, bool small, std::function<void()> action) {
    const Palette& c = *g_c;
    const DewInk* dew = c.dew;
    if (dew && kind == Kind::kOutline) kind = Kind::kSolid;
    Button b;
    bool iconOnly = label.empty();
    double height = iconOnly || small ? 28 : 32, side = (small ? 10.0 : 12.0) + Pick(c, 0, 2);
    b.root = Box(ControlRadius(c, 8, height), 0);
    b.root.Height(height);
    if (iconOnly) b.root.Width(28);
    else b.root.Padding({side, 0, side, 0});
    uint32_t text = kind == Kind::kGhost ? c.muted : kind == Kind::kDanger ? (dew ? kOnSel : 0xFFFFFFFF) : c.fg;
    uint32_t bg = kind == Kind::kSolid ? c.btn : kind == Kind::kDanger ? c.dangerBtn : 0;
    uint32_t hover = kind == Kind::kSolid ? c.btnHover : kind == Kind::kDanger ? c.dangerBtn : Ink(c, 8);
    b.root.Background(Brush(bg));
    if (dew) {
        if (kind == Kind::kDanger) Face(b.root, bg, dew->selTop, dew->selLow);
        else if (kind == Kind::kSolid)
            Face(b.root, bg, dew->lift, small ? dew->smallLow : 0);
    } else if (kind == Kind::kOutline || (kind == Kind::kSolid && &c == &kLight)) {
        b.root.BorderThickness({1, 1, 1, 1});
        b.root.BorderBrush(Brush(Ink(c, kind == Kind::kOutline ? 25 : 10)));
    }
    auto content = HStack(6);
    content.HorizontalAlignment(wux::HorizontalAlignment::Center);
    content.VerticalAlignment(wux::VerticalAlignment::Center);
    if (glyph) {
        b.glyph = Glyph(glyph, small ? 12 : 14, text);
        content.Children().Append(b.glyph);
    }
    if (!iconOnly) {
        b.label = Text(label, small ? 12 : 13, text, 500);
        content.Children().Append(b.label);
    }
    b.root.Child(content);
    auto root = b.root;
    auto parts = b;
    OnHover(
        b.root,
        [root, parts, hover, kind, cp = &c] {
            root.Background(Brush(hover));
            if (kind == Kind::kDanger) root.Opacity(0.9);
            if (kind == Kind::kGhost) {
                if (parts.glyph) parts.glyph.Foreground(Brush(cp->fg));
                if (parts.label) parts.label.Foreground(Brush(cp->fg));
            }
        },
        [root, parts, bg, text] {
            root.Background(Brush(bg));
            root.Opacity(1);
            if (parts.glyph) parts.glyph.Foreground(Brush(text));
            if (parts.label) parts.label.Foreground(Brush(text));
        });
    OnClick(b.root, std::move(action));
    return b;
}

// ---- segments -------------------------------------------------------------------------

struct Segment {
    struct State {
        std::vector<wuxc::Border> items;
        std::vector<wuxc::TextBlock> labels;
        int on = 0;
    };
    std::shared_ptr<State> s;
    wuxc::Border root{nullptr};

    void Select(int index) {
        const Palette& c = *g_c;
        s->on = index;
        for (size_t i = 0; i < s->items.size(); i++) {
            bool sel = int(i) == index;
            s->items[i].Background(Brush(sel ? (c.dew ? c.dew->segOn : Ink(c, 15)) : 0));
            if (c.dew) {  // the chosen item stands over a shade along its bottom
                uint32_t shade = sel ? c.dew->onShade : 0;
                s->items[i].BorderBrush(Downward({{0, 0}, {0.5, 0}, {0.5, shade}, {1, shade}}));
            }
            s->labels[i].Foreground(Brush(sel ? c.fg : Quiet(c)));
        }
    }

    // An item that is not the chosen one: faint, or in the Dew look a step quieter than the words.
    static uint32_t Quiet(const Palette& c) {
        return c.dew ? c.muted : c.faint;
    }
};

// w5 track, radius 8, 2 inside; items radius 6, 12 px 500. `fill` spreads the items evenly.
// In the Dew look the track is a capsule well and the chosen item a lighter capsule in it.
Segment MakeSegment(std::initializer_list<std::wstring> names, bool fill, double height, int on,
                    std::function<void(int)> picked) {
    const Palette& c = *g_c;
    Segment seg;
    seg.s = std::make_shared<Segment::State>();
    seg.root = Box(ControlRadius(c, 8, height + 4), Ink(c, 5));
    seg.root.Padding({2, 2, 2, 2});
    if (c.dew) {
        Face(seg.root, c.dew->seg, c.dew->wellShade);
        seg.root.Padding({2, 1, 2, 1});  // with the face's two lines, 2 as before
    }
    wuxc::Grid row;
    row.ColumnSpacing(2);
    int i = 0;
    for (auto& name : names) {
        wuxc::ColumnDefinition col;
        col.Width(fill ? wux::GridLength{1, wux::GridUnitType::Star} : wux::GridLengthHelper::Auto());
        row.ColumnDefinitions().Append(col);
        auto item = Box(ControlRadius(c, 6, height), 0);
        item.Height(height);
        item.Padding({Pick(c, 10, 14), 0, Pick(c, 10, 14), 0});
        if (c.dew) Face(item, 0, 0);  // the chosen one's shade is set by Select
        auto label = Text(name, 12, c.faint, 500);
        label.HorizontalAlignment(wux::HorizontalAlignment::Center);
        item.Child(label);
        wuxc::Grid::SetColumn(item, i);
        row.Children().Append(item);
        seg.s->items.push_back(item);
        seg.s->labels.push_back(label);
        auto state = seg.s;
        OnHover(
            item, [label, cp = &c] { label.Foreground(Brush(cp->fg)); },
            [label, state, i, cp = &c] { label.Foreground(Brush(state->on == i ? cp->fg : Segment::Quiet(*cp))); });
        OnClick(item, [seg, i, picked] {
            auto copy = seg;
            copy.Select(i);
            picked(i);
        });
        i++;
    }
    seg.root.Child(row);
    seg.Select(on);
    return seg;
}

// ---- keys: on = filled with a check, off = outline only ---------------------------
// In the Dew look a capsule: raised while off, the chosen fill under kOnSel words while on.

wuxc::Border MakeKey(const std::wstring& label, bool on, std::function<void(bool)> changed) {
    const Palette& c = *g_c;
    auto key = Box(ControlRadius(c, 8, 28), 0);
    key.Height(28);
    auto content = HStack(6);
    content.VerticalAlignment(wux::VerticalAlignment::Center);
    auto check = Glyph(kGlyphCheck, 11, c.fg);
    auto text = Text(label, 12, c.faint, 500);
    content.Children().Append(check);
    content.Children().Append(text);
    key.Child(content);
    auto state = std::make_shared<bool>(on);
    auto paint = [key, check, text, state, cp = &c] {
        bool v = *state;
        if (const DewInk* dew = cp->dew) {
            Face(key, v ? dew->sel : cp->btn, v ? dew->selTop : dew->lift, v ? dew->selLow : 0);
            check.Foreground(Brush(kOnSel));
        } else {
            key.Background(Brush(v ? cp->btn : 0));
            key.BorderThickness({1, 1, 1, 1});
            key.BorderBrush(Brush(v ? (cp == &kLight ? Ink(*cp, 10) : 0) : Ink(*cp, 15)));
        }
        key.Padding({v ? 9.0 : 12.0, 0, 12, 0});
        check.Visibility(v ? wux::Visibility::Visible : wux::Visibility::Collapsed);
        text.Foreground(Brush(cp->dew ? (v ? kOnSel : cp->fg) : v ? cp->fg : cp->faint));
    };
    paint();
    OnHover(
        key, [key, state, cp = &c] { if (!*state) key.Background(Brush(cp->dew ? cp->btnHover : Ink(*cp, 5))); },
        [paint] { paint(); });
    OnClick(key, [state, paint, changed] {
        *state = !*state;
        paint();
        changed(*state);
    });
    return key;
}

// ---- the switch: 40 x 22, lit line inside and a lit knob when on ------------------

// The Dew look's switch: a 38 x 22 capsule, the accent while on, and a round knob that
// crosses it over its own shade. On an accent too close to the knob, the knob takes the
// accent's ink (knobOn).
wuxc::Border DewSwitch(bool on, std::function<void(bool)> changed) {
    const Palette& c = *g_c;
    auto track = Box(11, 0);
    track.Width(38);
    track.Height(22);
    wuxc::Canvas canvas;
    wuxs::Ellipse shade, knob;
    for (auto* e : {&shade, &knob}) {
        e->Width(18);
        e->Height(18);
        canvas.Children().Append(*e);
    }
    shade.Fill(Brush(c.dew->knobShade));
    wuxc::Canvas::SetTop(shade, 3);
    wuxc::Canvas::SetTop(knob, 2);
    track.Child(canvas);
    auto state = std::make_shared<bool>(on);
    auto paint = [track, shade, knob, state, cp = &c] {
        bool v = *state;
        track.Background(Brush(v ? cp->accent : cp->dew->off));
        knob.Fill(Brush(v ? cp->dew->knobOn : cp->dew->knob));
        for (auto& e : {shade, knob}) wuxc::Canvas::SetLeft(e, v ? 18 : 2);
    };
    paint();
    OnClick(track, [state, paint, changed] {
        *state = !*state;
        paint();
        changed(*state);
    });
    return track;
}

wuxc::Border MakeSwitch(bool on, std::function<void(bool)> changed) {
    const Palette& c = *g_c;
    if (c.dew) return DewSwitch(on, std::move(changed));
    auto track = Box(11, 0);
    track.Width(40);
    track.Height(22);
    track.BorderThickness({1, 1, 1, 1});
    wuxc::Canvas canvas;
    wuxs::Rectangle glowLine, line;
    for (auto* r : {&glowLine, &line}) {
        r->Fill(Brush(r == &line ? c.accent : WithAlpha(c.accent, 0x40)));
        r->RadiusX(1);
        r->RadiusY(1);
        canvas.Children().Append(*r);
    }
    line.Height(2);
    wuxc::Canvas::SetLeft(line, 6);
    wuxc::Canvas::SetTop(line, 9);
    glowLine.Height(6);
    wuxc::Canvas::SetLeft(glowLine, 4);
    wuxc::Canvas::SetTop(glowLine, 7);
    wuxs::Ellipse halo, knob;
    halo.Width(22);
    halo.Height(22);
    halo.Fill(Brush(WithAlpha(c.accent, 0x30)));
    halo.IsHitTestVisible(false);
    knob.Width(14);
    knob.Height(14);
    knob.StrokeThickness(1.5);
    wuxc::Canvas::SetTop(halo, -1);
    wuxc::Canvas::SetTop(knob, 3);
    canvas.Children().Append(halo);
    canvas.Children().Append(knob);
    track.Child(canvas);
    auto state = std::make_shared<bool>(on);
    auto paint = [track, line, glowLine, halo, knob, state, cp = &c] {
        bool v = *state;
        track.BorderBrush(Brush(Ink(*cp, v ? 15 : 25)));
        line.Width(v ? 18 : 0);
        glowLine.Width(v ? 22 : 0);
        halo.Visibility(v ? wux::Visibility::Visible : wux::Visibility::Collapsed);
        wuxc::Canvas::SetLeft(halo, v ? 17 : -1);
        wuxc::Canvas::SetLeft(knob, v ? 21 : 3);
        knob.Fill(Brush(v ? cp->accent : 0));
        knob.Stroke(Brush(v ? cp->accent : cp->faint));
    };
    paint();
    OnClick(track, [state, paint, changed] {
        *state = !*state;
        paint();
        changed(*state);
    });
    return track;
}

// ---- the number box: press to type, the wheel over it steps by 1 --------------------------

void StyleTextBox(const wuxc::TextBox& box, const Palette& c) {
    box.FontFamily(wuxm::FontFamily(kFont));
    box.FontSize(12);
    box.Padding({0, 0, 0, 0});
    box.MinWidth(0);
    box.MinHeight(0);
    box.BorderThickness({0, 0, 0, 0});
    box.VerticalAlignment(wux::VerticalAlignment::Center);
    box.IsSpellCheckEnabled(false);
    auto res = box.Resources();
    for (auto [key, argb] : std::initializer_list<std::pair<PCWSTR, uint32_t>>{
             {L"TextControlBackground", 0}, {L"TextControlBackgroundPointerOver", 0},
             {L"TextControlBackgroundFocused", 0}, {L"TextControlBorderBrush", 0},
             {L"TextControlBorderBrushPointerOver", 0}, {L"TextControlBorderBrushFocused", 0},
             {L"TextControlForeground", c.fg}, {L"TextControlForegroundPointerOver", c.fg},
             {L"TextControlForegroundFocused", c.fg}, {L"TextControlPlaceholderForeground", c.faint},
             {L"TextControlPlaceholderForegroundPointerOver", c.faint},
             {L"TextControlPlaceholderForegroundFocused", c.faint}, {L"TextControlSelectionHighlightColor", c.accent}})
        res.Insert(box_value(key), Brush(argb));
    res.Insert(box_value(L"TextControlThemeMinHeight"), box_value(0.0));
    res.Insert(box_value(L"TextControlThemeMinWidth"), box_value(0.0));
    res.Insert(box_value(L"TextControlThemePadding"), XamlBox(wux::Thickness{0, 0, 0, 0}));
    res.Insert(box_value(L"TextControlBorderThemeThickness"), XamlBox(wux::Thickness{0, 0, 0, 0}));
}

// w8 field, height 28, radius 8: the number, then its unit in the faint colour. In the Dew
// look a capsule well, sunk like a segment's ground: a place to type in, not one to press.
wuxc::Border NumberBox(int value, int lo, int hi, PCWSTR unit, std::function<void(int)> changed) {
    const Palette& c = *g_c;
    auto field = Box(ControlRadius(c, 8, 28), Ink(c, 8));
    field.Height(28);
    field.Padding({Pick(c, 10, 12), 0, Pick(c, 10, 12), 0});
    if (c.dew) {
        Face(field, c.dew->seg, c.dew->wellShade);
    } else {
        field.BorderThickness({1, 1, 1, 1});
        field.BorderBrush(Brush(0));
    }
    auto row = HStack(3);
    row.VerticalAlignment(wux::VerticalAlignment::Center);
    wuxc::TextBox box;
    StyleTextBox(box, c);
    int digits = hi >= 1000 ? 4 : hi >= 100 ? 3 : 2;
    box.Width(7.0 * digits);
    box.TextAlignment(wux::TextAlignment::Right);
    box.InputScope([] {
        wux::Input::InputScope scope;
        wux::Input::InputScopeName name;
        name.NameValue(wux::Input::InputScopeNameValue::Number);
        scope.Names().Append(name);
        return scope;
    }());
    box.Text(std::to_wstring(value));
    row.Children().Append(box);
    row.Children().Append(Text(unit, 12, c.faint));
    field.Child(row);
    auto current = std::make_shared<int>(value);
    auto set = [box, current, lo, hi, changed](int v) {
        v = std::clamp(v, lo, hi);
        box.Text(std::to_wstring(v));
        if (v == *current) return;
        *current = v;
        changed(v);
    };
    auto commit = [box, current, set] {
        std::wstring text(box.Text());
        wchar_t* end = nullptr;
        long v = wcstol(text.c_str(), &end, 10);
        set(end && end != text.c_str() ? int(v) : *current);
    };
    if (c.dew)
        OnHover(
            field, [field, cp = &c] { field.Background(Brush(cp->dew->thin)); },
            [field, cp = &c] { field.Background(Brush(cp->dew->seg)); });
    else
        OnHover(
            field, [field, cp = &c] { field.BorderBrush(Brush(Ink(*cp, 25))); }, [field] { field.BorderBrush(Brush(0)); });
    OnClick(field, [box] {
        box.Focus(wux::FocusState::Programmatic);
        box.SelectAll();
    });
    Keep(box.GotFocus(winrt::auto_revoke, [box](auto&&, auto&&) { box.SelectAll(); }));
    Keep(box.LostFocus(winrt::auto_revoke, [commit](auto&&, auto&&) { commit(); }));
    Keep(box.KeyDown(winrt::auto_revoke, [commit](auto&&, wux::Input::KeyRoutedEventArgs const& args) {
        if (args.Key() == winrt::Windows::System::VirtualKey::Enter) {
            args.Handled(true);
            commit();
        }
    }));
    Keep(field.PointerWheelChanged(winrt::auto_revoke, [field, current, set](auto&&, wux::Input::PointerRoutedEventArgs const& args) {
        args.Handled(true);
        int delta = args.GetCurrentPoint(field).Properties().MouseWheelDelta();
        if (delta) set(*current + (delta > 0 ? 1 : -1));
    }));
    return field;
}

// ---- panels, rows, section heads ----------------------------------------------------------

// A w5 panel, radius 12; its rows are parted by a w5 line. In the Dew look a module, the
// line between its rows 12 in from its sides.
wuxc::Border PanelOf(const std::vector<wux::FrameworkElement>& rows) {
    const Palette& c = *g_c;
    auto panel = ModuleBox(c);
    auto stack = VStack(0);
    for (size_t i = 0; i < rows.size(); i++) {
        wuxc::Border wrap;
        if (i && c.dew) {
            wuxs::Rectangle line;
            line.Height(1);
            line.Margin({12, 0, 12, 0});
            line.Fill(Brush(c.dew->div));
            stack.Children().Append(line);
        } else if (i) {
            wrap.BorderThickness({0, 1, 0, 0});
            wrap.BorderBrush(Brush(Ink(c, 5)));
        }
        wrap.Child(rows[i]);
        stack.Children().Append(wrap);
    }
    panel.Child(stack);
    return panel;
}

// Title (13, 500) with a quieter line under it, then controls at the right.
wuxc::Grid OptionRow(const wux::FrameworkElement& lead, const std::wstring& title, const std::wstring& sub,
                     const std::vector<wux::FrameworkElement>& right) {
    const Palette& c = *g_c;
    wuxc::Grid g;
    g.ColumnSpacing(12);
    g.Padding({12, 8, 12, 8});
    g.MinHeight(48);
    int column = 0;
    auto add = [&](const wux::FrameworkElement& e, bool star) {
        wuxc::ColumnDefinition col;
        col.Width(star ? wux::GridLength{1, wux::GridUnitType::Star} : wux::GridLengthHelper::Auto());
        g.ColumnDefinitions().Append(col);
        e.VerticalAlignment(wux::VerticalAlignment::Center);
        wuxc::Grid::SetColumn(e, column++);
        g.Children().Append(e);
    };
    if (lead) add(lead, false);
    auto texts = VStack(1);
    texts.Children().Append(Text(title, 13, c.fg, 500));
    if (!sub.empty()) texts.Children().Append(Wrapped(sub, 12, c.faint));
    add(texts, true);
    for (auto& e : right) add(e, false);
    return g;
}

wuxc::Grid SectionHead(const std::wstring& title, const std::wstring& end = {}) {
    const Palette& c = *g_c;
    auto g = Columns({-1, 0}, 8);
    g.Margin(Pick(c, {2, 16, 2, 6}, {12, 12, 12, 7}));
    g.Children().Append(Text(title, 12, c.muted, 600));
    if (!end.empty()) g.Children().Append(InColumn(Text(end, 12, c.faint), 1));
    return g;
}

wuxc::TextBlock Help(const std::wstring& s) {
    auto t = Wrapped(s, 12, g_c->faint);
    t.Margin(Pick(*g_c, {2, 6, 2, 0}, {12, 6, 12, 0}));
    return t;
}

struct Bar {
    wuxc::Grid track{nullptr};
    wuxc::Border fill{nullptr};
    double width = 0;
    void Set(double fraction, uint32_t color) {
        fill.Width(std::max(0.0, width * std::clamp(fraction, 0.0, 1.0)));
        fill.Background(Brush(color));
    }
};

// A w8 track (4 px, or 2 px thin) with the accent fill.
Bar MakeBar(double width, double height) {
    Bar bar;
    bar.width = width;
    bar.track = wuxc::Grid();
    bar.track.Width(width);
    bar.track.Height(height);
    bar.track.CornerRadius({height / 2, height / 2, height / 2, height / 2});
    bar.track.Background(Brush(g_c->dew ? g_c->dew->thin : Ink(*g_c, 8)));
    bar.track.HorizontalAlignment(wux::HorizontalAlignment::Left);
    bar.fill = wuxc::Border();
    bar.fill.HorizontalAlignment(wux::HorizontalAlignment::Left);
    bar.fill.CornerRadius({height / 2, height / 2, height / 2, height / 2});
    bar.track.Children().Append(bar.fill);
    return bar;
}

// A program's tile: its icon once loaded, else the first letter.
struct Tile {
    wuxc::Border root{nullptr};
    wuxc::Image image{nullptr};
    wuxc::TextBlock letter{nullptr};
};

Tile MakeTile(double size, double radius, const std::wstring& name) {
    const Palette& c = *g_c;
    Tile t;
    t.root = Box(radius, Ink(c, 8));
    t.root.Width(size);
    t.root.Height(size);
    wuxc::Grid inside;
    t.letter = Text(name.empty() ? L"?" : std::wstring(1, towupper(name[0])), size > 24 ? 12 : 11, c.fg, 600);
    t.letter.HorizontalAlignment(wux::HorizontalAlignment::Center);
    t.image = wuxc::Image();
    t.image.Width(size - 8);
    t.image.Height(size - 8);
    inside.Children().Append(t.letter);
    inside.Children().Append(t.image);
    t.root.Child(inside);
    return t;
}

// ---- the Dew window's shadows ---------------------------------------------------------
// They are drawn in a window of their own that lies around the flyout's: layered, so only
// the shadows show, and passed through by the mouse, so a press on a shadow reaches what
// is under it, the taskbar's buttons among them. Room for them inside the flyout would
// take those presses and could not reach over the taskbar at all. The window stands over
// the flyout's and is clear where the glass is, so the glass does not blur its own
// shadows into itself.

// This thread's XAML popup windows: flyouts and tooltips.
template <class F>
void EachPopupWindow(F&& each) {
    EnumThreadWindows(
        GetCurrentThreadId(),
        [](HWND window, LPARAM param) -> BOOL {
            wchar_t name[32];
            if (GetClassNameW(window, name, ARRAYSIZE(name)) && wcscmp(name, L"Xaml_WindowedPopupClass") == 0)
                (*static_cast<std::remove_reference_t<F>*>(reinterpret_cast<void*>(param)))(window);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(static_cast<void*>(&each)));
}

// The flyout's own window: the smallest of this thread's popup windows that can hold its
// content. XAML can make the window larger than what it holds: explorer's leaves room for a
// shadow, a little above the content, more beside it and most below.
HWND PopupWindowOf(const wux::FrameworkElement& content) {
    double scale = 1;
    try {
        if (auto root = content.XamlRoot()) scale = root.RasterizationScale();
    } catch (...) {
    }
    LONG width = std::lround(content.ActualWidth() * scale), height = std::lround(content.ActualHeight() * scale);
    HWND found = nullptr;
    LONG least = 0;
    EachPopupWindow([&](HWND window) {
        RECT r;
        if (!IsWindowVisible(window) || !GetWindowRect(window, &r) || r.right - r.left < width - 2 ||
            r.bottom - r.top < height - 2)
            return;
        LONG area = (r.right - r.left) * (r.bottom - r.top);
        if (found && area >= least) return;
        found = window;
        least = area;
    });
    return found;
}

// Whether `content` lies in the window at `r` on the screen, give or take a pixel of rounding,
// and then how far in from the window's edges (`inset`). Its place on the screen is its place
// in the taskbar's XAML root, which begins at the taskbar window's corner.
bool LiesIn(const wux::FrameworkElement& content, HWND taskbar, const RECT& r, RECT& inset) {
    RECT bar;
    try {
        auto root = content.XamlRoot();
        if (!root || !GetWindowRect(taskbar, &bar)) return false;
        double scale = root.RasterizationScale();
        auto box = content.TransformToVisual(nullptr).TransformBounds(
            {0, 0, float(content.ActualWidth()), float(content.ActualHeight())});
        RECT b{bar.left + std::lround(box.X * scale), bar.top + std::lround(box.Y * scale),
               bar.left + std::lround((box.X + box.Width) * scale),
               bar.top + std::lround((box.Y + box.Height) * scale)};
        if (b.left < r.left - 1 || b.top < r.top - 1 || b.right > r.right + 1 || b.bottom > r.bottom + 1) return false;
        inset = {std::max(b.left - r.left, 0L), std::max(b.top - r.top, 0L), std::max(r.right - b.right, 0L),
                 std::max(r.bottom - b.bottom, 0L)};
        return true;
    } catch (...) {
        return false;
    }
}

void CALLBACK ShadeMoved(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD);

struct DewShade {
    HWND window = nullptr, popup = nullptr;  // the shadows' window, and the flyout's, which it follows
    HWND taskbar = nullptr;                  // the flyout's, whose XAML root holds the bubble
    wux::FrameworkElement bubble{nullptr};   // the bubble, until it is found in the flyout's window
    RECT inset{};                            // then how far in from that window's edges it lies
    const DewInk* ink = nullptr;
    RECT drawn{};      // the flyout's window as the shadows were last laid around it
    double scale = 1;  // the flyout's pixels to a DIP
    HWINEVENTHOOK moves = nullptr;
    // They come in over kFadeMs once the window, which fades in itself, has begun to show:
    // before that they would stand around nothing.
    static constexpr double kFadeAfterMs = 110, kFadeMs = 170;
    BYTE alpha = 0;
    ULONGLONG shownAt = 0;
    winrt::Windows::System::DispatcherQueueTimer fade{nullptr};
    Handlers handlers;  // the fade's Tick

    DewShade() = default;
    DewShade(const DewShade&) = delete;
    DewShade& operator=(const DewShade&) = delete;
    ~DewShade() { Drop(); }

    // Once the flyout holding `content` has opened from `bar`.
    void Show(const wux::FrameworkElement& content, HWND bar, const DewInk& of) {
        Drop();
        popup = PopupWindowOf(content);
        if (!popup) {
            Wh_Log(L"no flyout window to lay the shadows around");
            return;
        }
        window =
            CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                            L"STATIC", nullptr, WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, nullptr, nullptr);
        if (!window) {
            Wh_Log(L"no shadow window: %u", GetLastError());
            return;
        }
        ink = &of;
        bubble = content;
        taskbar = bar;
        try {
            if (auto root = content.XamlRoot()) scale = root.RasterizationScale();
        } catch (...) {
        }
        moves = SetWinEventHook(EVENT_OBJECT_HIDE, EVENT_OBJECT_LOCATIONCHANGE, nullptr, ShadeMoved,
                                GetCurrentProcessId(), GetCurrentThreadId(), WINEVENT_OUTOFCONTEXT);
        shownAt = GetTickCount64();
        if (auto queue = g_queue) {
            fade = queue.CreateTimer();
            fade.Interval(std::chrono::milliseconds(16));
            Hold(handlers, fade.Tick(winrt::auto_revoke, [this](auto&&, auto&&) { Fade(); }));
            fade.Start();
        } else {
            alpha = 255;
        }
        Follow();
    }

    // The flyout's window moved, changed size or went.
    void Follow() {
        if (!window) return;
        RECT r;
        if (!IsWindowVisible(popup) || !GetWindowRect(popup, &r)) {
            ShowWindow(window, SW_HIDE);
            drawn = {};
            return;
        }
        if (EqualRect(&r, &drawn)) return;
        // As it opens the window can stand apart from the bubble until XAML moves it there.
        if (bubble) {
            if (!LiesIn(bubble, taskbar, r, inset)) return;
            bubble = nullptr;
        }
        Draw({r.left + inset.left, r.top + inset.top, r.right - inset.right, r.bottom - inset.bottom});
        drawn = r;
    }

    void Drop() {
        if (fade) fade.Stop();
        handlers.clear();
        fade = nullptr;
        if (moves) UnhookWinEvent(moves);
        if (window) DestroyWindow(window);
        moves = nullptr;
        window = popup = taskbar = nullptr;
        bubble = nullptr;
        inset = drawn = {};
        alpha = 0;
    }

private:
    void Fade() {
        double done = std::clamp((double(GetTickCount64() - shownAt) - kFadeAfterMs) / kFadeMs, 0.0, 1.0);
        alpha = BYTE(255 * done * done * (3 - 2 * done) + 0.5);
        if (window) {
            BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
            UpdateLayeredWindow(window, nullptr, nullptr, nullptr, nullptr, nullptr, 0, &blend, ULW_ALPHA);
        }
        if (done >= 1 && fade) fade.Stop();
    }

    // Both shadows of the bubble at `r` on the screen, whose glass lies a DIP inside
    // its dark line. A shadow is the glass's shape blurred: the wide one's corners are lost
    // in its blur, so it is the box's two blurred edges multiplied; the short one keeps the
    // corners, as the blur of the distance to the rounded box.
    void Draw(const RECT& r) {
        LONG width = r.right - r.left, height = r.bottom - r.top;
        // Their reach on each side: kDewReach of the wide one's blur, and no further than the
        // monitor's edge, so they do not lie on the next monitor.
        double reach = kDewWide.blur * kDewReach;
        RECT room{std::lround(reach * scale), std::lround((reach - kDewWide.down) * scale), std::lround(reach * scale),
                  std::lround((reach + kDewWide.down) * scale)};
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi)) {
            room.left = std::clamp(r.left - mi.rcMonitor.left, 0L, room.left);
            room.top = std::clamp(r.top - mi.rcMonitor.top, 0L, room.top);
            room.right = std::clamp(mi.rcMonitor.right - r.right, 0L, room.right);
            room.bottom = std::clamp(mi.rcMonitor.bottom - r.bottom, 0L, room.bottom);
        }
        SIZE size{width + room.left + room.right, height + room.top + room.bottom};
        BITMAPINFO info{};
        info.bmiHeader = {sizeof(BITMAPINFOHEADER), size.cx, -size.cy, 1, 32, BI_RGB};
        void* memory = nullptr;
        HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &memory, nullptr, 0);
        if (!bitmap) return;
        auto* bits = static_cast<uint32_t*>(memory);

        // The glass in the bitmap, as its middle, its half size less the corner, and the corner.
        double cx = room.left + width / 2.0, cy = room.top + height / 2.0, corner = kDewWindow * scale;
        double hx = width / 2.0 - scale - corner, hy = height / 2.0 - scale - corner;
        // How far a point is outside the glass moved `down`; negative inside it.
        auto outside = [&](double x, double y, double down) {
            double qx = std::abs(x - cx) - hx, qy = std::abs(y - cy - down) - hy;
            return std::hypot(std::max(qx, 0.0), std::max(qy, 0.0)) + std::min(std::max(qx, qy), 0.0) - corner;
        };
        // What a blur that fades over `blur` leaves of a shape `beyond` its edge.
        auto left = [](double beyond, double blur) {
            return 0.5 * std::erfc(beyond / (blur / 2 * 1.4142135623730951));
        };
        double wideBlur = kDewWide.blur * scale, footBlur = kDewFoot.blur * scale;
        std::vector<double> across(size.cx), along(size.cy);
        for (LONG x = 0; x < size.cx; x++)
            across[x] = left(std::abs(x + 0.5 - cx) - hx - corner, wideBlur) -
                        left(std::abs(x + 0.5 - cx) + hx + corner, wideBlur);
        for (LONG y = 0; y < size.cy; y++) {
            double from = y + 0.5 - cy - kDewWide.down * scale;
            along[y] = left(std::abs(from) - hy - corner, wideBlur) - left(std::abs(from) + hy + corner, wideBlur);
        }
        double wideAlpha = (ink->castWide >> 24) / 255.0, footAlpha = (ink->castFoot >> 24) / 255.0;
        double red = (ink->castWide >> 16 & 0xFF), green = (ink->castWide >> 8 & 0xFF), blue = (ink->castWide & 0xFF);
        for (LONG y = 0; y < size.cy; y++) {
            for (LONG x = 0; x < size.cx; x++) {
                double clear = std::clamp(outside(x + 0.5, y + 0.5, 0) + 0.5, 0.0, 1.0);  // 0 on the glass
                uint32_t pixel = 0;
                if (clear > 0) {
                    double wide = wideAlpha * across[x] * along[y];
                    double foot = footAlpha * left(outside(x + 0.5, y + 0.5, kDewFoot.down * scale), footBlur);
                    double a = (1 - (1 - wide) * (1 - foot)) * clear;
                    pixel = uint32_t(a * 255 + 0.5) << 24 | uint32_t(a * red + 0.5) << 16 |
                            uint32_t(a * green + 0.5) << 8 | uint32_t(a * blue + 0.5);
                }
                bits[y * size.cx + x] = pixel;
            }
        }

        HDC dc = CreateCompatibleDC(nullptr);
        HGDIOBJ old = SelectObject(dc, bitmap);
        POINT at{r.left - room.left, r.top - room.top}, source{};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
        UpdateLayeredWindow(window, nullptr, &at, &size, dc, &source, 0, &blend, ULW_ALPHA);
        SelectObject(dc, old);
        DeleteDC(dc);
        DeleteObject(bitmap);
        if (!IsWindowVisible(window))
            SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
};

// ============================================================================
// The window: [clean | programs] tabs and the settings, as a flyout under the widget
// ============================================================================

enum class Page { kClean, kPrograms, kSettings, kPick };

// Everything a row's drawing goes by (PaintRow): a row is drawn again only when this is no
// longer what was drawn.
struct RowLook {
    std::wstring name, cpuText, memText;
    size_t count = 0;  // how many processes the row stands for
    bool sortCpu = false, hot = false, confirm = false, hover = false, locked = false, busy = false, hung = false,
         admin = false;
    bool operator==(const RowLook&) const = default;
};

struct Row {
    std::wstring key;  // lower-case file name
    std::wstring name, path;
    std::vector<KillTarget> targets;
    uint64_t mem = 0;
    double cpu = -1;
    bool locked = false, admin = false, hung = false, iconAsked = false;
    bool hover = false, confirm = false, busy = false;
    std::optional<RowLook> painted;  // as PaintRow drew it last
    double barFraction = -1;         // as SetRowBar set the bar last; -1: not yet
    uint32_t barColor = 0;
    wuxc::Border root{nullptr};  // holds the line, or the question once "end" is pressed
    wuxc::Grid line{nullptr};
    wuxc::Border ask{nullptr};
    Tile tile, askTile;
    wuxc::TextBlock title{nullptr}, cpuText{nullptr}, memText{nullptr}, askText{nullptr}, yesText{nullptr};
    wuxc::StackPanel badges{nullptr};
    Bar bar;
    Button kill;
    wuxc::TextBlock lock{nullptr};
};

struct PanelState {
    HWND taskbar = nullptr;
    const Palette* c = &kDark;
    wuxc::Flyout flyout{nullptr};
    wuxc::Border bubble{nullptr}, headHost{nullptr}, pageHost{nullptr};
    Page page = Page::kClean;
    // clean page
    wuxc::TextBlock hero{nullptr}, heroSub{nullptr}, commitText{nullptr}, cacheText{nullptr};
    wuxc::TextBlock cpuHero{nullptr};  // the Dew look's processor module
    wuxc::TextBlock result{nullptr}, resultMark{nullptr}, autoEnd{nullptr}, exclEnd{nullptr}, noticeText{nullptr};
    Button cleanButton;
    wuxc::Border notice{nullptr};
    Bar big, commitBar, cacheBar, cpuBar;
    // programs page
    wuxc::StackPanel list{nullptr};
    wuxc::TextBlock foot{nullptr}, toast{nullptr}, colCpu{nullptr}, colMem{nullptr};
    wuxc::Border toastBox{nullptr};
    std::wstring filter;
    std::map<std::wstring, std::unique_ptr<Row>> rows;
    std::vector<std::wstring> order;
    std::vector<BYTE> buffer;
    std::unordered_map<DWORD, std::pair<uint64_t, uint64_t>> lastCpu;  // pid -> (created, cpu time)
    uint64_t lastCpuAt = 0;
    std::unordered_map<std::wstring, std::pair<std::wstring, std::wstring>> known;  // key -> (path, name)
    std::unordered_map<uint64_t, bool> admin;  // (pid ^ created) -> needs admin
    DewShade shade;                            // the Dew look's shadows, while the flyout is open
    Handlers flyoutHandlers;  // revoked first, while the flyout is still held
};
std::unique_ptr<PanelState> g_panel;

void CALLBACK ShadeMoved(HWINEVENTHOOK, DWORD, HWND window, LONG object, LONG, DWORD, DWORD) {
    if (object == OBJID_WINDOW && g_panel && window == g_panel->shade.popup) g_panel->shade.Follow();
}
uint64_t g_panelClosedAt = 0;
std::wstring g_toastText;

void ShowPage(Page page);
void RefreshClean();
void RefreshPrograms();
void DropIconJobs();

std::wstring BaseName(const std::wstring& file) {
    std::wstring s = file;
    if (Lower(s).ends_with(L".exe")) s.resize(s.size() - 4);
    if (!s.empty()) s[0] = towupper(s[0]);
    return s;
}

// ---- clean page -------------------------------------------------------------------

std::wstring Ago(uint64_t at) {
    uint64_t now = NowFiletime();
    uint64_t minutes = now > at ? (now - at) / (10'000'000ull * 60) : 0;
    if (minutes < 1) return T(L"방금", L"Just now");
    if (minutes < 60) return Format(T(L"%llu분 전", L"%llum ago"), minutes);
    if (minutes < 60 * 24) return Format(T(L"%llu시간 전", L"%lluh ago"), minutes / 60);
    return Format(T(L"%llu일 전", L"%llud ago"), minutes / (60 * 24));
}

void InstallHelper(bool remove) {
    if (g_helperBusy.exchange(true)) return;
    Worker([remove] {
        RunElevated(remove ? L"--uninstall" : L"--install");
        g_helper = HelperState::kUnknown;
        CheckHelper();
        g_helperBusy = false;
        Post([] {
            if (g_panel) ShowPage(g_panel->page);
        });
    });
}

// The top of the clean page: the memory in use as a big percent, what that is in GB beside
// it, and its bar.
void BuildHero(const wuxc::StackPanel& page) {
    auto& p = *g_panel;
    const Palette& c = *p.c;
    auto hero = HStack(10);
    hero.Margin({2, 16, 2, 8});
    p.hero = Text(L"", 26, c.fg, 500);
    p.hero.TextTrimming(wux::TextTrimming::None);
    p.hero.VerticalAlignment(wux::VerticalAlignment::Bottom);
    p.heroSub = Text(L"", 12, c.muted);
    p.heroSub.VerticalAlignment(wux::VerticalAlignment::Bottom);
    p.heroSub.Margin({0, 0, 0, 3});
    hero.Children().Append(p.hero);
    hero.Children().Append(p.heroSub);
    page.Children().Append(hero);
    p.big = MakeBar(kInner - 4, 4);
    p.big.track.Margin({2, 0, 2, 0});
    page.Children().Append(p.big.track);
}

// The same in the Dew look: memory and the processor as two modules side by side, each a
// big percent over its bar; memory's GB stand beside its name.
void BuildTiles(const wuxc::StackPanel& page) {
    auto& p = *g_panel;
    const Palette& c = *p.c;
    constexpr double kPad = 12;
    double width = (Inner(c) - kDewGap) / 2;
    auto tiles = Columns({-1, -1}, kDewGap);
    auto tile = [&](const std::wstring& name, wuxc::TextBlock& percent, wuxc::TextBlock* beside, Bar& bar, int column) {
        auto box = ModuleBox(c);
        box.Padding({kPad, 7, kPad, 10});
        auto stack = VStack(0);
        auto head = Columns({-1, 0}, 8);
        head.Children().Append(Text(name, 12, c.muted));
        if (beside) {
            *beside = Text(L"", 12, c.faint);
            head.Children().Append(InColumn(*beside, 1));
        }
        stack.Children().Append(head);
        percent = Text(L"", 26, c.fg);
        percent.TextTrimming(wux::TextTrimming::None);
        percent.Margin({0, 3, 0, 0});
        stack.Children().Append(percent);
        bar = MakeBar(width - 2 * kPad, 4);
        bar.track.Margin({0, 7, 0, 0});
        stack.Children().Append(bar.track);
        box.Child(stack);
        tiles.Children().Append(InColumn(box, column));
    };
    tile(T(L"메모리", L"Memory"), p.hero, &p.heroSub, p.big, 0);
    tile(L"CPU", p.cpuHero, nullptr, p.cpuBar, 1);
    page.Children().Append(tiles);
}

wux::UIElement BuildClean() {
    auto& p = *g_panel;
    const Palette& c = *p.c;
    auto page = VStack(0);

    if (c.dew) BuildTiles(page);
    else BuildHero(page);

    auto metric = [&](PCWSTR label, wuxc::TextBlock& value, Bar& bar) {
        auto box = VStack(6);
        box.Padding({12, 10, 12, 10});
        auto head = Columns({-1, 0}, 8);
        head.Children().Append(Text(label, 12, c.muted));
        value = Text(L"", 12, c.fg, 500);
        head.Children().Append(InColumn(value, 1));
        box.Children().Append(head);
        bar = MakeBar(Inner(c) - 24, 2);
        box.Children().Append(bar.track);
        return box;
    };
    auto metrics = PanelOf({metric(T(L"커밋 (페이지 파일 포함)", L"Committed (incl. page file)"), p.commitText, p.commitBar),
                            metric(T(L"시스템 캐시", L"System cache"), p.cacheText, p.cacheBar)});
    metrics.Margin({0, Pick(c, 14, kDewGap), 0, 0});
    page.Children().Append(metrics);

    // Without the helper only part of it runs: say so, with the way to get the rest.
    p.notice = ModuleBox(c);
    p.notice.Margin({0, Pick(c, 8, kDewGap), 0, 0});
    p.notice.Padding({12, 10, 10, 10});
    auto noticeRow = Columns({0, -1, 0}, 10);
    noticeRow.Children().Append(Glyph(kGlyphShield, 14, c.muted));
    p.noticeText = Wrapped(L"", 12, c.muted);
    noticeRow.Children().Append(InColumn(p.noticeText, 1));
    auto install = MakeButton(Kind::kSolid, nullptr, T(L"설치", L"Install"), true, [] { InstallHelper(false); });
    install.root.VerticalAlignment(wux::VerticalAlignment::Center);
    noticeRow.Children().Append(InColumn(install.root, 2));
    p.notice.Child(noticeRow);
    page.Children().Append(p.notice);

    p.cleanButton = MakeButton(Kind::kSolid, nullptr, T(L"지금 정리", L"Clean Now"), false, [] {
        if (g_cleaning) return;
        StartClean(g_prefs.areas);
        RefreshClean();
    });
    if (auto content = p.cleanButton.root.Child().try_as<wuxc::StackPanel>()) content.Children().InsertAt(0, Sparkle(c.fg));
    if (c.dew) {  // the window's main button: 40 tall, so a module's corner rather than a capsule's
        p.cleanButton.root.Height(40);
        p.cleanButton.root.CornerRadius({kDewModule, kDewModule, kDewModule, kDewModule});
    }
    p.cleanButton.root.Margin({0, Pick(c, 12, kDewGap), 0, 0});
    page.Children().Append(p.cleanButton.root);

    auto result = HStack(6);
    result.HorizontalAlignment(wux::HorizontalAlignment::Center);
    result.Margin({0, 8, 0, 0});
    p.resultMark = Glyph(kGlyphCheck, 12, c.ok);
    p.result = Text(L"", 12, c.faint);
    result.Children().Append(p.resultMark);
    result.Children().Append(p.result);
    page.Children().Append(result);

    wuxc::Border links;
    if (c.dew) {  // a module of their own, its rows kDewGap in
        links = ModuleBox(c);
        links.Margin({0, 8, 0, 0});
        links.Padding({kDewGap, kDewGap - 1, kDewGap, kDewGap - 1});
    } else {
        links.Margin({0, 12, 0, 0});
        links.Padding({0, 6, 0, 0});
        links.BorderThickness({0, 1, 0, 0});
        links.BorderBrush(Brush(Ink(c, 8)));
    }
    auto linkStack = VStack(0);
    auto link = [&](PCWSTR glyph, PCWSTR label, wuxc::TextBlock& end) {
        auto row = Box(8, 0);
        row.Height(32);
        row.Padding({8, 0, 8, 0});
        auto g = Columns({0, -1, 0}, 10);
        g.Children().Append(Glyph(glyph, 14, c.muted));
        g.Children().Append(InColumn(Text(label, 13, c.fg), 1));
        auto right = HStack(6);
        end = Text(L"", 12, c.faint);
        right.Children().Append(end);
        right.Children().Append(Glyph(kGlyphChevron, 10, c.faint));
        g.Children().Append(InColumn(right, 2));
        row.Child(g);
        OnHover(row, [row, cp = &c] { row.Background(Brush(Ink(*cp, 8))); }, [row] { row.Background(Brush(0)); });
        OnClick(row, [] { ShowPage(Page::kSettings); });
        linkStack.Children().Append(row);
    };
    link(kGlyphAuto, T(L"자동 정리", L"Auto cleanup"), p.autoEnd);
    link(kGlyphBlock, T(L"예외 프로그램", L"Excluded programs"), p.exclEnd);
    links.Child(linkStack);
    page.Children().Append(links);
    return page;
}

// A big percent: the number, a smaller and quieter % after it, and when `alert` a warning
// mark before it, all in the danger colour.
void ShowPercent(const wuxc::TextBlock& text, int percent, bool alert, const Palette& c) {
    text.Inlines().Clear();
    if (alert) {
        wux::Documents::Run mark;
        mark.Text(std::wstring(kGlyphWarn) + L" ");
        mark.FontFamily(wuxm::FontFamily(L"Segoe Fluent Icons, Segoe MDL2 Assets"));
        mark.FontSize(18);
        text.Inlines().Append(mark);
    }
    wux::Documents::Run number, unit;
    number.Text(std::to_wstring(percent));
    unit.Text(L"%");
    unit.FontSize(15);
    unit.Foreground(Brush(c.muted));
    text.Inlines().Append(number);
    text.Inlines().Append(unit);
    text.Foreground(Brush(alert ? c.dangerText : c.fg));
    text.FontWeight(Weight(alert ? 600 : c.dew ? 400 : 500));
}

void RefreshClean() {
    if (!g_panel || g_panel->page != Page::kClean || !g_panel->hero) return;
    auto& p = *g_panel;
    const Palette& c = *p.c;
    const Mem& m = g_mem;
    bool alert = m.percent >= kDangerPercent;
    ShowPercent(p.hero, g_percent, alert, c);
    p.heroSub.Text(c.dew ? Format(L"%s / %s GB", Gb(m.used).c_str(), Gb(m.total).c_str())
                         : Format(T(L"%s GB / %s GB 사용 중", L"%s GB / %s GB in use"), Gb(m.used).c_str(),
                                  Gb(m.total).c_str()));
    p.big.Set(m.percent / 100, BarColor(c, m.percent));
    if (p.cpuHero) {
        ShowPercent(p.cpuHero, g_cpu, false, c);
        p.cpuBar.Set(g_cpu / 100.0, c.accent);
    }
    double commit = m.commitLimit ? double(m.commit) / double(m.commitLimit) : 0;
    p.commitText.Text(Format(L"%s / %s GB", Gb(m.commit).c_str(), Gb(m.commitLimit).c_str()));
    p.commitBar.Set(commit, c.accent);
    p.cacheText.Text(Bytes(m.cache));
    p.cacheBar.Set(m.total ? double(m.cache) / double(m.total) : 0, c.accent);
    p.notice.Visibility(g_helper == HelperState::kMissing || g_helper == HelperState::kOld ? wux::Visibility::Visible
                                                                                            : wux::Visibility::Collapsed);
    p.noticeText.Text(g_helper == HelperState::kOld
                          ? T(L"관리자 도우미를 다시 설치해야 합니다.", L"The administrator helper needs to be reinstalled.")
                          : T(L"관리자 도우미가 없어 내 프로그램의 작업 집합만 비웁니다.",
                              L"Without the administrator helper, only working sets of your own apps are cleaned."));
    p.cleanButton.label.Text(g_cleaning ? T(L"정리 중…", L"Cleaning…") : T(L"지금 정리", L"Clean Now"));
    p.cleanButton.root.Opacity(g_cleaning ? 0.6 : 1.0);
    bool cleaned = g_prefs.lastCleanAt != 0;
    p.resultMark.Visibility(cleaned ? wux::Visibility::Visible : wux::Visibility::Collapsed);
    p.result.Text(cleaned ? Format(T(L"%s 정리 · %s 비움", L"Cleaned %s · Freed %s"), Ago(g_prefs.lastCleanAt).c_str(),
                                   Bytes(g_prefs.lastFreed).c_str())
                          : std::wstring(T(L"아직 정리하지 않음", L"Not cleaned yet")));
    if (g_prefs.autoPercentOn)
        p.autoEnd.Text(Format(T(L"%d %% 넘으면", L"Over %d%%"), g_prefs.autoPercent));
    else if (g_prefs.autoIntervalOn)
        p.autoEnd.Text(Format(T(L"%d분마다", L"Every %dm"), g_prefs.autoMinutes));
    else
        p.autoEnd.Text(T(L"꺼짐", L"Off"));
    p.exclEnd.Text(g_prefs.exclude.empty() ? std::wstring(T(L"없음", L"None"))
                                           : Format(T(L"%d개", L"%d"), int(g_prefs.exclude.size())));
}

// ---- programs page ---------------------------------------------------------------

constexpr double kColCpu = 44, kColMem = 58, kRowBar = 150;

void PaintRow(Row& r) {
    const Palette& c = *g_panel->c;
    bool sortCpu = g_prefs.sortCpu;
    bool hot = r.cpu >= 30;
    // The list is gone through every tick, and most rows read the same as the tick before.
    RowLook look{r.name,
                 r.cpu < 0 ? L"—" : r.cpu < 10 ? Format(L"%.1f %%", r.cpu) : Format(L"%.0f %%", r.cpu),
                 Bytes(r.mem),
                 r.targets.size(),
                 sortCpu,
                 hot,
                 r.confirm,
                 r.hover,
                 r.locked,
                 r.busy,
                 r.hung,
                 r.admin};
    if (r.painted && *r.painted == look) return;
    r.root.Child(r.confirm ? (wux::UIElement)r.ask : (wux::UIElement)r.line);
    r.line.Background(Brush(r.hover && !r.locked ? Ink(c, 8) : 0));
    r.line.Opacity(r.locked ? 0.55 : r.busy ? 0.6 : 1.0);
    bool showKill = r.hover && !r.locked && !r.busy;
    auto shown = [](bool v) { return v ? wux::Visibility::Visible : wux::Visibility::Collapsed; };
    r.cpuText.Visibility(shown(!showKill && !r.locked));
    r.memText.Visibility(shown(!showKill && !r.locked));
    r.kill.root.Visibility(shown(showKill));
    r.lock.Visibility(shown(r.locked));
    r.title.Text(r.name);
    r.badges.Children().Clear();
    auto badge = [&](const std::wstring& text, bool warn) {
        auto b = Box(ControlRadius(c, 6, 18), warn ? WithAlpha(c.warn, 0x2E) : Ink(c, 8));
        b.Height(18);
        b.Padding({5, 0, 5, 0});
        auto row = HStack(3);
        row.VerticalAlignment(wux::VerticalAlignment::Center);
        if (warn) row.Children().Append(Glyph(kGlyphWarn, 10, c.warn));
        row.Children().Append(Text(text, 11, warn ? c.warn : c.muted, 500));
        b.Child(row);
        r.badges.Children().Append(b);
    };
    if (r.targets.size() > 1) badge(Format(T(L"%d개", L"%d"), int(r.targets.size())), false);
    if (r.hung) badge(T(L"응답 없음", L"Not responding"), true);
    if (r.admin) r.badges.Children().Append(Glyph(kGlyphShield, 11, c.faint));
    r.cpuText.Text(look.cpuText);
    r.cpuText.Foreground(Brush(hot ? c.warn : sortCpu ? c.fg : c.muted));
    r.cpuText.FontWeight(Weight(hot ? 600 : sortCpu ? 500 : 400));
    r.memText.Text(look.memText);
    r.memText.Foreground(Brush(sortCpu ? c.muted : c.fg));
    r.memText.FontWeight(Weight(sortCpu ? 400 : 500));
    r.askText.Text(r.targets.size() > 1
                       ? Format(T(L"%s %d개를 끝낼까요?", L"End %s (%d)?"), r.name.c_str(), int(r.targets.size()))
                       : Format(T(L"%s를 끝낼까요?", L"End %s?"), r.name.c_str()));
    r.yesText.Text(r.targets.size() > 1 ? T(L"모두 끝내기", L"End all") : T(L"끝내기", L"End"));
    r.painted = std::move(look);
}

// A row's handlers outlive the row (they stay held until the window closes, while rows of
// ended programs go at the next refresh), so they look their row up by key when they run.
Row* FindRow(const std::wstring& key) {
    if (!g_panel) return nullptr;
    auto it = g_panel->rows.find(key);
    return it == g_panel->rows.end() ? nullptr : it->second.get();
}

std::unique_ptr<Row> BuildRow(const std::wstring& key, const std::wstring& name) {
    const Palette& c = *g_panel->c;
    auto r = std::make_unique<Row>();
    r->key = key;
    r->name = name;
    r->root = wuxc::Border();

    r->line = Columns({28, -1, kColCpu, kColMem}, 8);
    r->line.Height(44);
    r->line.Padding({6, 0, 8, 0});
    r->line.CornerRadius({8, 8, 8, 8});
    r->tile = MakeTile(28, 8, name);
    r->tile.root.VerticalAlignment(wux::VerticalAlignment::Center);
    r->line.Children().Append(r->tile.root);

    auto middle = VStack(5);
    middle.VerticalAlignment(wux::VerticalAlignment::Center);
    auto nameLine = HStack(5);
    r->title = Text(name, 13, c.fg, 500);
    r->title.MaxWidth(kRowBar);
    r->badges = HStack(4);
    nameLine.Children().Append(r->title);
    nameLine.Children().Append(r->badges);
    middle.Children().Append(nameLine);
    r->bar = MakeBar(kRowBar, 2);
    middle.Children().Append(r->bar.track);
    r->line.Children().Append(InColumn(middle, 1));

    r->cpuText = Text(L"", 12, c.muted);
    r->cpuText.HorizontalAlignment(wux::HorizontalAlignment::Right);
    r->line.Children().Append(InColumn(r->cpuText, 2));
    r->memText = Text(L"", 12, c.fg, 500);
    r->memText.HorizontalAlignment(wux::HorizontalAlignment::Right);
    r->line.Children().Append(InColumn(r->memText, 3));

    r->kill = MakeButton(Kind::kSolid, kGlyphPower, T(L"끝내기", L"End"), true, [key] {
        if (Row* row = FindRow(key)) {
            row->confirm = true;
            PaintRow(*row);
        }
    });
    r->kill.root.HorizontalAlignment(wux::HorizontalAlignment::Right);
    r->kill.root.VerticalAlignment(wux::VerticalAlignment::Center);
    wuxc::Grid::SetColumn(r->kill.root, 2);
    wuxc::Grid::SetColumnSpan(r->kill.root, 2);
    r->line.Children().Append(r->kill.root);
    r->lock = Glyph(kGlyphLock, 12, c.faint);
    r->lock.HorizontalAlignment(wux::HorizontalAlignment::Right);
    r->line.Children().Append(InColumn(r->lock, 3));
    OnHover(
        r->line,
        [key] {
            if (Row* row = FindRow(key)) {
                row->hover = true;
                PaintRow(*row);
            }
        },
        [key] {
            if (Row* row = FindRow(key)) {
                row->hover = false;
                PaintRow(*row);
            }
        });

    // The question: cancel has the default look; ending cannot be undone, so it is red.
    r->ask = Box(10, Ink(c, 8));
    r->ask.Margin({0, 2, 0, 2});
    r->ask.Padding({12, 10, 10, 10});
    auto askStack = VStack(8);
    auto question = Columns({0, -1}, 10);
    r->askTile = MakeTile(28, 8, name);
    question.Children().Append(r->askTile.root);
    auto words = VStack(1);
    r->askText = Text(L"", 13, c.fg);
    words.Children().Append(r->askText);
    words.Children().Append(Wrapped(T(L"창을 먼저 닫고, 3초 뒤에도 남은 것만 끝냅니다. 저장을 묻는 창이 뜨면 두고 알려 드립니다.",
                                      L"Tries closing windows first and force-ends only what remains after 3 seconds. If a "
                                      L"save prompt appears, it is left open and you will be notified."),
                                    12, c.faint));
    question.Children().Append(InColumn(words, 1));
    askStack.Children().Append(question);
    auto buttons = HStack(6);
    buttons.HorizontalAlignment(wux::HorizontalAlignment::Right);
    auto no = MakeButton(Kind::kOutline, nullptr, T(L"취소", L"Cancel"), true, [key] {
        if (Row* row = FindRow(key)) {
            row->confirm = false;
            PaintRow(*row);
        }
    });
    auto yes = MakeButton(Kind::kDanger, nullptr, T(L"끝내기", L"End"), true, [key] {
        Row* row = FindRow(key);
        if (!row) return;
        row->confirm = false;
        row->busy = true;
        PaintRow(*row);
        StartKill(row->name, row->targets, g_panel->taskbar);
    });
    r->yesText = yes.label;
    buttons.Children().Append(no.root);
    buttons.Children().Append(yes.root);
    askStack.Children().Append(buttons);
    r->ask.Child(askStack);
    return r;
}

void SetRowBar(Row& r, double fraction) {
    const Palette& c = *g_panel->c;
    uint32_t color = g_prefs.sortCpu && r.cpu >= 30 ? c.warn : c.accent;
    if (r.barFraction == fraction && r.barColor == color) return;  // as it is set already
    r.bar.Set(fraction, color);
    r.barFraction = fraction;
    r.barColor = color;
}

// A w8 search field, height 28: `changed` gets the lower-cased text as it is typed.
// `focus` puts the caret in it once it is on screen. In the Dew look a raised capsule.
wuxc::Border SearchField(const Palette& c, const std::wstring& text, std::function<void(const std::wstring&)> changed,
                         bool focus = false) {
    auto search = Box(ControlRadius(c, 8, 28), Ink(c, 8));
    search.Height(28);
    search.Padding({Pick(c, 10, 12), 0, Pick(c, 10, 12), 0});
    if (c.dew) Face(search, c.btn, c.dew->lift);
    auto searchRow = Columns({0, -1}, 8);
    searchRow.Children().Append(Glyph(kGlyphSearch, 12, c.faint));
    wuxc::TextBox box;
    StyleTextBox(box, c);
    box.PlaceholderText(T(L"찾기", L"Search"));
    box.Text(text);
    Keep(box.TextChanged(winrt::auto_revoke, [box, changed](auto&&, auto&&) {
        if (g_panel) changed(Lower(std::wstring(box.Text())));
    }));
    if (focus)
        Keep(box.Loaded(winrt::auto_revoke, [box](auto&&, auto&&) { box.Focus(wux::FocusState::Programmatic); }));
    searchRow.Children().Append(InColumn(box, 1));
    search.Child(searchRow);
    OnClick(search, [box] { box.Focus(wux::FocusState::Programmatic); });
    return search;
}

wux::UIElement BuildPrograms() {
    auto& p = *g_panel;
    const Palette& c = *p.c;
    auto page = VStack(0);

    auto tools = Columns({-1, 0}, 6);
    tools.Margin({0, Pick(c, 10, 0), 0, 0});
    tools.Children().Append(SearchField(c, p.filter, [](const std::wstring& text) {
        g_panel->filter = text;
        RefreshPrograms();
    }));
    auto sort = MakeSegment({T(L"메모리순", L"By memory"), T(L"CPU순", L"By CPU")}, false, 24, g_prefs.sortCpu ? 1 : 0,
                            [](int i) {
                                g_prefs.sortCpu = i == 1;
                                SavePrefs();
                                RefreshPrograms();
                            });
    tools.Children().Append(InColumn(sort.root, 1));
    page.Children().Append(tools);

    auto cols = Columns({-1, kColCpu, kColMem}, 8);
    cols.Padding(Pick(c, {42, 10, 8, 4}, {42 + kDewGap, 9, 8 + kDewGap, 5}));  // over the rows' columns
    cols.Children().Append(Text(T(L"프로그램", L"Programs"), 11, c.faint));
    p.colCpu = Text(L"CPU", 11, c.faint);
    p.colCpu.HorizontalAlignment(wux::HorizontalAlignment::Right);
    p.colMem = Text(T(L"메모리", L"Memory"), 11, c.faint);
    p.colMem.HorizontalAlignment(wux::HorizontalAlignment::Right);
    cols.Children().Append(InColumn(p.colCpu, 1));
    cols.Children().Append(InColumn(p.colMem, 2));
    page.Children().Append(cols);

    wuxc::ScrollViewer scroll;
    scroll.MaxHeight(440);
    scroll.HorizontalScrollBarVisibility(wuxc::ScrollBarVisibility::Disabled);
    scroll.VerticalScrollBarVisibility(wuxc::ScrollBarVisibility::Hidden);
    p.list = VStack(1);
    scroll.Content(p.list);
    page.Children().Append(Listed(c, scroll));

    p.toastBox = c.dew ? ModuleBox(c) : Box(10, Ink(c, 8));
    p.toastBox.Padding({12, 9, 12, 9});
    p.toastBox.Margin({0, Pick(c, 8, kDewGap), 0, 0});
    auto toastRow = Columns({0, -1}, 10);
    toastRow.Children().Append(Glyph(kGlyphCheck, 12, c.ok));
    p.toast = Wrapped(L"", 12, c.fg);
    toastRow.Children().Append(InColumn(p.toast, 1));
    p.toastBox.Child(toastRow);
    p.toastBox.Visibility(wux::Visibility::Collapsed);
    page.Children().Append(p.toastBox);

    wuxc::Border footLine;
    footLine.BorderThickness({0, 1, 0, 0});
    footLine.BorderBrush(Brush(Ink(c, 8)));
    footLine.Padding(Pick(c, {4, 8, 4, 0}, {12, 8, 12, 5}));
    footLine.Margin({0, 8, 0, 0});
    p.foot = Text(L"", 12, c.faint);
    footLine.Child(p.foot);
    page.Children().Append(footLine);

    p.rows.clear();
    p.order.clear();
    DropIconJobs();  // the new rows ask for theirs again
    return page;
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

void ShowIcon(Tile& t, const wuxm::ImageSource& source) {
    t.image.Source(source);
    t.letter.Visibility(wux::Visibility::Collapsed);
}

// The listed programs' icons and descriptions are read by one worker thread, one after
// the other in the order asked for (the list's, from the top), not by a thread for each
// row. The worker starts with the first request and ends once nothing waits; the unload
// waits for it as for any worker.
struct IconJob {
    std::wstring key, path;
};
std::mutex g_iconLock;
std::deque<IconJob> g_iconJobs;  // under g_iconLock
bool g_iconWorker = false;       // a worker is reading them; under g_iconLock

void IconWorker() {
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
        Post([key = std::move(job.key), pixels = std::move(pixels), icon, name] {
            if (!g_panel) return;
            if (!name.empty()) g_panel->known[key].second = name;
            auto it = g_panel->rows.find(key);
            if (it == g_panel->rows.end()) return;
            Row& r = *it->second;
            if (!name.empty()) r.name = name;
            if (icon)
                if (auto source = ToBitmap(pixels, kSize)) {
                    ShowIcon(r.tile, source);
                    ShowIcon(r.askTile, source);
                }
            PaintRow(r);
        });
    }
}

// The window closed, or its list is built anew: what still waits is not read. The worker
// finishes the one it is at and ends.
void DropIconJobs() {
    std::lock_guard lock(g_iconLock);
    g_iconJobs.clear();
}

void LoadIcon(Row& r) {
    if (r.iconAsked || r.path.empty()) return;
    r.iconAsked = true;
    bool start = false;
    {
        std::lock_guard lock(g_iconLock);
        g_iconJobs.push_back({r.key, r.path});
        start = !std::exchange(g_iconWorker, true);
    }
    if (!start) return;
    try {
        Worker(IconWorker);
    } catch (...) {
        // No thread to be had: the next request tries again, and takes these along. Worker
        // had counted the thread it could not start.
        g_pending--;
        std::lock_guard lock(g_iconLock);
        g_iconWorker = false;
        Wh_Log(L"icon worker not started");
    }
}

void RefreshPrograms() {
    if (!g_panel || g_panel->page != Page::kPrograms || !g_panel->list) return;
    auto& p = *g_panel;
    const Palette& c = *p.c;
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

    struct Group {
        std::wstring file;
        std::vector<KillTarget> targets;
        uint64_t mem = 0;
        double cpu = 0;
        bool cpuKnown = true, admin = false, hung = false;
    };
    std::map<std::wstring, Group> groups;
    for (auto& proc : procs) {
        std::wstring key = Lower(proc.name);
        auto& g = groups[key];
        g.file = proc.name;
        g.targets.push_back({proc.pid, proc.created, proc.privateWs});
        g.mem += proc.privateWs;
        nowCpu[proc.pid] = {proc.created, proc.cpu};
        auto last = p.lastCpu.find(proc.pid);
        if (elapsed > 0 && last != p.lastCpu.end() && last->second.first == proc.created)
            g.cpu += 100.0 * double(proc.cpu - last->second.second) / (elapsed * cores);
        else if (!(elapsed > 0 && last == p.lastCpu.end()))  // a new process shows its share next time
            g.cpuKnown = false;
        g.hung |= hung.contains(proc.pid);
        uint64_t adminKey = (uint64_t(proc.pid) << 32) ^ proc.created;
        auto known = p.admin.find(adminKey);
        if (known == p.admin.end()) known = p.admin.emplace(adminKey, NeedsAdmin(proc.pid)).first;
        g.admin |= known->second;
    }
    p.lastCpu = std::move(nowCpu);
    p.lastCpuAt = now;

    // The programs the filter lets through, with what they are sorted by, in the groups'
    // order (by key). No row is made yet: only the ones the list has room for get one.
    struct Item {
        const std::wstring* key;
        Group* group;
        std::wstring name;
        uint64_t mem;
        double cpu;
        size_t index;  // its place in the groups' order, which equal ones keep
    };
    std::vector<Item> items;
    items.reserve(groups.size());
    for (auto& [key, g] : groups) {
        auto known = p.known.find(key);
        std::wstring name = known == p.known.end() || known->second.second.empty() ? BaseName(g.file)
                                                                                    : known->second.second;
        if (!p.filter.empty() && Lower(name).find(p.filter) == std::wstring::npos && key.find(p.filter) == std::wstring::npos)
            continue;
        items.push_back({&key, &g, std::move(name), g.mem, elapsed > 0 && g.cpuKnown ? g.cpu : -1, items.size()});
    }
    // Rows of programs that ended, or that the filter no longer lets through, go. A row
    // that only fell off the end of the list stays as it is, for when it comes back.
    for (auto it = p.rows.begin(); it != p.rows.end();) {
        auto at = std::lower_bound(items.begin(), items.end(), it->first,
                                   [](const Item& item, const std::wstring& key) { return *item.key < key; });
        it = at == items.end() || *at->key != it->first ? p.rows.erase(it) : std::next(it);
    }
    // The list's part of them, in the order a stable sort of all would give.
    bool cpu = g_prefs.sortCpu;
    constexpr size_t kListed = 60;
    size_t listed = std::min(items.size(), kListed);
    std::partial_sort(items.begin(), items.begin() + listed, items.end(), [cpu](const Item& a, const Item& b) {
        if (cpu && a.cpu != b.cpu) return a.cpu > b.cpu;
        if (a.mem != b.mem) return a.mem > b.mem;
        return a.index < b.index;
    });
    items.resize(listed);
    double top = 0;
    for (auto& item : items) top = std::max(top, cpu ? item.cpu : double(item.mem));
    std::vector<std::wstring> order;
    order.reserve(items.size());
    for (auto& item : items) {
        const std::wstring& key = *item.key;
        Group& g = *item.group;
        auto& known = p.known[key];
        if (known.first.empty()) known.first = ProcessPath(g.targets[0].pid);
        auto& row = p.rows[key];
        if (!row) row = BuildRow(key, item.name);
        Row& r = *row;
        r.name = std::move(item.name);
        r.path = known.first;
        r.targets = std::move(g.targets);
        r.mem = item.mem;
        r.cpu = item.cpu;
        r.locked = Protected(key);
        r.admin = g.admin && !r.locked;
        r.hung = g.hung;
        PaintRow(r);
        SetRowBar(r, top > 0 ? (cpu ? std::max(0.0, r.cpu) : double(r.mem)) / top : 0);
        LoadIcon(r);
        order.push_back(key);
    }
    if (order != p.order) {
        p.list.Children().Clear();
        for (auto& key : order) p.list.Children().Append(p.rows[key]->root);
        p.order = order;
    }
    p.colCpu.Foreground(Brush(cpu ? c.fg : c.faint));
    p.colCpu.FontWeight(Weight(cpu ? 500 : 400));
    p.colMem.Foreground(Brush(cpu ? c.faint : c.fg));
    p.colMem.FontWeight(Weight(cpu ? 400 : 500));
    p.foot.Text(Format(T(L"실행 중 %d개 · 커밋 %s / %s GB", L"%d running · Committed %s / %s GB"), int(procs.size()),
                       Gb(g_mem.commit).c_str(), Gb(g_mem.commitLimit).c_str()));
    p.toastBox.Visibility(g_toastText.empty() ? wux::Visibility::Collapsed : wux::Visibility::Visible);
    p.toast.Text(g_toastText);
}

// ---- settings page and the program picker -------------------------------------------

// A page taller than the window scrolls with the wheel or touch, with no scroll bar
// drawn over its right edge.
wux::UIElement Scrolled(const wux::UIElement& content, double maxHeight) {
    wuxc::ScrollViewer scroll;
    scroll.MaxHeight(maxHeight);
    scroll.HorizontalScrollBarVisibility(wuxc::ScrollBarVisibility::Disabled);
    scroll.VerticalScrollBarVisibility(wuxc::ScrollBarVisibility::Hidden);
    scroll.Content(content);
    return scroll;
}

wux::UIElement BuildSettings() {
    auto& p = *g_panel;
    const Palette& c = *p.c;
    auto page = VStack(0);

    page.Children().Append(SectionHead(T(L"작업표시줄 아이콘", L"Taskbar icon"), T(L"우클릭으로 전환", L"Right-click to switch")));
    auto shows = MakeSegment({T(L"메모리", L"Memory"), L"CPU", T(L"메모리+CPU", L"Memory + CPU")}, true, 28,
                             int(g_prefs.show), [](int i) {
                                 g_prefs.show = Show(i);
                                 SavePrefs();
                                 OnShowChanged();
                             });
    shows.root.Margin({0, 0, 0, Pick(c, 6, kDewGap)});
    page.Children().Append(shows.root);
    Meter sample = g_prefs.show == Show::kCpu ? Meter::kCpu : Meter::kMemory;
    auto styles = Columns({-1, -1, -1}, Pick(c, 6, kDewGap));
    for (int i = 0; i < 3; i++) {
        bool on = int(g_prefs.icon) == i;
        // In the Dew look all three are raised faces with no ring: the chosen one is the lighter,
        // over a shade along its bottom, as a segment's chosen item is.
        auto chip = Box(ControlRadius(c, 8, 40), on ? c.btn : 0);
        chip.Height(40);
        if (c.dew) {
            Face(chip, on ? c.dew->segOn : c.btn, c.dew->lift, on ? c.dew->onShade : 0);
        } else {
            chip.BorderThickness({on ? 1.5 : 1.0, on ? 1.5 : 1.0, on ? 1.5 : 1.0, on ? 1.5 : 1.0});
            chip.BorderBrush(Brush(Ink(c, on ? 25 : 15)));
        }
        MeterIcon icon;
        icon.Build(sample, 16.0 / kH);
        g_keep.insert(g_keep.end(), icon.handlers.begin(), icon.handlers.end());  // the page's from here
        icon.Paint(46, IconStyle(i), c);
        icon.canvas.HorizontalAlignment(wux::HorizontalAlignment::Center);
        icon.canvas.VerticalAlignment(wux::VerticalAlignment::Center);
        chip.Child(icon.canvas);
        if (!on)
            OnHover(
                chip, [chip, cp = &c] { chip.Background(Brush(cp->dew ? cp->btnHover : Ink(*cp, 5))); },
                [chip, cp = &c] { chip.Background(Brush(cp->dew ? cp->btn : 0)); });
        OnClick(chip, [i] {
            g_prefs.icon = IconStyle(i);
            SavePrefs();
            OnShowChanged();
        });
        styles.Children().Append(InColumn(chip, i));
    }
    page.Children().Append(styles);

    page.Children().Append(SectionHead(T(L"정리할 곳", L"Areas to Clean"), T(L"지금 정리와 자동 정리", L"Manual & auto cleanup")));
    auto area = [](unsigned bit, PCWSTR ko, PCWSTR en) {
        return MakeKey(T(ko, en), (g_prefs.areas & bit) != 0, [bit](bool on) {
            g_prefs.areas = on ? g_prefs.areas | bit : g_prefs.areas & ~bit;
            if (!g_prefs.areas) g_prefs.areas = kWorkingSets;
            SavePrefs();
        });
    };
    // No wrap panel in the shell's XAML: the keys go in rows of their own.
    auto keyRow = [&](std::initializer_list<wuxc::Border> keys, double top) {
        auto row = HStack(6);
        row.Margin({0, top, 0, 0});
        for (auto& k : keys) row.Children().Append(k);
        page.Children().Append(row);
    };
    keyRow({area(kWorkingSets, L"작업 집합", L"Working sets"),
            area(kSystemFileCache, L"시스템 파일 캐시", L"System file cache")},
           0);
    keyRow({area(kLowPriorityStandby, L"낮은 우선순위 대기", L"Low-priority standby list"),
            area(kCombine, L"메모리 합치기", L"Combine memory pages")},
           6);
    keyRow({area(kRegistryCache, L"레지스트리 캐시", L"Registry cache")}, 6);
    page.Children().Append(Help(T(L"잠깐 멈칫할 수 있음 · 자동 정리에서는 빠짐", L"May cause a brief freeze · Skipped in auto cleanup")));
    keyRow({area(kStandby, L"대기 목록 전체", L"Full standby list"), area(kModified, L"수정된 페이지", L"Modified page list")}, 6);

    page.Children().Append(SectionHead(T(L"자동 정리", L"Auto cleanup")));
    auto percent = NumberBox(g_prefs.autoPercent, 50, 99, L"%", [](int v) {
        g_prefs.autoPercent = v;
        SavePrefs();
    });
    auto minutes = NumberBox(g_prefs.autoMinutes, 1, 1440, T(L"분", L"min"), [](int v) {
        g_prefs.autoMinutes = v;
        SavePrefs();
    });
    page.Children().Append(PanelOf({
        OptionRow(nullptr, T(L"사용률이 넘으면", L"When usage exceeds"), T(L"30초에 한 번까지", L"At most once every 30 seconds"),
                  {percent, MakeSwitch(g_prefs.autoPercentOn,
                                       [](bool on) {
                                           g_prefs.autoPercentOn = on;
                                           SavePrefs();
                                       })}),
        OptionRow(nullptr, T(L"일정한 간격마다", L"At regular intervals"), L"",
                  {minutes, MakeSwitch(g_prefs.autoIntervalOn,
                                       [](bool on) {
                                           g_prefs.autoIntervalOn = on;
                                           SavePrefs();
                                       })}),
    }));

    page.Children().Append(SectionHead(T(L"예외 프로그램", L"Excluded programs"),
                                       Format(T(L"%d개", L"%d"), int(g_prefs.exclude.size()))));
    if (!g_prefs.exclude.empty()) {
        std::vector<wux::FrameworkElement> rows;
        for (auto& file : g_prefs.exclude) {
            auto known = p.known.find(file);
            std::wstring name = known != p.known.end() && !known->second.second.empty() ? known->second.second : BaseName(file);
            auto row = Columns({22, -1, 0, 0}, 10);
            row.Height(40);
            row.Padding({10, 0, 6, 0});
            auto tile = MakeTile(22, 7, name);
            tile.root.VerticalAlignment(wux::VerticalAlignment::Center);
            row.Children().Append(tile.root);
            row.Children().Append(InColumn(Text(name, 13, c.fg, 500), 1));
            row.Children().Append(InColumn(Text(file, 12, c.faint), 2));
            std::wstring key = file;
            auto remove = MakeButton(Kind::kGhost, kGlyphClose, L"", true, [key] {
                std::erase(g_prefs.exclude, key);
                SavePrefs();
                ShowPage(Page::kSettings);
            });
            remove.root.VerticalAlignment(wux::VerticalAlignment::Center);
            row.Children().Append(InColumn(remove.root, 3));
            rows.push_back(row);
        }
        page.Children().Append(PanelOf(rows));
    }
    // The dashed "add" box: a dashed rectangle under the label. In the Dew look, where a
    // face has no outline, a raised capsule.
    wuxc::Grid add;
    add.Height(36);
    add.Margin({0, Pick(c, 6, kDewGap), 0, 0});
    add.Background(Brush(0));
    wuxc::Border face{nullptr};
    if (c.dew) {
        face = Box(ControlRadius(c, 12, 36), 0);
        Face(face, c.btn, c.dew->lift);
        add.Children().Append(face);
    } else {
        wuxs::Rectangle dash;
        dash.RadiusX(12);
        dash.RadiusY(12);
        dash.Stroke(Brush(Ink(c, 25)));
        dash.StrokeThickness(1);
        wuxm::DoubleCollection dashes;
        dashes.Append(4);
        dashes.Append(3);
        dash.StrokeDashArray(dashes);
        add.Children().Append(dash);
    }
    auto addLabel = HStack(6);
    addLabel.HorizontalAlignment(wux::HorizontalAlignment::Center);
    addLabel.VerticalAlignment(wux::VerticalAlignment::Center);
    auto addGlyph = Glyph(kGlyphAdd, 11, c.muted);
    auto addText = Text(T(L"실행 중인 프로그램에서 추가", L"Add from running programs"), 12, c.muted, 500);
    addLabel.Children().Append(addGlyph);
    addLabel.Children().Append(addText);
    add.Children().Append(addLabel);
    OnHover(
        add,
        [add, face, addGlyph, addText, cp = &c] {
            if (face) face.Background(Brush(cp->btnHover));
            else add.Background(Brush(Ink(*cp, 5)));
            addGlyph.Foreground(Brush(cp->fg));
            addText.Foreground(Brush(cp->fg));
        },
        [add, face, addGlyph, addText, cp = &c] {
            if (face) face.Background(Brush(cp->btn));
            else add.Background(Brush(0));
            addGlyph.Foreground(Brush(cp->muted));
            addText.Foreground(Brush(cp->muted));
        });
    OnClick(add, [] { ShowPage(Page::kPick); });
    page.Children().Append(add);
    page.Children().Append(Help(T(L"예외 프로그램은 작업 집합을 비우지 않습니다. 대기 목록과 파일 캐시는 시스템 전체라 예외 없이 비웁니다.",
                                  L"Excluded programs keep their working sets intact. Standby lists and file caches "
                                  L"apply system-wide and are always cleaned.")));

    page.Children().Append(SectionHead(T(L"관리자 도우미", L"Administrator helper")));
    bool ready = g_helper == HelperState::kReady;
    wux::FrameworkElement lead{nullptr};
    if (ready) {
        wuxs::Ellipse lamp;
        lamp.Width(8);
        lamp.Height(8);
        lamp.Fill(Brush(c.ok));
        lead = lamp;
    } else {
        lead = Glyph(kGlyphShield, 14, c.faint);
    }
    auto helperButton = MakeButton(Kind::kSolid, nullptr, ready ? T(L"제거", L"Remove") : T(L"설치", L"Install"), true,
                                   [ready] { InstallHelper(ready); });
    page.Children().Append(PanelOf({OptionRow(
        lead,
        ready ? T(L"설치됨", L"Installed")
              : g_helper == HelperState::kOld ? T(L"다시 설치 필요", L"Reinstall required") : T(L"없음", L"None"),
        ready ? T(L"정리할 때만 잠깐 실행되고 끝납니다", L"Runs briefly only during cleanup and exits")
              : T(L"정리할 때만 잠깐 실행되고 끝납니다 · 설치할 때 UAC를 한 번 묻습니다",
                  L"Runs briefly only during cleanup · Prompts for UAC once during installation"),
        {helperButton.root})}));
    return Scrolled(page, 520);
}

// Running programs to leave alone: one snapshot, a press adds.
// Running programs to pick from, narrowed by name or file name as the search is typed.
wux::UIElement BuildPicker() {
    auto& p = *g_panel;
    const Palette& c = *p.c;
    auto page = VStack(1);
    struct Entry {
        wuxc::Border row;
        std::wstring text;  // lower-case label and file name
    };
    auto entries = std::make_shared<std::vector<Entry>>();
    auto none = Help(T(L"찾는 프로그램이 없습니다", L"No matching programs found"));
    none.Visibility(wux::Visibility::Collapsed);
    std::map<std::wstring, std::wstring> names;
    for (auto& proc : Snapshot(p.buffer)) {
        std::wstring key = Lower(proc.name);
        if (!Protected(key) && PlainExeName(key) && std::ranges::find(g_prefs.exclude, key) == g_prefs.exclude.end())
            names[key] = proc.name;
    }
    for (auto& [key, file] : names) {
        auto known = p.known.find(key);
        std::wstring label = known != p.known.end() && !known->second.second.empty() ? known->second.second : BaseName(file);
        auto row = Box(8, 0);
        row.Height(36);
        row.Padding({8, 0, 8, 0});
        auto g = Columns({22, -1, 0}, 10);
        auto tile = MakeTile(22, 7, label);
        tile.root.VerticalAlignment(wux::VerticalAlignment::Center);
        g.Children().Append(tile.root);
        auto name = Text(label, 13, c.fg), exe = Text(key, 12, c.faint);
        g.Children().Append(InColumn(name, 1));
        g.Children().Append(InColumn(exe, 2));
        row.Child(g);
        if (c.dew)  // a list to pick from is a menu: the line under the pointer takes the chosen fill
            OnHover(
                row,
                [row, name, exe, cp = &c] {
                    row.Background(Brush(cp->dew->sel));
                    name.Foreground(Brush(kOnSel));
                    exe.Foreground(Brush(kOnSel));
                },
                [row, name, exe, cp = &c] {
                    row.Background(Brush(0));
                    name.Foreground(Brush(cp->fg));
                    exe.Foreground(Brush(cp->faint));
                });
        else
            OnHover(row, [row, cp = &c] { row.Background(Brush(Ink(*cp, 8))); }, [row] { row.Background(Brush(0)); });
        std::wstring k = key;
        OnClick(row, [k] {
            if (g_prefs.exclude.size() < 200) g_prefs.exclude.push_back(k);
            SavePrefs();
            ShowPage(Page::kSettings);
        });
        page.Children().Append(row);
        entries->push_back({row, Lower(label) + L"\n" + key});
    }
    page.Children().Append(none);
    auto frame = VStack(Pick(c, 8, kDewGap));
    frame.Margin({0, Pick(c, 8, 0), 0, 0});
    frame.Children().Append(SearchField(c, L"", [entries, none](const std::wstring& text) {
        bool any = false;
        for (auto& e : *entries) {
            bool shown = text.empty() || e.text.find(text) != std::wstring::npos;
            e.row.Visibility(shown ? wux::Visibility::Visible : wux::Visibility::Collapsed);
            any |= shown;
        }
        none.Visibility(any || entries->empty() ? wux::Visibility::Collapsed : wux::Visibility::Visible);
    }, true));
    frame.Children().Append(Listed(c, Scrolled(page, 444)));
    return frame;
}

// ---- the frame ---------------------------------------------------------------------

// The top line: [clean | programs] and the gear, or a way back and the page's name. In the
// Dew look the add-on's name leads it, then the tabs at their own width, then the gear.
wux::UIElement BuildHead(Page page) {
    const Palette& c = *g_panel->c;
    if (page == Page::kClean || page == Page::kPrograms) {
        bool dew = c.dew != nullptr;
        auto row = dew ? Columns({-1, 0, 0}, 8) : Columns({-1, 0}, 6);
        int column = 0;
        if (dew) {
            row.Margin({4, 1, 0, 3});  // with the head's padding: in line with the modules' words, 6 over, 10 under
            row.Children().Append(Text(T(L"메모리 정리", L"Memory Clean"), 13, c.fg, 600));
            column = 1;
        }
        auto tabs = MakeSegment({T(L"정리", L"Clean"), T(L"프로그램", L"Programs")}, !dew, dew ? 24 : 28,
                                page == Page::kPrograms ? 1 : 0, [](int i) {
                                    Page target = i ? Page::kPrograms : Page::kClean;
                                    if (g_panel && g_panel->page != target) ShowPage(target);
                                });
        row.Children().Append(InColumn(tabs.root, column));
        auto gear = MakeButton(Kind::kGhost, kGlyphSettings, L"", false, [] { ShowPage(Page::kSettings); });
        wux::Automation::AutomationProperties::SetName(gear.root, T(L"정리 설정", L"Cleaner Settings"));
        gear.root.VerticalAlignment(wux::VerticalAlignment::Center);
        row.Children().Append(InColumn(gear.root, column + 1));
        return row;
    }
    auto row = Columns({0, -1}, 6);
    row.Height(32);
    bool pick = page == Page::kPick;
    auto back = MakeButton(Kind::kGhost, kGlyphBack, L"", false, [pick] { ShowPage(pick ? Page::kSettings : Page::kClean); });
    back.root.VerticalAlignment(wux::VerticalAlignment::Center);
    row.Children().Append(back.root);
    row.Children().Append(InColumn(
        Text(pick ? T(L"예외로 둘 프로그램", L"Programs to Exclude") : T(L"정리 설정", L"Cleaner Settings"), 13, c.fg, 600), 1));
    return row;
}

void ShowPage(Page page) {
    if (!g_panel) return;
    auto& p = *g_panel;
    g_c = p.c;
    p.page = page;
    p.hero = nullptr;
    p.cpuHero = nullptr;
    p.list = nullptr;
    ReleaseHandlers();
    wux::UIElement content{nullptr};
    switch (page) {
        case Page::kClean:
            content = BuildClean();
            break;
        case Page::kPrograms:
            p.lastCpuAt = 0;
            p.lastCpu.clear();
            content = BuildPrograms();
            break;
        case Page::kSettings:
            content = BuildSettings();
            break;
        case Page::kPick:
            content = BuildPicker();
            break;
    }
    p.headHost.Child(BuildHead(page));
    p.pageHost.Child(content);
    RefreshClean();
    RefreshPrograms();
}

// A popup window draws the desktop behind it only once DWM lets it.
void AllowHostBackdrop() {
    EachPopupWindow([](HWND window) {
        BOOL allow = TRUE;
        DwmSetWindowAttribute(window, 17 /* DWMWA_USE_HOSTBACKDROPBRUSH */, &allow, sizeof(allow));
    });
}

// The flyout's own presenter shows nothing: the bubble inside draws the glass. Its shadow
// stays off in both looks: every showing of a flyout that casts one leaves kernel handles
// behind in the process. The Dew window's shadows are DewShade's.
wux::Style BarePresenter() {
    wux::Style style{winrt::xaml_typename<wuxc::FlyoutPresenter>()};
    auto setters = style.Setters();
    auto set = [&](const wux::DependencyProperty& property, const wf::IInspectable& value) {
        setters.Append(wux::Setter(property, value));
    };
    set(wuxc::Control::PaddingProperty(), XamlBox(wux::Thickness{}));
    set(wuxc::Control::BackgroundProperty(), Brush(0));
    set(wuxc::Control::BorderThicknessProperty(), XamlBox(wux::Thickness{}));
    set(wuxc::Control::CornerRadiusProperty(), XamlBox(wux::CornerRadius{}));
    set(wuxc::FlyoutPresenter::IsDefaultShadowEnabledProperty(), box_value(false));
    set(wux::FrameworkElement::MinWidthProperty(), box_value(0.0));
    set(wux::FrameworkElement::MinHeightProperty(), box_value(0.0));
    set(wux::FrameworkElement::MaxWidthProperty(), box_value(10000.0));
    set(wux::FrameworkElement::MaxHeightProperty(), box_value(10000.0));
    return style;
}

void ClosePanel() {
    if (!g_panel) return;
    auto panel = std::move(g_panel);
    g_panelClosedAt = GetTickCount64();
    HoldTaskbar(nullptr);
    ReleaseHandlers();
    DropIconJobs();
    try {
        if (panel->flyout) panel->flyout.Hide();
    } catch (...) {
    }
}

// The window in the Dew look: `bubble` becomes the dark line outside the glass, and the
// glass inside it holds `content` kDewGap in, under a rim that is bright at the top.
void DewGlass(const wuxc::Border& bubble, const wux::UIElement& content, const Palette& c) {
    const DewInk& dew = *c.dew;
    bubble.CornerRadius({kDewWindow + 1, kDewWindow + 1, kDewWindow + 1, kDewWindow + 1});
    bubble.BorderThickness({1, 1, 1, 1});
    bubble.BorderBrush(Brush(dew.edge));
    auto glass = Box(kDewWindow, 0);
    glass.Background(GlassBrush(c));
    glass.BorderThickness({1, 1, 1, 1});
    glass.BorderBrush(Downward({{0, dew.rimTop}, {0.35, dew.rimMid}, {1, dew.rimLow}}));
    glass.BackgroundSizing(wuxc::BackgroundSizing::OuterBorderEdge);
    glass.Padding({kDewGap - 1, kDewGap - 1, kDewGap - 1, kDewGap - 1});
    glass.Child(content);
    bubble.Child(glass);
}

// ---- one add-on window open at a time --------------------------------------------
// Every Bloom add-on with a window keeps a message-only window titled Bloom.Addon.Flyout;
// one about to open its window asks the others to close theirs.

constexpr PCWSTR kFlyoutTitle = L"Bloom.Addon.Flyout";
constexpr PCWSTR kFlyoutClass = L"Bloom.Addon.memory-clean.Flyout";
HWND g_flyoutWnd;

UINT CloseFlyoutMsg() {
    static UINT msg = RegisterWindowMessageW(L"Bloom.Addon.CloseFlyout");
    return msg;
}

HINSTANCE ThisModule() {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&ThisModule, &module);
    return module;
}

// Created on the taskbar thread, so the request runs where the window lives.
LRESULT CALLBACK FlyoutWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == CloseFlyoutMsg()) {
        ClosePanel();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void CreateFlyoutWindow() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = FlyoutWndProc;
    wc.hInstance = ThisModule();
    wc.lpszClassName = kFlyoutClass;
    RegisterClassW(&wc);
    g_flyoutWnd = CreateWindowExW(0, kFlyoutClass, kFlyoutTitle, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                  wc.hInstance, nullptr);
    if (!g_flyoutWnd) Wh_Log(L"no flyout window: %u", GetLastError());
}

void DestroyFlyoutWindow() {
    if (g_flyoutWnd) DestroyWindow(g_flyoutWnd);
    g_flyoutWnd = nullptr;
    UnregisterClassW(kFlyoutClass, ThisModule());
}

void CloseOtherFlyouts() {
    for (HWND w = nullptr; (w = FindWindowExW(HWND_MESSAGE, w, nullptr, kFlyoutTitle));)
        if (w != g_flyoutWnd) PostMessageW(w, CloseFlyoutMsg(), 0, 0);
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
// kept kGap inside the monitor, as Windows' tray windows are near the screen's corner.
void ShowFlyout(Widget& w, const wuxc::Flyout& flyout) {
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
                double center = bar.left / scale + box.X + box.Width / 2, half = content.Width() / 2;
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

void TogglePanel(Widget& w) {
    if (g_panel) {
        ClosePanel();
        return;
    }
    if (GetTickCount64() - g_panelClosedAt < 300) return;  // the press that just closed it
    CloseOtherFlyouts();
    HoldTaskbar(w.taskbar);
    g_panel = std::make_unique<PanelState>();
    auto& p = *g_panel;
    p.taskbar = w.taskbar;
    p.c = &WindowPalette(w.root);
    g_c = p.c;
    const Palette& c = *p.c;
    g_mem = ReadMem();

    // Width 348, padding 10, radius 12, a w8 edge.
    p.bubble = wuxc::Border();
    p.bubble.Width(348);
    if (!c.dew) {
        p.bubble.Padding({10, 10, 10, 10});
        p.bubble.CornerRadius({12, 12, 12, 12});
        p.bubble.Background(GlassBrush(c));
        p.bubble.BorderThickness({1, 1, 1, 1});
        p.bubble.BorderBrush(Brush(Ink(c, 8)));
    }
    p.bubble.RequestedTheme(IsLight(c) ? wux::ElementTheme::Light : wux::ElementTheme::Dark);
    auto frame = VStack(0);
    p.headHost = wuxc::Border();
    p.pageHost = wuxc::Border();
    frame.Children().Append(p.headHost);
    frame.Children().Append(p.pageHost);
    if (c.dew) {
        p.headHost.Padding({8, 5, 8, 7});  // the head's words and controls 12 in from the glass's edge
        // A page that scrolls is cut along the window's bottom corners, a module's curve there.
        p.pageHost.CornerRadius({0, 0, kDewModule, kDewModule});
        DewGlass(p.bubble, frame, c);
    } else {
        p.bubble.Child(frame);
    }

    p.flyout = wuxc::Flyout();
    p.flyout.FlyoutPresenterStyle(BarePresenter());
    p.flyout.Content(p.bubble);
    p.flyout.ShouldConstrainToRootBounds(false);
    p.flyout.ShowMode(wuxc::Primitives::FlyoutShowMode::Standard);
    Hold(p.flyoutHandlers, p.flyout.Opened(winrt::auto_revoke, [](auto&&, auto&&) {
        AllowHostBackdrop();
        if (g_panel && g_panel->c->dew) g_panel->shade.Show(g_panel->bubble, g_panel->taskbar, *g_panel->c->dew);
    }));
    // The shadows go as the window starts to: Closed comes only once it has faded out.
    Hold(p.flyoutHandlers, p.flyout.Closing(winrt::auto_revoke, [](auto&&, auto&&) {
        if (g_panel) g_panel->shade.Drop();
    }));
    Hold(p.flyoutHandlers, p.flyout.Closed(winrt::auto_revoke, [](wf::IInspectable const& sender, auto&&) {
        if (g_panel && g_panel->flyout == sender.try_as<wuxc::Flyout>()) {
            // The state, with this handler's revoker, goes once this event has finished.
            auto old = std::make_shared<std::unique_ptr<PanelState>>(std::move(g_panel));
            if (!Post([old] { old->reset(); })) old->reset();
            g_panelClosedAt = GetTickCount64();
            HoldTaskbar(nullptr);
            ReleaseHandlers();
            DropIconJobs();
        }
    }));
    ShowPage(Page::kClean);
    ShowFlyout(w, p.flyout);
    Worker([] {
        CheckHelper();
        Post([] {
            if (g_panel && g_panel->page == Page::kClean) RefreshClean();
        });
    });
}

// ============================================================================
// Ticks: the number, the widget's place, the window's numbers, automatic cleaning
// ============================================================================

void OnCleaned(uint64_t freed, bool helperUsed, bool ok) {
    g_cleaning = false;
    g_prefs.lastCleanAt = NowFiletime();
    g_prefs.lastFreed = freed;
    SavePrefs();
    (void)helperUsed;
    (void)ok;
    g_mem = ReadMem();
    RefreshClean();
}

void OnKilled(const std::wstring& name, int killed, int left, int blocked, uint64_t freed, bool cancelled) {
    if (blocked)
        g_toastText = Format(T(L"%s: 저장 확인 창이 떠 있어 닫지 않았습니다", L"%s: Left open because a save prompt is showing"),
                             name.c_str());
    else if (left && cancelled)
        g_toastText = Format(T(L"%s: 관리자 확인이 취소되어 끝내지 않았습니다", L"%s: Not ended because administrator confirmation was canceled"),
                             name.c_str());
    else if (left)
        g_toastText = Format(T(L"%s: %d개를 끝내지 못했습니다 (관리자 도우미 필요)", L"%s: Could not end %d (administrator helper required)"),
                             name.c_str(), left);
    else
        g_toastText = Format(T(L"%s %d개를 끝냈습니다 · %s 돌아옴", L"Ended %s (%d) · %s back"), name.c_str(), killed,
                             Bytes(freed).c_str());
    if (g_panel)
        for (auto& [key, row] : g_panel->rows)
            if (row->name == name) row->busy = false;
    RefreshPrograms();
}

winrt::Windows::System::DispatcherQueueTimer g_timer{nullptr};
winrt::Windows::System::DispatcherQueueTimer g_prefsTimer{nullptr};
Handlers g_timerHandlers;  // both timers' Tick
int g_tick = 0;
int g_refreshSeconds = 2;

// An integer setting held to its range (settings.schema.json states the same range).
int Clamped(PCWSTR name, int lo, int hi) {
    return std::clamp(Wh_GetIntSetting(name), lo, hi);
}
uint64_t g_lastAutoAt = 0;  // GetTickCount64

void Tick() {
    if (g_unloading) return;
    g_tick++;
    if (RefreshAccent() && g_panel) ShowPage(g_panel->page);  // the open window is drawn again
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
    for (auto& w : g_widgets) PaintWidget(*w);
    PublishFigures();
    if (g_panel) {
        g_panel->shade.Follow();
        RefreshClean();
        RefreshPrograms();
    }
    // Automatic cleaning, never twice within 30 s; never the lists that can stall.
    uint64_t now = GetTickCount64();
    bool due = false;
    if (g_prefs.autoPercentOn && g_mem.percent >= g_prefs.autoPercent) due = true;
    if (g_prefs.autoIntervalOn &&
        NowFiletime() - g_prefs.lastCleanAt >= uint64_t(g_prefs.autoMinutes) * 60 * 10'000'000ull)
        due = true;
    if (due && !g_cleaning && now - g_lastAutoAt >= 30'000) {
        g_lastAutoAt = now;
        Wh_Log(L"auto clean at %d%%", g_percent);
        StartClean(g_prefs.areas & ~(kStandby | kModified));
    }
}

// ---- watching prefs.json --------------------------------------------------------
// prefs.json is looked at when the data folder tells of a change in it, not each second: a
// thread of its own waits on the folder and posts CheckPrefsChanged to the taskbar thread,
// which goes by the file's time as before. g_prefsTimer stays as a slow second look, for a
// change the watch did not tell of, and goes each second again while a read is owed or
// nothing watches.

HANDLE g_watchThread;             // set and read on the taskbar thread, ended by the unload
std::atomic<bool> g_prefsPosted;  // a CheckPrefsChanged is on its way to the taskbar thread

// A write comes as several changes (a temporary file, then its rename): the file is read
// once the folder has been quiet this long, or has not been for kWatchBusyMs. Without the
// folder there is nothing to wait on, so it is looked for again every kWatchRetryMs, which
// finds a new one as soon as the look each second did.
constexpr DWORD kWatchSettleMs = 250, kWatchBusyMs = 2000, kWatchRetryMs = 1000;
constexpr std::chrono::seconds kPrefsFallback{60}, kPrefsEachSecond{1};
std::chrono::seconds g_prefsEvery{0};  // g_prefsTimer's interval as set

// LoadPrefs leaves the stamp at 0 when another writer held the file: that read is owed and
// is tried each second, as it was when every look came a second apart.
void PacePrefsTimer() {
    if (!g_prefsTimer) return;
    bool owed = !g_prefsStamp && PrefsStamp();
    auto every = owed || !g_watchThread ? kPrefsEachSecond : kPrefsFallback;
    if (every == g_prefsEvery) return;
    g_prefsEvery = every;
    g_prefsTimer.Stop();
    g_prefsTimer.Interval(every);
    g_prefsTimer.Start();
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

void PostPrefsCheck() {
    if (g_prefsPosted.exchange(true)) return;
    bool posted = Post([] {
        g_prefsPosted = false;
        CheckPrefsChanged();
    });
    if (!posted) g_prefsPosted = false;
}

DWORD WINAPI WatchMain(void*) {
    const std::wstring dir = DataDir();
    HANDLE change = INVALID_HANDLE_VALUE;
    while (!g_unloading) {
        if (change == INVALID_HANDLE_VALUE) {
            change = FindFirstChangeNotificationW(
                dir.c_str(), FALSE,
                FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE);
            // What was written before the watch began.
            if (change != INVALID_HANDLE_VALUE) PostPrefsCheck();
        }
        bool watching = change != INVALID_HANDLE_VALUE;
        Woke woke = WaitOrUnload(change, watching ? INFINITE : kWatchRetryMs);
        if (woke == Woke::kUnload) break;
        if (woke == Woke::kTimeout) {
            if (!watching) continue;  // no folder yet
            // The wait itself failed: the watch is set up again, after a while.
            FindCloseChangeNotification(change);
            change = INVALID_HANDLE_VALUE;
            if (WaitOrUnload(nullptr, kWatchRetryMs) == Woke::kUnload) break;
            continue;
        }
        // The watch is set again before the file is read, so a change made while it is read
        // tells of itself.
        bool stop = false;
        for (uint64_t since = GetTickCount64();;) {
            if (!FindNextChangeNotification(change)) {
                FindCloseChangeNotification(change);  // the folder went: look for it again
                change = INVALID_HANDLE_VALUE;
                break;
            }
            if (GetTickCount64() - since >= kWatchBusyMs) break;
            if (WaitOrUnload(nullptr, kWatchSettleMs) == Woke::kUnload) {
                stop = true;
                break;
            }
            if (WaitForSingleObject(change, 0) != WAIT_OBJECT_0) break;  // quiet since
        }
        if (stop) break;
        PostPrefsCheck();
    }
    if (change != INVALID_HANDLE_VALUE) FindCloseChangeNotification(change);
    return 0;
}

// On the taskbar thread, once it can be posted to. Without the unload's event the thread
// could not be told to end, so nothing watches then and the file is looked at each second.
void StartWatch() {
    if (g_watchThread || !g_unloadEvent) return;
    g_watchThread = CreateThread(nullptr, 0, WatchMain, nullptr, 0, nullptr);
    if (!g_watchThread) Wh_Log(L"prefs.json not watched: %u", GetLastError());
}

// Before the mod's code goes, after g_unloadEvent is set: the thread only ever waits, so it
// ends at once.
void StopWatch() {
    if (!g_watchThread) return;
    if (WaitForSingleObject(g_watchThread, 5000) == WAIT_TIMEOUT) Wh_Log(L"prefs watch still busy");
    CloseHandle(g_watchThread);
    g_watchThread = nullptr;
}

// What the icons show or how they look changed (the settings, a right click): the
// widgets draw again, PillTaskbar's islands hear of it, and the open settings page
// shows it.
void OnShowChanged() {
    for (auto& w : g_widgets) PaintWidget(*w, true);
    PublishFigures();
    if (g_panel && g_panel->page == Page::kSettings) ShowPage(Page::kSettings);
}

void Start() {
    g_queue = winrt::Windows::System::DispatcherQueue::GetForCurrentThread();
    if (!g_queue) {
        Wh_Log(L"no dispatcher queue on the taskbar thread");
        return;
    }
    LoadPrefs();
    g_look = ReadLook();
    RefreshAccent();
    CreateFlyoutWindow();
    g_mem = ReadMem();
    g_percent = int(g_mem.percent + 0.5);
    ReadCpu();  // the first reading, for the first tick to compare with
    PlaceWidgets();
    PublishFigures();
    g_timer = g_queue.CreateTimer();
    g_timer.Interval(std::chrono::seconds(g_refreshSeconds));
    Hold(g_timerHandlers, g_timer.Tick(winrt::auto_revoke, [](auto&&, auto&&) { Tick(); }));
    g_timer.Start();
    g_prefsTimer = g_queue.CreateTimer();
    Hold(g_timerHandlers, g_prefsTimer.Tick(winrt::auto_revoke, [](auto&&, auto&&) { CheckPrefsChanged(); }));
    StartWatch();
    PacePrefsTimer();  // sets the interval and starts it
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
    DestroyFlyoutWindow();
    PublishFigures(true);
    for (auto& w : g_widgets) RemoveWidget(*w);
    g_widgets.clear();
    DropSharedBrushes();
    g_queue = nullptr;
}

}  // namespace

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
    RunOn(PrimaryTaskbar(), Start);
    Worker([] { CheckHelper(); });
}

void Wh_ModBeforeUninit() {
    Wh_Log(L">");
    g_unloading = true;
    if (g_unloadEvent) SetEvent(g_unloadEvent);  // wakes every thread that waits with WaitOrUnload
    StopWatch();  // before Stop lets the queue it posts to go
    RunOn(PrimaryTaskbar(), Stop);
    if (g_subclassed) {
        WindhawkUtils::RemoveWindowSubclassFromAnyThread(g_subclassed, TaskbarSubclass);
        g_subclassed = nullptr;
    }
}

void Wh_ModUninit() {
    Wh_Log(L">");
    for (int i = 0; g_pending > 0 && i < 700; i++) Sleep(10);  // workers poll g_unloading
    // The dispatcher releases a posted task just after it has run; the taskbar thread
    // answers a sent message only once it is back in its message loop, past that.
    if (HWND taskbar = PrimaryTaskbar())
        SendMessageTimeoutW(taskbar, WM_NULL, 0, 0, SMTO_BLOCK | SMTO_ABORTIFHUNG, 1000, nullptr);
    if (g_pending <= 0 && g_unloadEvent) {
        CloseHandle(g_unloadEvent);
        g_unloadEvent = nullptr;
    }
}

BOOL Wh_ModSettingsChanged(BOOL* bReload) {
    *bReload = FALSE;
    int seconds = Clamped(L"widget.refreshSeconds", 1, 10);
    Look look = ReadLook();
    RunOn(PrimaryTaskbar(), [seconds, look] {
        g_refreshSeconds = seconds;
        if (g_timer) g_timer.Interval(std::chrono::seconds(seconds));
        g_look = look;
        for (auto& w : g_widgets) PaintWidget(*w, true);
        PublishFigures();
        ClosePanel();  // the window opens again in the new look
    });
    return TRUE;
}
