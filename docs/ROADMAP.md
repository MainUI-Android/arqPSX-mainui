# Roadmap

## Core options: parity with SwanStation's list

What each of SwanStation's libretro options does for the player, and where arqPSX stands. Only the
option list was read, never its code.

| Area | SwanStation options | arqPSX now | Plan |
|---|---|---|---|
| CPU | Execution mode (interpreter, cached interpreter, recompiler) | Recompiler or Interpreter option | done |
| CPU | Overclocking 50-290% | CPU clock 50-400% (all modes, recompiler and interpreter) | done |
| CPU | (none) | modes Exact (Mednafen-equivalent), Balanced (SwanStation-equivalent: a cycle per instruction plus bus time, coarse device timing), Fast (PCSX-ReARMed-equivalent, the default); x86-64 and AArch64 recompilers for all three; Fast/Balanced blocks link straight to each other, and AArch64's keep their most used guest registers in host registers; the SPU on a thread of its own in Fast/Balanced | register caching on x86-64 |
| CPU | Recompiler icache, block linking, fast memory (+ rewrite) | always exact icache; links on; RAM fast path inline | nothing to expose |
| Console | Region (auto/J/U/PAL), per-region BIOS, fast boot, 8 MB dev RAM | region option, BIOS by region or chosen, fast boot, 8 MB development console RAM | done |
| CD-ROM | Region check, read thread, preload/pre-cache CHD, readahead, mute CD audio, read speedup 1-10x, seek speedup | read speed 1-10x, seek speed 1-16x, CD audio off, preload, CHD hunks decoded ahead on a thread; the drive's region follows the disc | done |
| CD-ROM | Apply image patches (PPF) | .ppf (v1-3) and LibCrypt .sbi beside the image | done |
| Video | Renderer (software, OpenGL, Vulkan, D3D), resolution scale 1-16x, MSAA, true colour, scaled dithering, texture filtering, downsampling, shader precompile, threaded software | software (threaded), OpenGL and Vulkan at 1-16x, true colour, scaled or no dithering, bilinear, JINC2 or xBR texture filtering, MSAA 2-8x, downsampling to native (supersampling), 24-bit picture option | done |
| Video | PGXP (geometry, culling, perspective textures/colours, depth buffer, vertex cache, CPU mode, tolerance) | Beetle PSX's PGXP: memory or memory + CPU, vertex cache, perspective textures and colours, culling, depth buffer (GL/Vulkan) | done |
| Video | Widescreen hack, disable interlacing, force NTSC timings, 24-bit 4:3, 24-bit chroma smoothing | widescreen hack 16:10-32:9, progressive 480i, NTSC timing for PAL games, movies at 4:3, chroma smoothing | done |
| Display | Aspect ratio (4:3, 16:9, ..., custom, native, PAR 1:1), crop mode (none/overscan/borders), active/line start-end offsets | 4:3, 16:9, native; crop overscan or to the display area (software; GL shows the display area); lines cut at the top and bottom and pixels at the sides (all renderers) | done |
| Memory cards | Card 1/2 type (libretro, shared, per game, per title, none), single card per playlist | card 1 libretro save, shared or none; card 2 per game (an .m3u's for all its discs), shared or none | done |
| Input | Analog (DualShock) incl. combo, force analog, sticks as d-pad, axis scale, rumble + bias, multitap (port 1/2/both, 8 pads), GunCon (crosshair, X/Y scale), NeGcon (deadzone, twist) | DualShock (combo, analog at start, rumble), stick as d-pad, deadzone and sensitivity, multitap on either or both ports (8 players), mouse, NeGcon, GunCon and Justifier with crosshairs, X and Y calibration, Konami's nine-button and Taito's two-handle train controllers, Jogcon (wheel on the left stick, its motor as rumble), rumble bias | done |
| Frontend | Run-ahead, OSD messages, log level, per-game compatibility settings | save states (run-ahead, rewind), GameShark cheats; per-game settings are the frontend's (RetroArch's game options) | done |
| Texture replacement | VRAM write replacement, preload | VRAM write replacement (PNGs by hash, any size; 16-bit textures read at scale) and dumping, GL and Vulkan; loaded when first used or preloaded | done |
| Audio | Per-frame audio batching | batched per frame already | nothing to expose |
| MDEC | Old MDEC routines | Mednafen's MDEC | nothing to expose |

Outside the option list, save states, GameShark cheats and disc control are in.
