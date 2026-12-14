# Mod Loader for GTA San Andreas Android (2.11)

A port of [Mod Loader](https://github.com/thelink2012/modloader) to **GTA San Andreas for Android, version 2.11
(classic, `com.rockstargames.gtasa`)**. It is not for the Definitive Edition.

It works the way the PC version does: put a mod in its own folder inside `modloader/`, start the game, and the mod is
loaded. You don't replace game files and you don't edit archives.

This repository holds only what the Android build uses: the parts of upstream's core, plugins and libraries it
compiles, plus the Android code. The full PC project is at [thelink2012/modloader](https://github.com/thelink2012/modloader).

## Using it

The mods folder is `Android/data/com.rockstargames.gtasa/files/modloader/` on the phone's storage, or another folder
when the process sets `ML_GAME_ROOT` to its parent before loading Mod Loader (the morphe patches set
`/storage/emulated/0/GTASA` once the game has All files access). The game creates it on the first run. Put each mod in its own subfolder. The log is `modloader/modloader.log`.

Loose game files in `Android/data/com.rockstargames.gtasa/files/` (the game folder) replace the APK's own copies, for
packs made that way (for example a `texdb/` texture pack or `data/` files). A file in a mod folder still comes first.

| Mod content | Plugin | Notes |
|---|---|---|
| Data files (`handling.cfg`, `gta.dat`, `*.ide`, `carcols`, `timecyc`, ...) | std.data | upstream plugin; files are merged with the stock ones |
| Text (`*.fxt`, `*.gxt`) | std.text | upstream plugin; a `.gxt` (PC 8-bit or mobile 16-bit) named like the game's language file (`american.gxt` ...) adds and replaces single texts |
| Scripts (`main.scm`, ...) | std.scm | upstream plugin |
| Models and streamed files (`*.dff`, `*.col`, `*.ifp`, `*.ipl`, `*.rrr`, `nodes*.dat`, `*.scm` in img folders, `.img` folders) | std.stream | Android rewrite; packed into one cached IMG at startup, except a mod `.img` that a gta.dat `IMG` line names (from the mod's `loader.txt`): the game opens that one in place |
| CJ's clothes (a `*.dff` named like one in `player.img`) | std.stream | the game gets a cached copy of `player.img` with the mod's models in their place; clothes textures go by name like any other |
| Textures: PC `*.txd`, or `<texture name>.png` | std.stream | PC TXDs are converted to PNG once and cached; textures are replaced by name, and new names are added |
| Texture databases: `texdb/<name>/<name>.txt` and `src/*.png` | std.stream | loaded when a model of the image `<name>.img` streams in (the game names a model's database after its image); textures load from the PNGs. `tools/eagle/convert.py` in the limit adjuster writes them |
| `effects.fxp`, grass and plant models | std.fx | Android rewrite |
| Native plugins (`*.so`, arm64-v8a) | std.asi | Android rewrite; the `.so` is loaded at startup the way PC loads an `.asi` |
| AML mods (`*.so` built for AndroidModLoader) | std.asi + `libAML.so` | Mod Loader provides AML's interface (1.4.1); `libGTASA.so` is mapped to `libGame.so` |
| Sounds: `<PAK>/Bank_NNN/sound_NNN.wav` or `.mp3`; music and streams: `<ARCHIVE>/Track_NNN.mp3` | std.bank | Android rewrite; replaces single entries of `audio/sfx/*.osw` and `audio/streams/*.osw` |

### In-game menu

Options has a **Mod Loader** tile, the Android counterpart of the PC menu. It is built from the game's own menu screens,
so it looks and works like the other options pages (touch or controller).

- **Mod Loader:** Mods, Load mods, Plugins, Log, Log file opens, Debug, Restart game.
- **Mods:** every mod with its state and priority. Tap one to turn it on or off or to change its priority, or to
  edit its `.ini` files. A tap toggles 0/1 and true/false, and steps through a `{a|b|c}` or `{0=Off|1=On}` in the
  key's comment; numbers and text open Android's keyboard (a `{min..max}` in the comment limits the number).
- **Restart game** (on each page) says whether a change made since the start still needs a restart, and restarts
  the game when tapped.
- **Debug:** set the time, freeze time, set or freeze the weather, and the game's cheats (health, armour and money,
  weapons, wanted level up and down, invincibility, never wanted, jetpack), and a car spawned in front of the
  player. These apply at once.

Changes are saved to `modloader.ini` and `.data/config.ini`, as on PC. Mods turned on or off, priorities, Load mods
and Plugins apply when the game next starts; a plugin's settings apply at once where the plugin supports it (below).
Set `EnableMenu = false` in `.data/config.ini` to hide the tile.

### Live settings (for plugin authors)

PerfBoost, PerfOverlay, Project2DFX and SkyGFX take their setting changes while the game runs, and new plugins should
too (Open Limit Adjuster sizes the game's pools at startup, so its settings always need a restart). A plugin exports

```c
extern "C" __attribute__((visibility("default"))) int ML_ConfigChanged(const char* ini);
```

and Mod Loader calls it on the game's main thread, between frames, whenever an `.ini` in the plugin's folder is
written: at once when the menu writes it, within a second when another app does. `ini` is the file's absolute path
(`ML_PLUGIN_DIR` is only set while the plugin loads). The plugin reads the file again and applies what it can, and
returns 0 if every value now in the file has taken effect, or 1 if some take effect only at the next start. The menu's
Restart game row shows that answer, and the log has a line for each change. A plugin without the function still loads;
any change to its settings then shows as needing a restart.

The usual shape: keep a copy of the settings that only work at startup (ones that size a pool, build a shader or
install a hook), and after reading the file put those back, returning 1 if any differed. Install hooks whose effect a
setting turns off whatever the setting is at startup, and make them do nothing when it's off, so it can be turned on
later. The C declarations are in `compat/ml_android.h`.

Limits:
- Mod files (models, textures, data, sounds) are read at startup: adding, changing or removing them needs a restart.
- PC `.asi`, `.dll` and `.cleo` plugins can't run on Android. The log names them.
- AML mods made for 2.10 load, but a mod that uses hard-coded 2.10 addresses (instead of symbol names) won't work
  right on 2.11 and needs a 2.11 build. Logcat tag `AML` lists each game symbol a mod could not find.
- AML features not provided: the saved key/value store (MLS), toasts and dialogs (logged only), `HookInline`, Java,
  asset and download helpers, MD5, and mod dependency checks.
- WAV sounds must be mono 16-bit PCM, and stream tracks must be MP3.
- 4-bit palette textures are skipped.

## Building

Clone with `--recursive` (ShadowHook is a submodule), or run `git submodule update --init` after cloning. You need the
Android NDK (r27) and CMake with Ninja.

```bash
ANDROID_NDK=/path/to/ndk ./build.sh
```

The libraries are written to `build/`: `libmodloader.so`, the `libstd.*.so` plugins and `libshadowhook_nothing.so`.

## Installing

`tools/patch_apk.sh` takes your own copy of the game's APK. It adds a `System.loadLibrary("modloader")` call right after
the game loads `libGame.so`, copies the built libraries into the APK and signs it with a local debug key. Every other
entry of the APK is kept as it was.

```bash
tools/patch_apk.sh base.apk build/ gtasa-modloader.apk
```

### Rooted phones

The Zygisk module loads Mod Loader into the game from the Play Store, unmodified. It needs Magisk with Zygisk, or
KernelSU/APatch with Zygisk Next. Build it with `zygisk/build.sh` after `build.sh`, install
`zygisk/out/gtasa-modloader-zygisk.zip` and reboot. `adb logcat -s MLZygisk modloader` shows `Mod Loader loaded`.

On a rooted device with a patched APK, `tools/push_libs.sh` copies a fresh build into the installed game without
reinstalling it. Set `ADB_DEVICE` first.

No game files are included in this repository. You need your own legal copy of the game.

## How it works

- The upstream core (`src/core`) and plugins (`src/plugins`) are compiled for Android. Upstream files changed for
  Android keep the change in `__ANDROID__` blocks or mark it with an `// android:` comment.
- `compat/` holds the Win32 surface the core uses, implemented on POSIX, plus replacements for the x86 injector
  headers. It also translates the PC addresses that upstream plugins hook into the Android game's exported symbols.
- `android/` has the entry point, the crash log, the in-game menu and the file funnel. Every game read goes through `NvFOpen`, which is
  hooked once and offers each path to the plugins. The same folder holds the Android plugins listed above.
- Hooks use [ShadowHook](https://github.com/bytedance/android-inline-hook). They are found through exported symbol
  names, and code layout is checked before a hook is installed, so nothing depends on a fixed address.

## Credits

- **Mod Loader** by [LINK/2012 (thelink2012)](https://github.com/thelink2012/modloader) and its contributors. This port
  is built on its core, its plugins and its design. Its license (`LICENSE`) applies.
- **ShadowHook** (Android inline hook) by ByteDance, MIT license, `third_party/shadowhook/LICENSE`.
- [PabloModsx/gta-android](https://github.com/PabloModsx/gta-android) and
  [Almamu/gtasa-pc-matching](https://github.com/Almamu/gtasa-pc-matching) were the decompilation references used to map
  the PC game to the Android build.
- [AML (AndroidModLoader)](https://github.com/RusJJ/AndroidModLoader) by RusJJ: the APK patching approach in
  `tools/patch_apk.sh` follows AML's injector.
- Libraries vendored by upstream: Boost, cereal, tinympl, utf8-cpp. zlib (from the NDK) is used for PNG writing.
- Android port by [RAZORRZR0](https://github.com/RAZORRZR0).

Grand Theft Auto and San Andreas are trademarks of Take-Two Interactive Software. This project is not affiliated with
or endorsed by Rockstar Games or Take-Two Interactive.
