# MultiCAD with Zoom

**An extension of [MultiCAD](https://github.com/IvanishinV/MultiCAD) by [Vladislav Ivanishin (@IvanishinV)](https://github.com/IvanishinV)**, maintained by the [Alliance Francophone Sudden Strike](https://github.com/Alliance-Francophone-Sudden-Strike).

> **An enormous thanks to @IvanishinV for all the work poured into the original MultiCAD project. It was a long wait of more than 20 years.**

## How to play

[![Fusion banner](./images/fusion-banner.png)](https://discord.gg/3r2dVBGt7A?utm_source=github)

**Hidden Stroke 2 Fusion** but sharper. Zoom in mid-battle, track your groups, time every zeppelin capture.

With HS2 Fusion, you'll also get improved historical accuracy and resilience for all units, better-tuned targeting priorities, and other enhancements that make the gameplay experience more realistic and enjoyable. Bring your friends. :)

**[Join us on Discord!](https://discord.gg/3r2dVBGt7A?utm_source=github)**

_You can also directly download the latest build from our [releases page](../../releases) and follow the installation instructions there. It should allow you to activate the zoom feature in almost any other Sudden Strike related mod._

## AF MultiCAD feature support

The zoom feature has been confirmed to work in **Sudden Strike 2**, **Hidden Stroke 2**, **Resource War 2.4**, **Europe 2015**, **Sudden Strike Gold HD v1.2** (de, en, fr, ru) with live testing. **Resource War 2.3**, **Black Sea**, **Black Gold**, **Sudden Strike Gold (en)** should also work, but have not been fully tested yet.

> [!NOTE]
> Zoom costs some performance, this is why the CNC DDRAW is required as it mitigates the impact on performance. **A CNC DDRAW version adapted for the Sudden Strike series is included in the release package**.

> More about the CNC: cnc-ddraw can fix compatibility issues in older 2D games, such as black screen, bad performance, crashes or defective Alt+Tab. It does also add new features such as borderless mode, windowed mode and upscaling via shaders. For more information, visit the [cnc-ddraw GitHub page](https://github.com/FunkyFr3sh/cnc-ddraw).

## Installation

1. Download the latest installation `.zip` in the [Releases](../../releases/latest) page. _It is possible that your browser may block the download as the `.zip` file contains `.dll` files, you should be able to bypass this by explicitly allowing the download_.
2. Extract the contents of the `.zip` file into the game's directory (where both the game `.exe` and `.ini` configuration files are located).
3. Open the game's ini in the game folder (`sudtest.ini` for Sudden Strike, or `gulfwar.ini`, `blackgold.ini`, `blacksea.ini`, `euro2015.ini` for the Confrontation titles) and set **at least one** `SSDraw` entry to `cadMulti_mt.dll`. Example:
   > ```ini
   > [Game]
   > SSDraw1=cad640.dll
   > SSDraw2=cad1024.dll
   > SSDraw3=cadMulti_mt.dll
   > ```
4. Launch the game.

## Configuration

### Resolution Setup

The game launches at your desktop resolution by default: no other configuration is needed.

To set a specific resolution, add a `Resolution` line **anywhere after** the `[Game]` header in the game's ini:

> ```ini
> [Game]
> Resolution=1600x900
> SSDraw1=cad640.dll
> SSDraw2=cad1024.dll
> SSDraw3=cadMulti_mt.dll
> ```
>
> Restart the game to apply the change.

> [!NOTE]
> `Resolution` must be between 640x480 and 3840x2160. Out-of-range values are ignored with a message.
> Heights are rounded down to a multiple of 8 and widths to a multiple of 16 so `1366x768` runs as `1360x768`.

### Battlefield Zoom

_Added by this AF version of the MultiCAD. Disabled by default._

Zoom into the battlefield with the **mouse wheel**, from 1x up to 2x in four steps.

With HS2Engine (an `[HS2Engine]` section in the ini) or its AF release `Game_Dll.dll`, the zoom goes from 1x up to 3x in steps of 0.25x. With `ZoomOut=on`, it also goes down to 0.9x, 0.8x and 0.7x. With `SmoothZoom=on`, each wheel step moves smoothly, in 150 ms, and the middle button goes back to 1x the same way; without it, each step jumps. With `ZoomOnCursor=on`, the zoom in goes towards the cursor and the zoom out turns around the screen centre. Without it, a zoom out retraces the zoom in, so it reaches 1x without a slide. Every other game keeps the four steps up to 2x.

> ```ini
> [Game]
> Zoom=on
> ```

| Setting                   | Values                      | Default   | What it does                                          |
| ------------------------- | --------------------------- | --------- | ----------------------------------------------------- |
| `Zoom`                    | `on` / `off`                | `off`     | Enables the feature                                   |
| `ZoomIndicator`           | `left` / `right` / `hidden` | `left`    | Where the level indicator sits                        |
| `ZoomIndicatorShape`      | `squares` / `bars`          | `squares` | Indicator style                                       |
| `ZoomIndicatorScale`      | `1`–`3`, steps of `0.25`    | `1`       | Bigger indicator for high resolutions                 |
| `PersistentZoomIndicator` | `on` / `off`                | `off`     | Keeps the indicator visible while zoomed in           |
| `InvertZoom`              | `on` / `off`                | `off`     | Reverses the wheel direction                          |
| `ZoomOnCursor`            | `on` / `off`                | `off`     | Zooms towards the cursor instead of the screen centre |
| `SmoothZoom`              | `on` / `off`                | `off`     | HS2Engine only: each zoom step moves instead of jumping |

Example configuration:

> ```ini
> [Game]
> Zoom=on
> ZoomIndicator=right
> ZoomIndicatorShape=bars
> ZoomIndicatorScale=1.25
> PersistentZoomIndicator=on
> InvertZoom=on
> ZoomOnCursor=on
> ```

`ZoomIndicatorScale` accepts `1` to `3` in steps of `0.25`. Values outside that range are clamped to the nearest bound and values between steps round to the nearest step, so `1.3` behaves as `1.25`. If your indicator disappears, it is likely that you used a too high value for your current resolution which causes it to be drawn off-screen.

### Render Threads

_Added by this AF version of the MultiCAD. Enabled by default._

Spreads the full-screen copies (fog of war, zoom scaling, presentation) over several CPU cores. The game itself stays single-threaded, so this only helps when these copies are what slows a frame down: zoomed play and scrolling at high resolutions.

Nothing needs to be added to the ini. To go back to a single thread:

> ```ini
> [Game]
> RenderThreads=off
> ```

| Setting         | Values                   | Default | What it does                                                                |
| --------------- | ------------------------ | ------- | --------------------------------------------------------------------------- |
| `RenderThreads` | `off` / `auto` / `1`–`8` | `auto`  | Threads for the full-screen copies; `auto` uses every allowed core, up to 8 |
| `FrameStats`    | `on` / `off`             | `off`   | Writes frame timings to the debug output every 5 seconds (see below)        |

`FrameStats` lines can be read with [DebugView](https://learn.microsoft.com/sysinternals/downloads/debugview), or under Wine with `WINEDEBUG=+debugstr`. For `world` (world render), `zoom` (zoomed presentation), `present` (copy to the screen), `unlock` (final copy), `frame` (time between two frames) and `game` (the rest of the frame: simulation, game logic and the wait for the screen refresh), each line gives the count, the mean and the max, in milliseconds.

<details>
<summary>Other Settings in testing phase only working with Sudden Strike 2 and Hidden Stroke 2</summary>

### Control-Group and Zeppelin Panels

These panels are now part of HS2Engine and of the AF release `Game_Dll.dll` (the `HS2_MOD_GROUP_PANEL` and `HS2_MOD_ZEPPELIN_PANEL` mods). MultiCAD no longer draws them, and it ignores the old `GroupPanel*` and `ZeppelinPanel*` keys.

### In-game UI scale

_Added by this AF version of the MultiCAD, with HS2Engine._

HS2Engine lays out the in-game UI elements (the panels, the status strip, the dialogs) on a smaller logical screen, and the renderer maps it to the real screen. The battlefield and the strategic map keep their size. The key is in the `[Game]` section of the ini that HS2Engine reads:

| Key       | Values                           | Default | Effect                                           |
| --------- | -------------------------------- | ------- | ------------------------------------------------ |
| `UIScale` | `1` to the screen size / 800 × 600 | `1`     | Bigger UI elements for high resolutions          |

> ```ini
> [Game]
> UIScale=1.5
> ```

MultiCAD exports `int SetUiScale(float scale, int logicalWidth, int logicalHeight)` for HS2Engine and honours it only for the HS_2 profile. For any other game dll it returns 0, and HS2Engine keeps the unscaled UI. The in-game menu and the chat are scaled with the other UI elements.

### Replacement Menu or Game Modules

_Added by this AF version of the MultiCAD._

The game binds its two modules by name, from the ini it boots with:

> ```ini
> [StartUp]
> Module1=Menu_Dll.dll
> Module2=Game_Dll.dll
> ```

MultiCAD reads the same two keys, so a replacement menu under any name, for example `Module1=Anything.dll`, is still recognised as the menu module, on disk and when it loads.
No configuration is needed; the usual `menu*.dll` / `game*.dll` names remain the fallback when the keys are absent.

### Forcing a Profile

_Added by this AF version of the MultiCAD. For advanced users._

MultiCAD identifies your game by hashing the code section of its `game*.dll` and `menu*.dll`. A dll it doesn't recognise, like a custom or repacked build, is simply left unpatched: the menu is skipped silently, and the game falls back to 1024x768 with a message naming the hash it computed.

If you know which version a custom dll is based on, you can force the matching profile from the `[Game]` section of the game ini:

> ```ini
> [Game]
> GameProfile=SS_2
> MenuProfile=SS_2
> ```

`GameProfile` covers the game dll, `MenuProfile` the menu dll; set either or both.
Accepted values (case-insensitive):

`SS_V1_0`, `SS_V1_2`, `SS_GOLD_RU`, `SS_GOLD_EN`, `SS_GOLD_DE`, `SS_GOLD_FR`, `SS_2`,
`SS_RW_V2_3`, `SS_RW_V2_4`, `SS_BLACK_GOLD`, `SS_EUROPE_2015`, `SS_BLACK_SEA`,
`SS_HD_V1_1_RU`, `SS_HD_V1_1_EN`, `SS_GOLD_HD_1_2_RU`, `SS_GOLD_HD_1_2_INT`, `HS_2`.

Anything else is ignored and normal detection applies.

> ⚠️ **At your own risk.** Forcing a profile writes jumps at fixed addresses into a dll whose contents haven't been verified. If the profile doesn't match the dll, the game will crash as soon as a patched function runs. Only use this when you know the build your dll came from, and remove the line if the game stops starting.

</details>

## Fixes Added by This AF Version of the MultiCAD

These are on top of the upstream fix list. The ones that apply to the base library are offered upstream as pull requests.

- **Crash when selecting a recon plane** that had reached its destination: a division by zero in the progress-bar drawing. Affects Sudden Strike 2 and Hidden Stroke 2.
- **Crash when opening the strategic map on ultra-wide resolutions** has normally been addressed (needs further testing).
- Rendering was reorganised internally ("world isolation") to keep the frame rate up with the new overlays and zoom enabled.

## Compilation

### Visual Studio (reference build)

Requirements:

- Windows 10 or 11
- Visual Studio 2022 or later
- Visual C++ build tools

Steps:

1. Clone or download this repository.
2. Open `MultiCAD.sln` in **Visual Studio 2022**.
3. Choose the `Release`, `Release_MT` or `Debug` configuration.
4. Build the solution.

### MinGW-w64 cross build (Linux)

_Added by this AF version of the MultiCAD._ The Visual Studio project stays the source of truth; `make` in [mingw/](mingw/) produces the same DLLs on a Linux box with no MSVC. See [mingw/README.md](mingw/README.md).

## License

This project is licensed under the MIT License. See the [LICENSE](LICENSE) file for details. Copyright on the original work remains with Vladislav Ivanishin.

## Contact

For author information and ways to get in touch, see the [Contact Information](CONTACT.md) file.
