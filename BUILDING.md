# Building Roadkill recomp

Roadkill recomp is a *static recompilation*: a tool reads the game's PS2 program and writes it out as C++, which is then compiled for Windows together with a hand-written runtime that stands in for the PS2 hardware. Nothing from the game is in this repository. You make the generated code yourself from your own disc.

## What you need

- Windows 10 or 11, 64-bit.
- [MSYS2](https://www.msys2.org/), with the UCRT64 compiler. In the "MSYS2 UCRT64" shell:
  ```
  pacman -S --needed mingw-w64-ucrt-x86_64-gcc make
  ```
- Your Roadkill (USA) disc image (`.iso`, SLUS-20687), and the file `SLUS_206.87` copied out of it. 7-Zip can open `.iso` files.
- Optional: `SLES_518.42` from the Roadkill (Europe) disc, in the same folder. With it, `make gen` (or `make eupatch`) builds a small patch into the exe (`tools/mkpatch.cpp`, `runtime/eupatch.cpp`) so players can use the Europe disc alone. Without it the build still works but needs the USA disc.

FFmpeg (only the MPEG-2 decoder, LGPL) is included prebuilt in `ffmpeg/`. To build it yourself, see `docs/10-movies.md`.

## Build

In the MSYS2 UCRT64 shell, from this folder:

```
cp /c/path/to/SLUS_206.87 .
make gen vu1        # once: C++ from the game program into gen/, and from its VU1 microcode into gen_vu1/
make -j16           # build/roadkill.exe (no console window) plus the two FFmpeg DLLs
```

- `make gen` takes a minute and writes about 30 MB of C++ (`gen/`).
- The first build of that code takes several minutes. Later builds only recompile what changed.
- Another path to the program: `make gen vu1 ELF=/c/path/to/SLUS_206.87`.

Run `build/roadkill.exe`. On first start it asks for the disc image.

`make test` builds `build/test/roadkill.exe` instead: the same game with a console window, used by the scripted tests. That way a rebuild never has to replace an exe that is running.

## How the code is laid out

| Folder / file | What it is |
|---|---|
| `tools/recomp.cpp` | The recompiler: PS2 (R5900) machine code → C++, one C++ function per game function. |
| `info/` | Function list, jump tables and code pointers for the recompiler, made with Ghidra (docs/01, docs/06). |
| `overrides.txt` | Game functions that the runtime replaces (`name`) or wraps (`wrap:name`: the original stays callable as `O_<address>`). |
| `tools/vu1gen.cpp` | VU1 microcode → C++ (the PS2 vector unit that transforms the 3D graphics). It takes the programs out of the ELF. |
| `runtime/` | The hand-written part: the PS2 machine and everything this port adds. See the table below. |
| `docs/` | Development notes, one subject per file, numbered in the order the work was done. |
| `res/` | Icon. |
| `tools/*.ps1` | Test and file tools (PowerShell): `nettest.ps1` (two copies talking online), `synctest.ps1`, `pod3.ps1` / `pkg.ps1` (the game's archive formats). |

### runtime/

| File | Purpose |
|---|---|
| `main.cpp` | Start: find the disc image, load the program, run it. |
| `ps2rt.h`, `mmi.h` | What the generated code uses: CPU registers, memory access, 128-bit instructions. |
| `rt.h` | Shared declarations of the runtime itself. |
| `memory.cpp` | PS2 memory map: RAM, scratchpad, VU memory, hardware registers. |
| `kernel.cpp` | The PS2 kernel: system calls, interrupts, threads, semaphores. |
| `hw.cpp` | Hardware registers, the DMA controller, VBLANK timing. |
| `vif1.cpp`, `vu1.cpp`, `vu1_core.h`, `vu0.cpp` | Graphics data path: DMA → VIF1 → VU1 programs → GIF. |
| `gs.cpp`, `gs_hw.cpp`, `gs_hw.h`, `gfx.h` | The Graphics Synthesizer: GS commands and video memory, drawn with Direct3D 11. |
| `window.cpp` | The window, keyboard and mouse, settings file (`roadkill.cfg`). |
| `pad.cpp`, `dualsense.cpp` | Controllers: keyboard and mouse, XInput, PS5 controllers; up to 4 players. |
| `spu.cpp` | Sound chip: voice mixer, out through waveOut (mono, stereo, 5.1). |
| `mpeg.cpp` | Movies, through FFmpeg. |
| `iso.cpp` | Reads files from the disc image. |
| `hle.cpp` | Replacements for Sony library functions, and the menu changes (extra Options rows, Quit/Exit Game, saving from the pause menu). |
| `savefile.cpp`, `memcard.cpp` | Saves: one file in `saves/` instead of a memory card. |
| `net.cpp`, `netview.cpp` | Online play on the local network, and one full-screen view per PC. |
| `lang.cpp` | Languages: French, Spanish and Italian text from the Europe disc. |
| `eupatch.cpp` | Europe disc only: makes the USA program from the Europe disc's program with the built-in patch. |
| `texextract.cpp`, `texpack.cpp`, `texpack.h` | Texture export (`textures/extracted`) and replacement (`textures/replacements`). |

### Reading the runtime

- **Addresses.** Game code is named after its address: `F_001c9608` is the game function at 0x001c9608; `FUN_001c9608` is the same function in Ghidra and the docs. A comment next to an address says what it is.
- **Replacing a game function.** `HLE(001c9608) { ... }` (in hle.cpp) or `void F_001c9608(R5900 *c)` replaces it. Its address must be listed in `overrides.txt`; then run `make gen`.
- **Arguments.** `R5900 *c` is the CPU. Arguments are `arg(c, n)` (registers a0..a3, t0..t3), and the return value is set with `ret(c, v)`. `rd32(addr)` / `wr32(addr, v)` access game memory.
- **Test switches.** Environment variables starting with `RK_` are switches for testing. Each is described where it is read (for example `RK_INPUT`: a scripted controller, in pad.cpp).

Code style: `.clang-format` (run `clang-format -i runtime/*.cpp runtime/*.h tools/*.cpp`). The generated folders `gen/` and `gen_vu1/` are not formatted and not committed.
