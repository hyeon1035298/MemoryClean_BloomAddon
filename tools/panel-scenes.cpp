// SPDX-License-Identifier: GPL-3.0-only
//
// The memory window's and the taskbar icons' pictures, for PillTaskbar's picture host (its tools/panel-host.h and
// tools/build-panel-host.sh). Compiled right after mod/memory-clean.wh.cpp, in the same unit. Nothing is started or
// read: the figures, the programs and the preferences are made up here.

#include "panel-openings.h"

namespace {

constexpr uint64_t kMb = 1ull << 20, kGb = 1ull << 30;
constexpr uint64_t kSecond = 10'000'000ull;  // of a FILETIME

uint64_t Tenths(int tenths) {
    return uint64_t(tenths) * kGb / 10;
}

// The figures at a memory use of `percent`, and the preferences as they are at first, with a cleaning at 11:20.
void Pretend(int percent) {
    constexpr uint64_t kSince = 51 * 60;  // the host's clock stands at 12:11
    g_mem = {.percent = double(percent),
             .total = Tenths(160),
             .used = percent == 32 ? Tenths(52) : Tenths(160) * uint64_t(percent) / 100,
             .commit = percent == 32 ? Tenths(144) : Tenths(272),
             .commitLimit = Tenths(320),
             .cache = Tenths(42)};
    g_percent = percent;
    g_cpu = 18;
    g_prefs = {};
    g_prefs.lastCleanAt = NowFiletime() - kSince * kSecond;
    g_prefs.lastFreed = Tenths(11);
    g_prefs.exclude = {L"bloom.exe"};
    g_helper = HelperState::kReady;
    g_cleaning = false;
    g_toastText.clear();
}

// `room`: the height its screen has for the window.
void Open(double room = INFINITY) {
    g_panel = std::make_unique<PanelState>();
    g_panel->room = room;
    BuildBubble(DarkOn(nullptr));
}

panel::Shot Shoot() {
    const bloom::Look& look = *g_panel->look;
    return {g_panel->bubble, ui::ShadowInk(look), ui::ShadowForm(look)};
}

panel::Shot Clean(int percent, void (*change)() = nullptr) {
    Pretend(percent);
    if (change) change();
    Open();
    return Shoot();
}

panel::Shot Cpu(int percent) {
    auto shot = Clean(percent);
    ShowCpu(true);
    return shot;
}

// With the pointer on the commit.
panel::Shot Cache() {
    auto shot = Clean(32);
    ShowCache(true);
    return shot;
}

struct Sample {
    PCWSTR file, name;
    int count, mb;
    double cpu;
    bool admin = false, hung = false;
};
constexpr Sample kSamples[] = {
    {L"browser.exe", L"Browser", 14, 2310, 6.2},
    {L"editor.exe", L"Photo Editor", 1, 1480, 34},
    {L"player.exe", L"Media Player", 1, 640, 2.1, false, true},
    {L"notes.exe", L"Notes", 2, 410, 0.4},
    {L"explorer.exe", L"Windows Explorer", 1, 320, 0.9},
    {L"backup.exe", L"Backup and Restore Assistant", 1, 280, 0.2, true},
    {L"mail.exe", L"Mail", 3, 260, 0.1},
    {L"terminal.exe", L"Terminal", 2, 190, 0},
    {L"calendar.exe", L"Calendar", 1, 150, 0},
    {L"music.exe", L"Music", 1, 130, 1.3},
    {L"weather.exe", L"Weather", 1, 90, -1},
};

Reading Running() {
    Reading reading;
    DWORD pid = 1000;
    for (auto& s : kSamples) {
        auto& program = reading.programs[s.file];
        program.file = s.file;
        for (int i = 0; i < s.count; i++) program.targets.push_back({pid += 4, 1, s.mb * kMb / s.count});
        program.mem = s.mb * kMb;
        program.admin = s.admin;
        program.hung = s.hung;
        reading.processes += s.count;
        g_panel->known[s.file] = s.name;
        g_panel->tickCpu[s.file] = s.cpu;
    }
    return reading;
}

// The programs page; `change` alters it once its rows are there.
panel::Shot Programs(const std::wstring& filter = {}, void (*change)() = nullptr, bool sortCpu = false) {
    Pretend(32);
    g_prefs.sortCpu = sortCpu;
    Open();
    g_panel->filter = filter;
    DrawPage(Page::kPrograms);
    auto reading = Running();
    DrawPrograms(reading);
    if (change) {
        change();
        for (auto& [key, row] : g_panel->rows) PaintRow(*row);
        reading = Running();
        DrawPrograms(reading);
    }
    return Shoot();
}

panel::Shot Settings(void (*change)() = nullptr) {
    Pretend(32);
    if (change) change();
    Open();
    for (auto& s : kSamples) g_panel->known[s.file] = s.name;
    DrawPage(Page::kSettings);
    return Shoot();
}

// All of the settings, as one tall window.
panel::Shot SettingsWhole(void (*change)() = nullptr) {
    auto shot = Settings(change);
    auto& p = *g_panel;
    p.pageHost.Child(
        ui::FitRoom(*p.look, BuildSettings(*p.look, *p.tones), ui::Inner(*p.look, p.look->size.wide), INFINITY));
    ui::FitBubble(*p.look, g_look.glass, p.bubble);
    return shot;
}

panel::Shot Picker() {
    Pretend(32);
    Open();
    for (auto& s : kSamples) {
        g_panel->known[s.file] = s.name;
        if (!Protected(s.file)) g_panel->running[s.file] = s.file;
    }
    DrawPage(Page::kPick);
    return Shoot();
}

// A page on a screen too low for it.
panel::Shot Low(Page page) {
    constexpr double kLow = 330;
    Pretend(32);
    g_helper = HelperState::kMissing;
    Open(kLow);
    if (page != Page::kClean) DrawPage(page);
    return Shoot();
}

// The taskbar's icons in one of its ways, on a strip of it: at a usual use, over the amber line, over the red one and
// under the pointer.
panel::Shot Tray(Show show, IconStyle style, bool column = false) {
    static std::vector<std::unique_ptr<Widget>> widgets;
    widgets.clear();
    auto strip = column ? ui::VStack(16) : ui::HStack(16);
    if (column) {
        strip.Width(48);
        strip.Padding({0, 16, 0, 16});
    } else {
        strip.Height(48);
        strip.Padding({16, 0, 16, 0});
    }
    strip.Background(ui::Brush(LookOf(DarkOn(nullptr)).solid));
    for (int percent : {32, 84, 93, 100}) {
        Pretend(percent);
        g_prefs.show = show;
        g_prefs.icon = style;
        g_cpu = percent == 100 ? 7 : percent;
        auto& w = widgets.emplace_back(BuildWidget(nullptr));
        w->hover = percent == 100;
        strip.Children().Append(w->root);
        PaintWidget(*w, true);
    }
    return {strip};
}

// No press reaches a cleanup or an end command. Only the readings above are put on the pages.
panel::Shot FocusReadings() {
    panel::Front front;
    auto flyout = ui::BareFlyout(Clean(32).element);
    flyout.ShowAt(front.anchor);
    if (!panel::PumpUntil(3000, [&] { return flyout.IsOpen(); }))
        throw winrt::hresult_error(E_FAIL, L"the memory window did not open");
    panel::PumpUntil(200, nullptr);
    auto& p = *g_panel;
    using wux::Automation::AutomationProperties;
    if (!p.figure.Focus(wux::FocusState::Keyboard) || !panel::PumpUntil(1000, [&] { return p.cpuShown; }) ||
        AutomationProperties::GetHelpText(p.figure).empty())
        throw winrt::hresult_error(E_FAIL, L"no CPU reading on focus");
    if (!p.details.Focus(wux::FocusState::Keyboard) ||
        !panel::PumpUntil(1000, [&] { return p.cacheLine.Visibility() == wux::Visibility::Visible; }) ||
        AutomationProperties::GetHelpText(p.details).empty())
        throw winrt::hresult_error(E_FAIL, L"no cache reading on focus");
    auto tabs = p.tabs.root;
    auto selected = [&](int at) {
        return tabs && tabs == p.tabs.root && p.tabs.s && p.tabs.s->keys.size() == 2 && p.tabs.s->on == at &&
               p.tabs.s->keys[at].IsChecked().Value() && !p.tabs.s->keys[1 - at].IsChecked().Value();
    };
    if (!selected(0)) throw winrt::hresult_error(E_FAIL, L"missing memory tabs or no clean selection");
    DrawPage(Page::kPrograms);
    if (!selected(1)) throw winrt::hresult_error(E_FAIL, L"the program tab lost its selection or was replaced");
    auto reading = Running();
    DrawPrograms(reading);
    panel::PumpUntil(150, nullptr);
    auto& row = *FindRow(L"editor.exe");
    if (!row.kill.root.Focus(wux::FocusState::Keyboard) ||
        !panel::PumpUntil(1000, [&] { return row.kill.root.Opacity() == 1; }) ||
        row.memText.Visibility() != wux::Visibility::Visible)
        throw winrt::hresult_error(E_FAIL, L"no end key or memory reading on focus");
    g_prefs.sortCpu = true;
    reading = Running();
    DrawPrograms(reading);
    panel::PumpUntil(150, nullptr);
    if (row.kill.root.FocusState() != wux::FocusState::Keyboard || !flyout.IsOpen())
        throw winrt::hresult_error(E_FAIL, L"the focus did not follow the program");
    row.asked = row.targets;
    PaintRow(row);
    reading = Running();
    reading.programs[L"editor.exe"].targets.front().created++;
    DrawPrograms(reading);
    if (!row.asked.empty() || row.root.Child() != row.line)
        throw winrt::hresult_error(E_FAIL, L"a replacement program kept an old question");
    // Rebuilding an open flyout must preserve both radio groups, not just the order of its rows.
    BuildBubble(!p.look->dark, p.page);
    flyout.Content(p.bubble);
    tabs = p.tabs.root;
    reading = Running();
    DrawPrograms(reading);
    panel::PumpUntil(150, nullptr);
    auto cpu = FindDescendant(
        p.pageHost,
        [](const wux::FrameworkElement& child) {
            auto key = child.try_as<wuxc::RadioButton>();
            return key && AutomationProperties::GetName(key) == T(L"CPU순", L"By CPU") && key.IsChecked().Value();
        },
        32);
    if (!selected(1) || !cpu || p.order.empty() || p.order.front() != L"editor.exe")
        throw winrt::hresult_error(E_FAIL, L"the theme change lost the program tab or CPU selection");
    // Going back needs no process reading. Exercise the radio's Checked handler, not DrawPage.
    auto clean = p.tabs.s->keys.front();
    if (!clean.Focus(wux::FocusState::Keyboard)) throw winrt::hresult_error(E_FAIL, L"the clean tab cannot take focus");
    clean.IsChecked(true);
    if (!panel::PumpUntil(1000, [&] { return p.page == Page::kClean && selected(0); }) ||
        clean.FocusState() != wux::FocusState::Keyboard || p.list || !flyout.IsOpen())
        throw winrt::hresult_error(E_FAIL, L"the clean tab did not return to the gauge");
    flyout.Hide();
    if (!panel::PumpUntil(3000, [&] { return !flyout.IsOpen(); }))
        throw winrt::hresult_error(E_FAIL, L"the memory window did not close");
    ClosePanel();
    return Programs({}, nullptr, true);
}

panel::Shot Opened() {
    panel::Front front;
    int page = 0;
    panel::Openings(
        front, "memory",
        [&] {
            switch (page++ % 4) {
                case 0:
                    return ui::BareFlyout(Clean(32).element);
                case 1:
                    return ui::BareFlyout(Programs({}, [] {
                                              auto row = FindRow(L"browser.exe");
                                              row->asked = row->targets;
                                          }).element);
                case 2:
                    return ui::BareFlyout(Settings().element);
                default:
                    return ui::BareFlyout(Picker().element);
            }
        },
        ClosePanel);
    return Clean(32);
}

}  // namespace

void panel::Restyle() {
    g_look = ReadLook();
    MixTones();
    RefreshAccent();
}

std::vector<panel::Scene> panel::Scenes() {
    std::vector<panel::Scene> scenes{
        {L"clean", [] { return Clean(32); }},
        {L"clean-full", [] { return Clean(93); }},
        {L"clean-half", [] { return Clean(62); }},
        {L"clean-brim", [] { return Clean(100); }},
        {L"cpu", [] { return Cpu(32); }},
        {L"cpu-full", [] { return Cpu(93); }},
        {L"cache", [] { return Cache(); }},
        {L"cleaning", [] { return Clean(32, [] { g_cleaning = true; }); }},
        {L"never", [] { return Clean(32, [] { g_prefs.lastCleanAt = 0; }); }},
        {L"yesterday", [] { return Clean(32, [] { g_prefs.lastCleanAt -= 24 * 3600 * kSecond; }); }},
        {L"helper", [] { return Clean(32, [] { g_helper = HelperState::kMissing; }); }},
        {L"helper-old", [] { return Clean(93, [] { g_helper = HelperState::kOld; }); }},
        {L"auto", [] { return Clean(32, [] { g_prefs.autoPercentOn = true; }); }},
        {L"auto-both",
         [] {
             return Clean(32, [] {
                 g_prefs.autoPercentOn = g_prefs.autoIntervalOn = true;
                 g_helper = HelperState::kMissing;
             });
         }},
        {L"programs", [] { return Programs(); }},
        {L"programs-cpu", [] { return Programs({}, nullptr, true); }},
        {L"programs-search", [] { return Programs(L"no"); }},
        {L"programs-none", [] { return Programs(L"zebra"); }},
        {L"programs-row", [] { return Programs({}, [] { FindRow(L"player.exe")->hover = true; }); }},
        {L"programs-ask",
         [] {
             return Programs({}, [] {
                 Row* row = FindRow(L"browser.exe");
                 row->asked = row->targets;
             });
         }},
        {L"programs-toast", [] { return Programs({}, [] { SetToast(L"Browser", 14, 0, 0, 2310 * kMb, false); }); }},
        {L"programs-gone", [] { return Programs({}, [] { SetToast(L"Browser", 0, 0, 0, 0, false); }); }},
        {L"programs-left", [] { return Programs({}, [] { SetToast(L"Notes", 1, 1, 1, 0, false); }); }},
        {L"settings", [] { return Settings(); }},
        {L"settings-whole",
         [] {
             return SettingsWhole([] {
                 g_prefs.autoPercentOn = true;
                 g_prefs.icon = IconStyle::kSolid;
                 g_prefs.exclude = {L"bloom.exe", L"editor.exe"};
             });
         }},
        {L"settings-bare",
         [] {
             return SettingsWhole([] {
                 g_prefs.show = Show::kCpu;
                 g_prefs.icon = IconStyle::kLine;
                 g_prefs.exclude.clear();
                 g_helper = HelperState::kMissing;
             });
         }},
        {L"picker", [] { return Picker(); }},
        {L"low-clean", [] { return Low(Page::kClean); }},
        {L"low-settings", [] { return Low(Page::kSettings); }},
        {L"tray-column", [] { return Tray(Show::kBoth, IconStyle::kFill, true); }},
    };
    constexpr std::pair<Show, PCWSTR> kShows[] = {
        {Show::kMemory, L"memory"}, {Show::kCpu, L"cpu"}, {Show::kBoth, L"both"}};
    constexpr std::pair<IconStyle, PCWSTR> kStyles[] = {
        {IconStyle::kLine, L"line"}, {IconStyle::kFill, L"fill"}, {IconStyle::kSolid, L"solid"}};
    for (auto [show, what] : kShows)
        for (auto [style, how] : kStyles)
            scenes.push_back({std::wstring(L"tray-") + what + L"-" + how, [show, style] { return Tray(show, style); }});
    if (wcsstr(GetCommandLineW(), L"openings")) scenes.push_back({L"openings", Opened});
    if (wcsstr(GetCommandLineW(), L"focus")) scenes.push_back({L"focus", FocusReadings});
    return scenes;
}
