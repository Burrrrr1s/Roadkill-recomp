<p align="center"><img src="icon.png" width="128" alt="Roadkill skull"></p>

# Roadkill recomp

A native Windows version of the PlayStation 2 game **Roadkill**. The game's program has been translated into PC code (a static recompilation), so it runs without an emulator. It adds higher resolutions, widescreen, split screen, and online play on your home network.

**You need your own copy of the game.** The game's disc image is not included, and the game won't run without it.

## What you need

- Windows 10 or 11, 64-bit, with a DirectX 11 graphics card.
- A disc image (`.iso`) of **Roadkill** for PlayStation 2, made from your own disc: the **USA** version (SLUS-20687) or the **Europe** version (SLES-51842). Any file name works.

## How to start

1. Download the zip from the **Releases** page (on the right of the GitHub page) and unpack it anywhere. Keep the three files together: `roadkill.exe`, `avcodec-63.dll`, `avutil-61.dll`.
2. Run `roadkill.exe`.
3. The first time, it asks where your disc image is. Choose your `.iso` file. Your choice is remembered in `roadkill.cfg`, and the game asks again only if the file moves.

The game creates its own files next to the exe: `roadkill.cfg` for settings, `saves\` for your saved games, `textures\` (see below), and `roadkill.log`.

## Controls

Keyboard, Xbox-style (XInput) controllers and PS5 DualSense controllers all work.

| PS2 | Keyboard and mouse | Controller |
|---|---|---|
| D-pad | Arrow keys | D-pad |
| Left stick | A / D left / right; mouse up / down | Left stick |
| Right stick | Mouse left / right; W / S up / down (W forward, S back) | Right stick |
| Cross / Circle / Square / Triangle | X / E / Z / C | A / B / X / Y |
| L1 / R1 | Shift / left mouse button | Shoulder buttons |
| L2 / R2 | Q / right mouse button | Triggers |
| L3 / R3 | Middle mouse button / V | Stick clicks |
| Start / Select | Enter / Backspace | Start / Back |

- Click in the game window to capture the mouse: the pointer hides and stays in the window until you switch away (Alt+Tab).
- Mouse sensitivity: `mouse_speed=` in `roadkill.cfg` (default 12; lower is more sensitive).
- **F11** or **Alt+Enter**: full screen.
- **F8**: change resolution. Resolution and audio (mono, stereo or 5.1) can also be set in the pause menu's Options.
- **Saving:** pause menu → Save Game. This isn't possible during a mission.

## Multiplayer

Multiplayer → **Split-Screen** or **Online**.

- **Split-Screen:** up to 4 players on one PC, one controller each.
- **Online:** up to **4 PCs**, one player each, all on the **same home network**. Internet play isn't supported.
  - **Host a game:** you get an 8-digit code. Give it to the other players. Choose your own car last, once everyone has joined: the game moves on to the arena screen as soon as nobody is still choosing.
  - **Join a game:** type the host's code.
  - The first time you choose Online, you are asked for the name shown in the match. You can change it later in **Options → Online Name**.
  - The first time you host, Windows asks to let the game through its firewall. Allow it, or the other PC can't connect.
  - If the joining PC can't find the game, check that all PCs are on the same network and not on a "guest" Wi-Fi network.
  - **Friends far away:** a virtual LAN such as **ZeroTier** should work, as long as every PC has joined the same ZeroTier network. Windows often treats that network as "Public": in the firewall prompt allow Public networks too, or set the ZeroTier network to Private.

## Languages

English, French, Spanish and Italian: **Options → Language**. The French, Spanish and Italian text comes from the Europe disc of Roadkill (SLES-51842).
- **Playing from the Europe disc:** everything is on it. The movies also play in your language.
- **Playing from the USA disc:** the first time you pick another language, the game looks for a Europe disc image next to your US one, and asks for it if it can't find it. It keeps the text in a `languages` folder next to the exe, so the Europe disc is only needed once. The movies stay in English.

## Textures and replacements

On the first start the game copies all of its textures from your disc image into `textures\extracted`, as PNG pictures. This takes a few seconds and runs in the background.

To replace a texture, save your picture (for example an upscaled one) in `textures\replacements` under the same name, then restart the game. PNG, JPG, TIF and BMP all work. `textures\README.txt` has the details. To extract the textures again, delete `textures\index.txt`.

## Known limits

- Online play is local-network only, for up to 4 PCs.
- Either disc runs the USA version of the game program at 60 frames per second. With the Europe disc, the port makes that program from the disc's own (a small patch inside the exe), so other releases of the game (Japan, other Europe printings) are not accepted.
- Pictures with words in them, speech and movies stay in English.

## Source code

This repository is the source. See [BUILDING.md](BUILDING.md) to build it, and [docs/](docs/README.md) for how the game and the port work. Nothing from the game is in the repository: the build makes its C++ from your own copy of the game's program.

## Licences

- The code of Roadkill recomp is under the **MIT licence** (`LICENSE`).
- Uses **FFmpeg** (libavcodec, libavutil), version 63.30.100, built LGPL-only, as separate DLLs for the game's movies. FFmpeg is licensed under the GNU LGPL 2.1 (`licenses/FFmpeg-LGPL-2.1.txt`). Its source is at https://ffmpeg.org/download.html. You may replace the two DLLs with your own build of the same version.
- Contains the GS swizzle tables from **Play!**, Copyright (c) 2006-2026 Jean-Philip Desjardins, BSD 2-clause licence (`licenses/Play-BSD-2.txt`).

Roadkill is a trademark of its respective owners. This project is not affiliated with or endorsed by them, and it contains none of the game's disc data.
