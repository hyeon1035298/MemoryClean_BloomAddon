# Memory Clean (Bloom add-on)

[한국어](README.ko.md)

An add-on for the [Bloom](https://github.com/hyeon1035298/Bloom) launcher that puts a small RAM module on the taskbar. It shows memory use, CPU use, or both as two icons. Right-click the icon to switch between memory and CPU, or click it to open a two-page window.

- **Clean**: free memory now, choose which areas to clean, and clean automatically when use passes a percent or every few minutes.
- **Programs**: running programs sorted by memory or CPU, with a button to end one. The list and CPU readings are taken only while this page is open. In Bloom's Default theme the pages are two tabs, while in Glass the list opens from the icon beside the gear.

Programs on the exclusion list keep their memory when the add-on cleans; Bloom is on it from the start. The gear opens the settings: what the icon shows and its style, the areas, automatic cleaning, exclusions and the helper.

On [PillTaskbar](https://github.com/hyeon1035298/PillTaskbar_BloomAddon)'s standalone taskbar, the icon sits next to the clock. On the Windows taskbar and in PillTaskbar compatibility mode, the icon appears in the notification area beside the clock on its own. If you move it into hidden icons, it stays hidden even after an update. PillTaskbar does not need to be on. The add-on runs as its own program and adds no code to File Explorer. Bloom launches a small host program from PillTaskbar, which starts the add-on and keeps it running.

With PillTaskbar and an auto-hide taskbar, PillTaskbar's islands can show the memory and CPU use as these icons too, in the middle island or one in the left or right corner (PillTaskbar's island settings).

## Requirements

- Windows 11, 64-bit
- Bloom 2.0.0 or later

## Install

1. Download `MemoryClean_BloomAddon-<version>.zip` from [Releases](https://github.com/hyeon1035298/MemoryClean_BloomAddon/releases).
2. Unzip it into `%LOCALAPPDATA%\Bloom\user-addons\memory-clean\`. The folder name must be `memory-clean`.
3. Restart Bloom, open Settings › Add-ons and turn on "Memory Clean".

Bloom checks every file against the SHA-256 hashes in `addon.json` before it starts the add-on. To remove the add-on, uninstall the helper first if you installed it (gear › helper), then turn the add-on off and delete the folder.

### The helper (optional)

Without administrator rights the add-on trims the working sets of your own programs. Clearing the standby list, the modified page list, the file cache and the other system-wide lists needs administrator rights. The helper does that part:

- Installing it asks once for administrator rights (one UAC prompt). It copies `MemoryCleanHelper.exe` to `%ProgramFiles%\Bloom Add-ons\MemoryClean\` and registers a scheduled task under `\Bloom\` that runs it with the highest privileges, only when the add-on asks.
- It runs for one request (clean these areas, or end these programs) and exits. It writes its result to `%LOCALAPPDATA%\Bloom\addons\memory-clean\helper-result.json`.
- Cleaning goes through the task with no prompt. Ending a program that runs as administrator asks each time (one UAC prompt per End); the task never ends programs, so no other program of yours can use it to end them without you.
- Uninstalling it (one more UAC prompt) removes the task and, when no other user still has one, the folder.

## Settings

Bloom's settings page for the add-on has the look and the refresh interval:

| Key | Built-in | Other values |
|---|---|---|
| `pill.theme` | `system` (the taskbar's theme) | `dark`, `light` |
| `pill.glass` | `true` | `false` (an opaque window, no blur) |
| `pill.uiStyle` | `default` | `default` (Default) or `dew` (Glass) |
| `widget.refreshSeconds` | `2` | 1 to 10 |

Bloom sets the theme, glass and style to its own. Everything else (areas, automatic cleaning, exclusions, icon style) is in the add-on's own window and is kept in `%LOCALAPPDATA%\Bloom\addons\memory-clean\prefs.json`.

## Build from source

You need a clang that targets `x86_64-w64-mingw32` (llvm-mingw, or the compiler that ships with Windhawk), Python 3, and a bash shell such as Git Bash. The build uses PillTaskbar's add-on tools, so clone both repositories side by side:

```
git clone https://github.com/hyeon1035298/MemoryClean_BloomAddon
git clone https://github.com/hyeon1035298/PillTaskbar_BloomAddon
cd MemoryClean_BloomAddon
export CXX=/path/to/llvm-mingw/bin/clang++.exe   # optional, defaults to Windhawk's compiler
bash build.sh
```

`PILL_ROOT` points `build.sh` at a PillTaskbar_BloomAddon checkout elsewhere. llvm-mingw has no C++/WinRT headers; set `CPPWINRT_INCLUDE` to a folder that the Windows SDK's `cppwinrt.exe` wrote, as the workflow does. The result lands in `build/addon`.

The workflow in `.github/workflows/build.yml` builds every push against the PillTaskbar_BloomAddon commit pinned in `PILL_REF`. A `v*` tag publishes a release with the zip, its SHA-256, and a `SOURCE.txt` that names the commits of both repositories.

## License

The add-on is free software under the GNU General Public License, version 3 only. See `LICENSE`.

The runtime and host bundle MinHook (BSD-2-Clause) and Zydis (MIT). Credits and license texts are in `THIRD_PARTY.md` and, in the release zip, `THIRD_PARTY_NOTICES.txt`.

This program comes with no warranty. It can end programs and clear system memory lists, so use it at your own risk. Windows is a trademark of Microsoft, and this project is not affiliated with Microsoft or Mem Reduct.
