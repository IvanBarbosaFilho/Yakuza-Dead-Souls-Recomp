<p align="center">
  <img src="packaging/linux/deadsouls.png" width="160" alt="Dead Souls Recomp logo">
</p>

<h1 align="center">Yakuza Dead Souls Recomp</h1>

**Yakuza: Dead Souls (PS3, 2012), recompiled into a real PC program for Linux and Windows.**<br>
No emulator while you play.

[![Latest release](https://img.shields.io/github/v/release/IvanBarbosaFilho/Yakuza-Dead-Souls-Recomp?label=latest&color=b0221e)](../../releases/latest)
[![Linux](https://img.shields.io/badge/Linux-AppImage-FCC624?logo=linux&logoColor=black)](#linux)
[![Windows 10/11](https://img.shields.io/badge/Windows-10%20%7C%2011-0078D6?logo=windows&logoColor=white)](#windows)
[![Renderer: Vulkan](https://img.shields.io/badge/renderer-Vulkan-AC162C?logo=vulkan&logoColor=white)](#how-it-works)
[![60 FPS](https://img.shields.io/badge/frame%20rate-60%20FPS-6250d6)](#what-you-get)

> **Beta.** The game boots and plays through on Linux, but only a few people on a few PCs have played it. Please
> [report](../../issues) what you find.

## What this is

Yakuza: Dead Souls never got a PC version. This port takes the game's PS3 code (the PowerPC main program and its
SPU programs), translates it into C/C++ and compiles it for the PC. The game then runs directly on your CPU, with
its graphics drawn through Vulkan, at 1080p and up, at 60 FPS.

> **You need your own copy of the game.** The release contains the port: the engine, the launcher, the game's
> recompiled code, and two things taken from the game's program that the recompiled code needs to run: its main
> executable (`EBOOT_60.elf` with the 60 FPS patch applied, and `EBOOT.elf` as shipped for 30 FPS mode; the
> recompiled code reads its data from them) and the
> game's shaders already translated to Vulkan (`shader_seed`, so the game does not stutter compiling them). It
> contains **no game data**: models, textures, sound, video and text all come from your own disc, and the port
> does not run without it.

## Install

1. Download the release for your system from the [latest release](../../releases/latest):
   - **Linux:** `DeadSouls-x86_64.AppImage`
   - **Windows:** `DeadSouls-Windows.zip`, unpacked into a folder on a local drive, for example
     `C:\Games\DeadSouls` (not *Program Files*).
2. Start it (`DeadSouls-x86_64.AppImage`, or `Dead Souls Launcher.exe` on Windows). The first time, it opens on
   the **Install** tab.
3. Pick **your game**: the **decrypted** disc image (`.iso`) of the **USA** release, **BLUS-30826 v1.00** (see
   [Which copy of the game](#which-copy-of-the-game)), or its extracted folder that holds `PS3_GAME`. Press
   **Install**.
4. Press **Play**.

The install copies the game into the port's own folder and checks every file against the disc the port was
recompiled from. It needs about 22 GB of free space and takes a few minutes. Your disc image is only read, never
changed.

## What you need

- **Your copy of the game:** see [Which copy of the game](#which-copy-of-the-game) below. Only one version works.
- **A PC with:** 64-bit Linux or Windows 10/11, a CPU with AVX2 (Intel 4th gen / AMD Ryzen or newer), a
  graphics card with Vulkan, 16 GB RAM, about 25 GB of free disk space.

## Which copy of the game

The port is recompiled from one exact release of the game, and **only that release works**:

| | |
|---|---|
| **Game** | Yakuza: Dead Souls |
| **Region** | **USA** (North America), English |
| **Platform** | PlayStation 3, Blu-ray disc |
| **Serial** | **BLUS-30826** (`BLUS30826` inside the disc) |
| **Version** | **1.00** (`APP_VER 01.00` in the disc's `PARAM.SFO`) |
| **Image** | a **decrypted** disc image (`.iso`), or the disc's extracted folder (the one that holds `PS3_GAME`) |

**Not supported:** the European release, the Japanese release (*Ryū ga Gotoku OF THE END*) and the digital (PSN)
version. Install the disc as it is: the port is made from version 1.00.

**Decrypted, not encrypted:** a raw dump of the Blu-ray (for example a Redump-style `.iso` with its separate disc
key) is **encrypted**, and the launcher cannot read the game's files from it. Decrypt it first (for example with
PS3Dec and the disc's key), or use a disc image that is already decrypted (often named `.dec.iso`).

**The image the port was tested with:**

```
Yakuza - Dead Souls (USA).iso
size   21,724,135,424 bytes
SHA-1  62e2f02c6675cc41da4979bfa104a14843e96cc3
MD5    67cb7f713dca7a241853d9e77de8353c
```

Another decrypted image of the same disc may not match these hashes byte for byte, and that is fine: the launcher
does not check the image's hash. It refuses a disc that is not BLUS30826, and after copying it checks the **5,366
game files**, one by one, against the disc the port was made from. If any file is different or missing, the
Install tab says which (the full list is in `work/logs/game_check.txt`). An encrypted image fails this check.

## What you get

- **60 FPS** for the whole game, at its original speed, with the [community frame-rate patch](#credits) built in.
  Or **30 FPS**, as on the PS3, for lighter PCs (*Frame rate* in the launcher's settings, or the *Low* preset): it
  uses less CPU (about a quarter less on the title screen).
- **Fewer pedestrians for lighter PCs:** *Pedestrians* (Normal / Reduced / Minimal) in the launcher's Performance
  page and in F2. Crowded streets cost about a CPU core less on Minimal. The default and the Standard and High
  presets use Reduced, the Low preset Minimal. A change shows at the next area you enter.
- **Smooth 60 FPS while the game loads:** models and enemies streaming in no longer drop the game to 30 FPS.
- **Native 1080p and up:** internal resolution 720p / 1080p / 1440p / 4K, with SMAA or FXAA, MSAA, sharpening
  and anisotropic filtering.
- **Any controller, plug and play,** or keyboard and mouse. You can remap every button.
- **An in-game settings menu,** a frame-rate counter and the original PS3 look on a key.
- **Saves** in the port's folder, in the PS3's own format.
- **Cheats and accessibility options** (F2 → Cheats), all off by default:
  - combat: god mode, one-hit kills, a damage multiplier, infinite Heat, infinite ammo with no reloading,
    infinite items;
  - progress: lots of money, max level on the next kill, infinite ability points;
  - accessibility: automatic QTEs, and holding a button instead of mashing it.

  Money, EXP and ability points changed this way are real: the game writes them into your save the next time it
  saves. Copy your saves first if you want to keep a clean game. A boss stops at 1 HP even with one-hit kills,
  because that is how the game starts its finishing scene.

### Keys

| Key | Action |
|---|---|
| **F1** | fps counter |
| **F2** | the port's settings menu |
| **F3** | your picture vs the original PS3 look |
| **Alt+Enter** | fullscreen |

The game itself uses the controller's buttons. On the keyboard you can remap them in the launcher's **Controls**
tab or in F2 → Controls. The mouse cursor is hidden while you play and comes back with the F2 menu.

## Linux

`DeadSouls-x86_64.AppImage` runs on any recent 64-bit distribution: it carries its own libraries and uses your
system's graphics driver. Make it executable (`chmod +x`) and start it.

Your settings, the installed game, saves and logs are in `~/.local/share/deadsouls-port/`, the in-game menu's
settings in `~/.config/deadsouls-port/`, and the shader cache in `~/.cache/ps3recomp/shader_cache/`.

## Windows

`Dead Souls Launcher.exe` and the `engine` folder next to it are the whole port. Nothing is installed into
Windows and no Visual C++ runtime is needed. Settings (`deadsouls.ini`, `input.toml`), the installed game
(`game\`), saves and logs (`work\`) live in the same folder: move or copy the folder and it still plays. Two
things live outside it: the in-game menu's settings (`%APPDATA%\deadsouls-port`) and the shader cache
(`%LOCALAPPDATA%\ps3recomp\shader_cache`). To uninstall, delete the folder and those two.

The programs are not code-signed, so Windows SmartScreen may warn the first time: **More info → Run anyway**.

## FAQ

**Where are my saves?**
`work/gamedata/dev_hdd0/home/00000001/savedata` inside the port's data folder (Linux:
`~/.local/share/deadsouls-port/`, Windows: the port's folder). They are PS3 saves, so you can copy them in and out.

**Can I use saves from RPCS3?**
Yes: copy the `BLUS30826…` folders from RPCS3's `dev_hdd0/home/00000001/savedata` into the folder above.

**The game looks or runs wrong, freezes, or closes.**
Please [open an issue](../../issues) with your PC's CPU and graphics card, what you were doing, and the log
`work/logs/last_run_err.txt` (the launcher's **Log** tab shows it and opens its folder).

## How it works

- [ps3recomp](https://github.com/sp00nznet/ps3recomp) translates the game's PPU (PowerPC) code, its SPU programs
  and the PS3 firmware modules it needs into C/C++, which clang compiles into the game module
  (`libInfamous2Game_60.so` / `KenzanGame_60.dll`).
- The engine stands in for the PS3 system (files, threads, audio, input, saves, system dialogs) and draws the PS3
  graphics chip's commands with Vulkan at any internal resolution. The game's busiest SPU jobs run as native
  code, and its SPU job chain runs on the PC's own threads.
- The launcher (Rust, egui) installs the game, keeps the settings and starts the engine.

| Folder | What it is |
|---|---|
| [`engine/`](engine/) | The engine: the recompiler (`engine/tools/`) and the runtime (`engine/runtime/`, `engine/libs/`). It comes from [sp00nznet's ps3recomp](https://github.com/sp00nznet/ps3recomp) through the [inFAMOUS 2 port](https://github.com/SamiEnazi/infamous2-port)'s fork and the [Kenzan port](https://github.com/IvanBarbosaFilho/Yakuza-Kenzan-Recomp), with Dead Souls' changes. MIT, [`engine/LICENSE`](engine/LICENSE). |
| `port/` | The engine's executable: the entry point, the game's configuration and its glue. |
| `launcher/` | The launcher. |
| `tools/` | The module builder and the release tools. |
| `packaging/` | The Linux AppImage and the Windows folder (cross-built from Linux). |

<details>
<summary>Building from source</summary>

The build needs your own decrypted `EBOOT.BIN` and the PS3 firmware modules, recompiled with the tools in
`engine/tools/`. Neither the game's code nor the recompiled code is in this repository. On Linux:

```
bash packaging/linux/build_appimage.sh
bash packaging/windows/build_windows.sh   # cross-builds the Windows folder (clang-cl + xwin)
```
</details>

## Credits

- **FlexBy**: the RPCS3 60 FPS patch for this game, which the port applies to the game's code before recompiling
  it.
- **[ps3recomp](https://github.com/sp00nznet/ps3recomp)** by Ned Heller / sp00nznet and its contributors: the
  recompiler and runtime this port is built on (MIT).
- **[inFAMOUS 2 native PC port](https://github.com/SamiEnazi/infamous2-port)** by SamiEnazi and its
  contributors: the engine fork this port started from, with its Vulkan renderer, settings menu and Windows
  support (MIT).
- **[RPCS3](https://github.com/RPCS3/rpcs3)** and its team: the reference we compared the port against, and the
  source of much of what is known about the PS3. **No RPCS3 code is included** (RPCS3 is GPL).
- Third-party libraries, each under its own license: [SDL2](https://libsdl.org) (zlib),
  [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) (Apache-2.0),
  [glslang](https://github.com/KhronosGroup/glslang) (BSD-3 and others),
  [Dear ImGui](https://github.com/ocornut/imgui) (MIT), [SMAA](https://github.com/iryoku/smaa) (MIT),
  [egui](https://github.com/emilk/egui) (MIT/Apache-2.0), [7-Zip](https://www.7-zip.org) (LGPL, shipped
  unmodified for the install), and the Shippori Mincho font (SIL OFL 1.1). Their license files are in
  `engine/third_party/`, `launcher/assets/` and the release's `licenses/` folder.

## Legal

This is a fan project for people who own the game. It is not affiliated with or endorsed by SEGA or Sony
Interactive Entertainment. *Yakuza* / *Ryu ga Gotoku* / *Like a Dragon* is a trademark of SEGA.

This repository contains no game data, firmware or keys. Do not share the game's files or your installed copy.
