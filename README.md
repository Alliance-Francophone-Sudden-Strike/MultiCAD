# MultiCAD with Zoom

**An extension of [MultiCAD](https://github.com/IvanishinV/MultiCAD) by [Vladislav Ivanishin (@IvanishinV)](https://github.com/IvanishinV)**, maintained by the [Alliance Francophone Sudden Strike](https://github.com/Alliance-Francophone-Sudden-Strike).

> **An enormous thanks to @IvanishinV for all the work poured into the original MultiCAD project. It was a long wait of more than 20 years.**

## How to play

[![Revolution banner](./images/revolution-banner.png)](https://sudden-strike-alliance.fr/revolution/)

**Sudden Strike** but modernized with a widescreen menu, AI players, new settings and a brand-new multiplayer lobby.

With Sudden Strike Revolution, you'll also get improved historical accuracy and resilience for all units, better-tuned targeting priorities, and other enhancements that make the gameplay experience more realistic and enjoyable. Bring your friends. :)

**[Join us on Discord!](https://sudden-strike-alliance.fr/discord/)**

## What this fork adds

This version follows upstream MultiCAD 1.2.0: its display modes, its mouse wheel zoom, its autosave and its bug fixes are all here. On top of them:

- **For every game**
  - A resolution that can't be used falls back to the closest one that works, without an error message.
  - `InvertZoom` reverses the wheel.
  - A [menu or game dll under another name](#replacement-menu-or-game-modules) is recognised, and a [profile can be forced](#forcing-a-profile) on an unknown one.
  - Selecting a recon plane that has reached its destination no longer crashes Sudden Strike 2 and Hidden Stroke 2.
  - A [MinGW build](mingw/README.md) for Linux.
- **For Sudden Strike Revolution** (HS2Engine or its `Game_Dll.dll`)
  - [Interface scale](#interface-scale), zoom indicator and middle click back to 1x.
  - MultiCAD leaves out its own autosave and scroll pacing, which the engine already has.

## Installation

1. Download the latest `.zip` from the [Releases](../../releases/latest) page. Your browser may block it because it contains `.dll` files: allow the download explicitly.
2. Extract it into the game's directory, where the game's `.exe` and `.ini` files are.
3. In the game's ini, set **at least one** `SSDraw` entry to `cadMulti_mt.dll`:
   ```ini
   [Game]
   SSDraw1=cad640.dll
   SSDraw2=cad1024.dll
   SSDraw3=cadMulti_mt.dll
   ```
4. Launch the game.

Most games use `sudtest.ini`. The [upstream README](https://github.com/IvanishinV/MultiCAD#installation) lists the exceptions and every supported game.

> [!NOTE]
> If you play with [cnc-ddraw](https://github.com/FunkyFr3sh/cnc-ddraw), add `Borderless=0`: it scales the picture itself.

## Settings

All are optional. Add them to the `[Game]` section of the same ini, then restart the game.

| Setting           | What it does                                                         | Default            |
| ----------------- | -------------------------------------------------------------------- | ------------------ |
| `Resolution`      | Screen size, such as `1600x900`                                      | desktop resolution |
| `FullScreen`      | `0` runs the game in a window                                        | `1`                |
| `Borderless`      | `0` uses the old exclusive 16-bit fullscreen                         | `1` ¹              |
| `Scaling`         | How a smaller picture fills the screen: `smooth`, `sharp`, `stretch` | `smooth`           |
| `ZoomIn`          | How far the wheel zooms in, up to `4`; `1` turns it off ²            | `2`                |
| `ZoomOut`         | How far the wheel zooms out, up to `4`; `1` turns it off ²           | `2`                |
| `ZoomSteps`       | Wheel notches to double the zoom, from `1` to `8`                    | `4`                |
| `ZoomFilter`      | How the zoomed-in map is scaled: `sharp` or `smooth`                 | `sharp`            |
| `InvertZoom`      | `on` reverses the wheel                                              | `off`              |
| `UIToggleKey`     | Letter or digit pressed with Alt to hide the in-game interface       | `Y`                |
| `ScrollPacing`    | `1` scrolls at the same speed on any display                         | `0`                |
| `AutoSaveMinutes` | Multiplayer autosave interval; `0` also turns off drop saves         | `5`                |
| `StatsUrl`        | Server that receives [match results](doc/report-format.md)           | none               |
| `LobbyUrl`        | Server that receives [the games you host](doc/lobby-format.md)       | none               |
| `Log`             | `1` writes what MultiCAD does to `multicad.log`                      | `0`                |

¹ `0` with Sudden Strike Revolution, which ships with cnc-ddraw.
² With Sudden Strike Revolution the zoom can't be turned off: a value below `1.5` counts as `2`.

**Resolution.** Sizes go from 640x480 to 3840x2160. Widths are rounded down to a multiple of 16 and heights to a multiple of 8, so `1366x768` runs as `1360x768`. A size out of range becomes the nearest one in range, and an unreadable value means the desktop resolution. In exclusive fullscreen, if the screen refuses the size, the game takes the nearest one it supports.

**Zoom.** The map zooms around the cursor. Zooming out stops at 3840x2160 or at the size of the map: a 1920x1080 screen can reach 2x, a 2560x1440 screen about 1.4x, and an ultrawide or 4K screen can hardly zoom out or not at all.

**Problems.** To report one, set `Log=1`, repeat it and attach `multicad.log`. After a crash, attach both files from the `multicad_crashes` folder. They can contain file paths, server addresses, player names and chat messages.

### With Sudden Strike Revolution

These need HS2Engine (an `[HS2Engine]` section in the ini) or its release `Game_Dll.dll`.

| Setting                   | What it does                                               | Default |
| ------------------------- | ---------------------------------------------------------- | ------- |
| `UIScale`                 | Bigger interface, from `1` to the screen size / 800x600    | `1`     |
| `ZoomIndicator`           | Where the zoom level shows: `left`, `right` or `hidden`    | `left`  |
| `PersistentZoomIndicator` | `on` keeps it visible while zoomed, not only for 1.5 s     | `off`   |

The middle mouse button brings the battlefield back to 1x.

#### Interface scale

The engine lays out the panels, dialogs, chat and menu on a smaller screen, and MultiCAD scales them to the real one. The battlefield and the strategic map keep their size. For developers: MultiCAD exports `int SetUiScale(float scale, int logicalWidth, int logicalHeight)` and `GetZoomIndicator`. Both return 0 for any other game.

## Advanced

### Replacement Menu or Game Modules

The game finds its two modules by name in the ini, and MultiCAD reads the same keys. A replacement under any name, such as `Module1=Anything.dll`, is recognised:

```ini
[StartUp]
Module1=Menu_Dll.dll
Module2=Game_Dll.dll
```

### Forcing a Profile

MultiCAD identifies a game by a hash of its `game*.dll` and `menu*.dll`. An unknown menu is left alone. An unknown game dll runs at 1024x768, with a message that gives its hash. If you know which version it is based on, force the profile:

```ini
[Game]
GameProfile=SS_2
MenuProfile=SS_2
```

Accepted values: `SS_V1_0`, `SS_V1_2`, `SS_GOLD_RU`, `SS_GOLD_EN`, `SS_GOLD_DE`, `SS_GOLD_FR`, `SS_2`, `SS_RW_V2_3`, `SS_RW_V2_4`, `SS_BLACK_GOLD`, `SS_EUROPE_2015`, `SS_BLACK_SEA`, `SS_HD_V1_1_RU`, `SS_HD_V1_1_EN`, `SS_GOLD_HD_1_2_RU`, `SS_GOLD_HD_1_2_INT`, `HS_2`.

> [!WARNING]
> A profile that doesn't match the dll crashes the game. Remove the line if the game stops starting.

## Fixed game bugs

[doc/bug-fixes.md](doc/bug-fixes.md) lists the bugs of the original games that MultiCAD fixes, by version.

## Building

- **Windows**: open `MultiCAD.sln` in Visual Studio 2022 or later with the C++ build tools, and build `Release`, `Release_MT` or `Debug`.
- **Linux**: run `make` in [mingw/](mingw/README.md).

## License and contact

MIT, see [LICENSE](LICENSE). Copyright on the original work remains with Vladislav Ivanishin. To get in touch, see [CONTACT.md](CONTACT.md).
