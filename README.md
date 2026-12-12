# Winlanders

Winlanders runs two Wii games natively on Windows, as a real Windows program rather than through an
emulator: **Skylanders: Spyro's Adventure** and **Skylanders: Giants**. It recompiles the game's PowerPC
code into native x86-64 code ahead of time, and rebuilds the parts of the Wii the game relies on (operating
system services, graphics, sound, disc, saves, controllers and the Portal of Power) in software.

> **Made entirely with Claude Code.** All of Winlanders (the recompiler, the runtime, the tools and this
> documentation) was written using [Claude Code](https://claude.com/claude-code), Anthropic's AI coding tool.

> **Bring your own game.** Winlanders contains no game: no game code, no game data and no console keys.
> To play, you need **your own disc image** of a supported game, dumped from a disc you own, and the **Wii
> common key from your own console**. Winlanders builds everything else from those on your PC.

## Supported games

| Game | Disc | Game ID |
|---|---|---|
| Skylanders: Spyro's Adventure | European release, revision 3 | `SSPP52` |
| Skylanders: Giants | European release, revision 0 | `SKYP52` |

Winlanders checks the game's program on the disc byte for byte, and other releases and revisions are refused.
Disc images can be `.wbfs` or `.iso`.

## Playing

### What you need

- **Windows 10 or 11, 64-bit.** You also need a **CPU with AVX2** (Intel Haswell / AMD Ryzen or newer) and a
  Direct3D 11 graphics card.
- **Your disc image** (`.wbfs` or `.iso`) of a supported game, dumped with your own Wii from a disc you own
  (for example with CleanRip or a USB loader).
- **Your console's key dump**: `keys.bin` or `otp.bin` from your own Wii, made with BootMii. Winlanders only
  needs the common key inside it, which decrypts the disc image. It asks for this file once and keeps the key in
  `keys\common-key.bin`.
- About **300 MB of free disk space** per game while it is first prepared (the finished game code is about 50 MB), and a few minutes for that first start.

### First start

1. Download a release and extract it to a folder of its own.
2. Put your disc image (or both, one per game) next to `winlanders.exe`.
3. Start `winlanders.exe`. When you have both games, it asks which one to play.
4. When asked, choose your `keys.bin` / `otp.bin`. (Or put it next to `winlanders.exe` beforehand.)
5. **On the first start with each game**, a window shows *Preparing ...*. Winlanders reads the game's program
   from your disc, recompiles it and builds `game\<game>.dll` with the compiler included in the release
   (`toolchain\`). That takes a few minutes (under a minute on a fast 8-core PC) and happens once per game.
   After an update to Winlanders it can happen once more.

After that the game starts directly. Saves go to `nand\`, Portal of Power figures to `figures\`, and settings
to `winlanders.ini`.

### Controls

Keyboard and mouse, or an Xbox-style controller (XInput).

- The mouse cursor is the Wii Remote pointer.
- **WASD** moves the Nunchuk stick; **left / right mouse button** are **A / B**.
- **F2** opens the in-game menu: the portal and team builder, video and sound settings, rebindable controls, and switching games.
- **F11** toggles fullscreen.
- **Motion controls** (optional, F2 > Controls, off by default): with *Mouse motion*, flick the mouse to swing
  the Wii Remote (wiggle it to shake) and turn the wheel to twist it. With *Controller motion*, the triggers
  twist the remote as far as you press them and a flick of the right stick swings it. *Flick sensitivity*
  sets how fast a flick must be. The motion keys (twist, tilt, shake) work either way.
- **Rumble:** when the game makes the Wii Remote vibrate, the controller vibrates too (F2 > Controls >
  *Controller rumble*, on by default).

Every binding is listed and can be changed in `winlanders.ini` (`[Input]`, `[Controller]`) or in the F2 menu.

### Magic items and Adventure Packs

F2 > Portal also has the magic items and Adventure Packs. Click one to put it on the portal next to your
Skylander, and click again to take it off. The portal holds one item at a time, as the game expects (only one
magic item is active at once): putting another on takes the last one off. Placing an Adventure Pack unlocks its level, as the real toy does.
Spyro's Adventure has 8 magic items and 5 Adventure Packs (Dragon's Peak, Empire of Ice, Pirate Seas,
Darklight Crypt, Volcanic Vault); Giants adds the Platinum Hidden Treasure, the Dragonfire Cannons and the
Scorpion Striker Catapult.

## Known issues

- **Controller motion and rumble are untested on real controllers.** Mouse motion is tested.
- **Swing direction:** which way the game reads a swing ("up" / "right" on the Wii Remote) is not yet verified.
- **Skylanders: Giants** has had less play-testing than Spyro's Adventure, and the high-FPS build has not
  been tested in Giants yet.
- **Only the European discs** (`SSPP52` revision 3, `SKYP52` revision 0) are supported.
- **7 untranslated instructions per game:** the recompiler could not translate 7 spots in each game's code.
  If the game ever reaches one, Winlanders stops with an error naming it ("unimplemented instruction").
  Please report it if you see that.

### Reporting a bug

Open an [issue](https://github.com/budtoker420/winlanders/issues/new/choose) and attach `winlanders.log`
(next to `winlanders.exe`). Never attach disc images, keys, or anything from `game\`, `keys\` or `figures\`.

## Building from source

### Requirements

- **Visual Studio 2022 or newer**, or its free Build Tools, with these components:
  - *Desktop development with C++*;
  - *C++ Clang Compiler for Windows* (clang-cl, lld-link);
  - *C++ CMake tools for Windows* (CMake and Ninja).

  The scripts find Visual Studio with `vswhere`. To use another installation, set `WL_VCVARS` to its `vcvars64.bat`.
- **Python 3**, for packaging and the release audit only.
- [Dear ImGui](https://github.com/ocornut/imgui) 1.93.1 is included in `third_party/`.

### Build

```bat
tools\build.cmd          :: ppcrecomp, winlanders.exe, and the game DLLs for games you have a main.dol for
tools\build-highfps.cmd  :: also winlanders-highfps.exe (frame-rate cap up to 240 fps)
```

Run `build\winlanders.exe` from the repository folder, with your disc image(s) in it. It works exactly like a
release:
- it extracts `game\<GAMEID>\sys\main.dol` from your disc;
- it builds `game\<game>.dll` itself (with the Visual Studio clang-cl when there is no `toolchain\` folder).

From then on `tools\build.cmd` also regenerates and rebuilds the game DLLs from that `main.dol`.

`winlanders.exe --game ssa --build-game` rebuilds a game's DLL and exits.

### How it fits together

| Path | What it is |
|---|---|
| `recomp/` | **ppcrecomp**: the PowerPC (Broadway) to C++ static recompiler. It is a library, also linked into the runtime. |
| `runtime/src/` | The Wii, rebuilt: OS and threads, interrupts, IOS, disc and Wii disc decryption, GX graphics on Direct3D 11, AX sound on XAudio2, input, the Portal of Power, and the in-game menu. |
| `runtime/src/builder.cpp`, `game_dll.cpp` | Build the game DLL on the player's PC from their own disc, and load it. |
| `runtime/include/ppc/`, `runtime/game_sdk/` | What the recompiled code compiles against: CPU state, inline helpers, the runtime interface and a tiny CRT stub. It is freestanding, so no Windows SDK or CRT is needed. |
| `games/<module>/` | Recompiler inputs for each game: function addresses and names (`symbols.txt`, from decomp-toolkit analysis), extra names, hook points and native overrides. These are facts *about* the program, not part of it. |
| `tools/` | Build scripts, `package.ps1` (makes a release) and `audit_release.py` (checks a release for game content). |

### Making a release

```powershell
powershell -ExecutionPolicy Bypass -File tools\package.ps1 -LlvmBin "C:\Program Files\LLVM\bin"
```

This collects the following into `release\Winlanders-v<version>.zip`:
- both exes;
- the recompiler inputs;
- the SDK headers;
- `clang-cl.exe` + `lld-link.exe` with LLVM's `LICENSE.TXT`;
- the licence files.

An official [LLVM release](https://github.com/llvm/llvm-project/releases) is the recommended source of the
toolchain. LLVM's licence is kept in `third_party/llvm/LICENSE.TXT`, which `package.ps1` uses when
`-LlvmLicense` is not given and the toolchain folder has none. `tools\audit_release.py` must pass, or no
zip is written. It rejects:
- disc images, DOLs, DLLs, generated code and captures;
- raw bytes of the game's program;
- a recompiled module's function table.

## Legal

- Winlanders is an independent project. It is **not affiliated with, endorsed by or sponsored by** Activision,
  Toys for Bob or Nintendo. *Skylanders*, *Spyro* and *Wii* are trademarks of their respective owners. They are
  used here only to say which games and which console Winlanders works with.
- This repository and the releases contain **no copyrighted game content and no console keys**: no game code,
  no recompiled code, no game files, artwork, audio or video. The `.gitignore` and `tools/audit_release.py`
  keep it that way. Game code exists only on a player's own PC, built from their own disc.
- Use Winlanders only with games you own. Do not share disc images, keys or anything Winlanders builds from
  them (`game\`, `keys\`, `cache\`).

## License

Winlanders is free software, licensed under the **GNU General Public License, version 2 or (at your option)
any later version**: see [LICENSE](LICENSE). Third-party components and their licences are listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## Credits

- **[Claude Code](https://claude.com/claude-code)** by Anthropic: Winlanders was made entirely with Claude Code.
- **[Dolphin](https://dolphin-emu.org/)**: its developers' public research into the Wii hardware (GX/TEV
  graphics, the AX sound DSP, IOS) made this project possible.
- **[decomp-toolkit](https://github.com/encounter/decomp-toolkit)** by Luke Street: disc and program analysis
  that produced the function maps in `games/*/symbols.txt`.
- **[Dear ImGui](https://github.com/ocornut/imgui)** by Omar Cornut: the in-game menu.
- **[AMD FidelityFX Super Resolution 1](https://github.com/GPUOpen-Effects/FidelityFX-FSR)**: upscaling of the HUD and menu textures.
- **[LLVM](https://llvm.org/)**: clang-cl and lld-link, which build the game code on players' PCs.
- The Wii homebrew community (BootMii, CleanRip) for letting owners dump their own discs and keys.

Huge thanks to everyone behind these projects.
