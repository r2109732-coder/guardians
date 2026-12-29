# Guardians

[![Discord](https://img.shields.io/discord/1576816296270757978?label=Discord&logo=discord&logoColor=white&color=5865F2)](https://discord.gg/ZASPCKxqQz)
[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-support-FFDD00?logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/r2109732)

A Windows host and graphics engine that runs the Xbox One version of Halo 5: Guardians on PC, from your own copy of the game.

- `guardians-host` is the program (`Guardians.exe`). It contains the launcher, a loader for the game's executable and DLLs, and the parts of the console system the game uses: the app model, title memory, storage and saves, users, controllers, audio (the audio processor and XMA decoding) and Xbox Live stubs for offline play.
- `guardians-engine` is the graphics engine (`guardians-engine.dll`). It implements the console's Direct3D 11.X on Direct3D 12, rewrites the console's shaders and untiles textures with the layout library from the game's own files.

Work in progress: the title screen, menus, saves, cinematics and the first campaign missions run, with sound. It has been tested through Evacuation, the sixth mission, and into the start of Reunion.

No game files, console files or keys are included in this repository, and none are downloaded. You need your own copy of the game.

## Building

You need [MSYS2](https://www.msys2.org/) with the UCRT64 toolchain and zlib (`pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-zlib`).

1. `guardians-host/src/build.sh` builds `guardians-host.exe`.
2. `guardians-engine/src/build.sh` builds `guardians-engine.dll`.
3. Optional, for in-game sounds that use XMA: unpack the FFmpeg 9.0.2 source into `third_party/ffmpeg-9.0.2` and run `third_party/build-ffmpeg.sh`. It builds a minimal LGPL FFmpeg with only the XMA decoders.
4. `guardians-host/make_package.ps1 -Dest <folder>` puts it all together: `Guardians.exe`, `guardians-engine.dll` and, if built, FFmpeg's DLLs in `data\bin`.

## Running

You need Windows 10 or 11 (64-bit), a graphics card with Direct3D 12, and the Microsoft Visual C++ Redistributables (x64) for Visual Studio 2012 and 2015-2022, which the game's own code uses.

Start `Guardians.exe` and choose the game's exe in the launcher (GAME EXE): the main program of your copy, in the folder with the game's DLLs and data. Its name and the folder names don't matter. The console's system files (`xg_x.dll`, usually in `EmbeddedXvd\Windows\System32\`) are found next to the game's folder or below the folder above it. Settings are kept in `data\guardians.ini`, and logs in `data\logs\`: each start writes new ones (with the game's own log lines in `guardians-host.log`) and keeps the last 10 sessions' logs in `data\logs\previous\`, so the log of a session where something went wrong is still there after the next start.

The ground and other surfaces seen at a shallow angle are drawn with 16x anisotropic filtering, where the console version uses 2x to 8x or none. A line `GUARDIANS_ANISO=0` in `data\guardians-engine-env.txt` goes back to the console's.

The baked sun shadows fade out softly at middle distance, where the console version cuts them off in hard, square steps. A line `GUARDIANS_SUN_EDGE=0` in the same file goes back to the console's.

The shadows of thin things (fence wires, railings) reach about 50 m, where the console version shows them only within about 9 m of the player: its live shadow maps are drawn at 4096 x 4096 (2048 x 2048 with RESOLUTION set to 1080p) instead of 1024 x 1024. A line `GUARDIANS_SHADOW_RES=1024` in the same file goes back to the console's.

MODEL DETAIL in the launcher sets how far away rocks, buildings and objects keep their detailed models: Original (the console's distances), High (twice as far, the default) or Ultra (four times as far).

### Controls

- **Controllers:** any Xbox-type (XInput) controller, also one turned on after the game started. Others (DualSense, Steam Controller) work when the game is started from Steam, through Steam Input.
- **Controller layout:** the Controls page's first row picks the game's own button layouts (Halo 5) or Halo Infinite's: melee and ground pound on the right stick click, crouch and slide on B, the Thruster Pack on RB, everything else as in the game's Default layout (keep the game's own button layout on Default). The game's button prompts and its Settings > Controls picture show the moved buttons too. The game's menus still use A and B, and the keyboard's keys follow the layout you pick.
- **Keyboard and mouse:** keys and mouse buttons press the controller's buttons, WASD or the arrow keys move, and the mouse turns the view. The defaults follow the game's Default controller layout: left mouse fires, right mouse aims, Space jumps, Q is the Thruster Pack, E and R are action and reload, the mouse wheel switches weapons, G throws a grenade, F melees, Left Shift sprints, Left Ctrl crouches, Tab is the scoreboard and Esc pauses. Change them on the launcher's Controls page.
- **Menu:** F1, or Back + Start held for a second, opens the launcher's menu over the game (Resume, Controls, the settings, Quit game).

## License

MIT (see `LICENSE`). The license covers this project's code only: it does not cover the game, the console files loaded from your copy of the game, or FFmpeg.

This project is not affiliated with Microsoft or 343 Industries.
