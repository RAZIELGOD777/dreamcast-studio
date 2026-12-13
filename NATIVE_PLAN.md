# Native Dreamcast games: plan

Goal: games such as Army Men: Sarge's Heroes running as native Linux programs (like the N64
studio's ports), started from the studio's ▶ Play button. The studio has no emulator: Play runs only native builds.

A native build needs two parts:
1. **A recompiler**: SH-4 machine code → C, for every function of `1ST_READ.BIN` (and of code the
   game loads later), compiled with gcc.
2. **A runtime**: everything the code talks to besides the CPU: memory map, interrupts and timers,
   the BIOS calls, GD-ROM, controllers, PowerVR2 graphics and AICA sound.

The Play button already runs `Projects/<game>/native/game <disc>` when that file exists.

## Milestones

**M1: recompiler + boot (headless).**
- Decode all SH-4 instructions, including:
  - delay slots;
  - FPU modes (PR/SZ/FR bank switching, `fmov` pairs, `ftrv`, `fipr`, `fsca`, `fsrra`);
  - `mac.w`/`mac.l` and the divide-step pair `div0s`/`div1`.
- Emit one C function per SH-4 function, over a CPU context: r0–r15, banked r0–r7, SR, GBR, VBR,
  MACH/MACL, PR, FPSCR, FPUL, fr/xf banks.
- Direct branches become C gotos and calls. Indirect jumps go through an address → function table;
  addresses that aren't in the table fall back to an SH-4 interpreter (the same decoder), so nothing
  is ever missing.
- Memory:
  - 16 MB RAM at 0x0C000000 with its mirrors and the P0–P3 regions;
  - store queues and on-chip RAM;
  - hardware registers logged.
- BIOS calls replaced in C: system info, font, flash ROM, GD-ROM commands (served by `dcdisc.py`,
  so .chd/.gdi/.cue all work).
- **Done when** Army Men boots headless to its main loop and the log shows which hardware it is
  waiting for.

**M2: hardware basics.**
- Timers (TMU), the Holly interrupt controller with VBlank, and DMA channel 2 (to the Tile
  Accelerator).
- Maple bus controllers (SDL2 gamepad/keyboard) and the VMU save file.
- **Done when** the game runs its frame loop at 60 Hz, reads the pad and saves.

**M3: PowerVR2 graphics.**
- Parse the Tile Accelerator display lists (polygons, sprites, modifier volumes).
- Render (a software renderer first, so frames can be checked as PNGs; a GPU path can follow), including:
  - texture formats (twiddled, VQ, palettes, YUV);
  - translucent sorting;
  - the framebuffer path for videos.
- **Done when** Army Men is visible and playable.

**M4: AICA sound.**
- ARM7 interpreter, 64-channel sound: PCM/ADPCM, envelopes, DSP effects.
- XA/CDDA streaming from the disc.
- **Done when** music and sound effects play.

**M5: the studio and extras.**
- A "Build native" button that runs M1–M4 for any imported game.
- Native settings: widescreen, internal resolution, 60 fps where safe.
- Per-game fixes in `Projects/<game>/native/patches`.

## M1 status (2026-12-13): done for Army Men

Build and run: `python3 native/build_native.py Projects/<game> --run 60`. Everything it writes
stays in `Projects/<game>/native/m1/` (disc image, translated C, `game_m1`, `m1_report.txt`).

| Piece | File |
| --- | --- |
| Instruction table (all 209 SH-4 instructions, one C template each) | `native/sh4ops.py` |
| Translator: bodies by control flow from Ghidra's entries, jump tables, direct calls, interpreter fallback generated from the same table | `native/sh4c.py` |
| CPU state, memory fast path, FPU helpers | `native/runtime/sh4rt.h`, `rt.h` |
| Loader (IP.BIN bootstrap at 8C00E000, then 1ST_READ), dispatcher, interrupts (entry at VBR+0x600, `rte` back), report | `native/runtime/main.c` |
| Memory map, register file with access log, beam, CPU timers, store queues, VBlank in/out at 60 Hz | `native/runtime/hw.c` |
| BIOS calls: SYSINFO, FONTROM, FLASHROM, GD-ROM (r6 = 0; reads served from `disc.img`) | `native/runtime/hle.c` |
| Lister for checking code by hand | `native/sh4dis.py` |

Army Men result: 2,451 functions (145k instructions) translated, built in about 5 s. The boot runs
IP.BIN's bootstrap, the game's start-up, hardware init (1,300 registers), GD-ROM init and file reads
(956 sectors), flash settings, and takes VBlank interrupts every frame (the GD-ROM driver runs from
them). It then waits in 8C0B19BE, the maple (controller) driver, for the end of the maple DMA it
started (SB_MDST, command list at 0C100D20, end interrupt on level 4). That is the first M2 item.

Code the interpreter had to run is written to `m1_misses.txt` and added to
`Projects/<game>/native/extra_entries.txt` by the next build.

Design notes from reading Voldorium (a SoulCalibur port, personal-use licence): ideas only, no code.

## M2 status (2026-12-13): in progress

Army Men now gets through the boot program and runs the real game: the intro movie starts and the
game renders every frame, with interrupts and its two threads running for as long as it is left on
(tested to 20,000 frames).

| Piece | File |
| --- | --- |
| Maple bus: port A is a standard controller (device info, get condition), B–D answer "no device"; end interrupt about 0.5 ms later. `M1_PRESS="start@300:10,a@400"` scripts buttons; `maple_set_pad()` is ready for an SDL front end | `native/runtime/maple.c` |
| Game threads: the SDK's context save/restore runs on host coroutines. The translator finds the pair by its code, so no per-game list is needed | `native/runtime/threads.c`, `sh4c.py` |
| Several programs: the boot program loads `KLINK/KLINKENGLISH.BIN` and `GINXFER.BIN` copies it over itself at 8C010000. Each program is translated (`Projects/<game>/native/progs/<NAME>/` with its Ghidra export), recognised in RAM by its first 1 KB when code reaches 8C010000, and the runtime switches tables and restarts there. A loader's patches come back as `snap_<NAME>` for the next build | `main.c`, `build_native.py` |
| PowerVR signalling (no drawing yet): Tile Accelerator parameter parser, end-of-list and render-done interrupts, ch2 DMA to the TA | `native/runtime/pvr.c` |
| AICA: ARM7 interpreter (written from the ARM reference), AICA registers, interrupts both ways, timers on the 44.1 kHz clock, voice play positions (no sound output yet). The game's own sound driver runs on it | `native/runtime/aica.c` |
| Interrupts that follow a kernel's deferred reschedule (`rte` to its own code before really returning) | `main.c` |
| G2 DMA (system RAM to AICA sound RAM, channels 0–3, end interrupts 15–18): how Sofdec's raw-audio server feeds its stream buffers | `native/runtime/hw.c` |
| VMU in port A slot 1: memory card (block read/write, media info), LCD and clock answers. The card is `vmu_a1.bin` in the run directory (`M1_VMU=<file>` or `off`); a missing file becomes a blank formatted card and writes go straight to the file. Army Men creates `AM_SARGE.SAV` (3 blocks) on first boot and loads it on the next | `native/runtime/maple.c` |
| YUV converter (macroblocks at 0x10800000, by CPU or ch2 DMA, written as a YUV422 texture at `TA_YUV_TEX_BASE`, "YUV done" interrupt) and PVR DMA (end interrupt 11) | `native/runtime/pvr.c`, `hw.c` |

Debug aids, all from the environment when running `game_m1`:
- `M1_TREE=<addr>[,<lines>]` (and `M1_TREE_AFTER=<frame>`): call tree under a function, with arguments
  and results, to `tree.txt`. Build with `--trace` so every call goes through the dispatcher.
- `M1_WATCH=<addr>,...`: every call to these functions, to `watch.txt`.
- `M1_DUMP=<addr>:<words>,...`: memory in the report.
- `M1_AICALOG=1`, `M1_ARMBP=<arm addr>`: AICA register writes, key-ons and ARM registers, to `aica.txt`.
- `M1_GDLOG=1`: every disc read in the report notes.
- `M1_STALL=<frames>`: stop after this many frames with no new code (default 600, 0 = never).
- `M1_PEEK=<addr>,...`: every change of these words, with its frame, to `peek.txt` (Army Men's
  front-end screen number is at 8C0CE8C0).
- `M1_VMU=<file>|off`: the VMU's card file (default `vmu_a1.bin`).
- `M1_G2DUMP=<file>`: every G2 DMA transfer to sound RAM (address, length, data), to check audio.

Intro movies now play through with their sound: both logo movies (`MIDWAYLOGO.SFD`, `SAFFIRELOGO.SFD`)
decode, about 18 s of stereo PCM reaches the two AICA stream voices, and the game goes on to load the
menu art, HUD, models and `MINTRO.STR` (tested to 70,000 frames). Two runtime fixes got there:
- After a kernel's deferred `rte` the runtime still counted itself inside the interrupt, so no other
  interrupt came in from then on. It now leaves interrupt mode there.
- Lowering IMASK (or clearing BL) now lets a pending interrupt in at once. Before, a game that masked
  interrupts, queued a DMA, unmasked and then polled could miss the end interrupt for good.
- `M1_G2DUMP=<file>` writes every RAM-to-AICA transfer (address, length, bytes) so the audio can be checked.

The CPU timers now start at 0xFFFFFFFF as after a reset and keep a separate clock per channel. Before,
the game's clock (timer 2, which it starts without loading) read 0 forever and the legal screen after
the movies never ended. Now the game goes legal screen → title → memory card check → menu.
Script for that: `M1_PRESS="start@300:8,start@2100:6,a@2160:6"`.

The default stall check (600 frames with no new code) can stop the run during the long menu/attract
loop; run with `M1_STALL=0` to go further.

Also left for M2: an SDL front end for the pad (it needs M3's window).

## M3 status (2026-12-13): first pass working

Army Men draws correctly through the language select, both movies, the title screen, the main menu, the
pause menu and the first mission (3D barracks, Sarge, HUD, minimap).

| Piece | File |
| --- | --- |
| TA capture: polygon headers and all vertex formats (packed, float, intensity, 16-bit UV, two volumes), sprites, user clip; one display list per parameter buffer (TA_ISP_BASE), drawn at STARTRENDER from PARAM_BASE | `pvr.c` |
| Software renderer: textures (twiddled, linear, stride, VQ, 4/8-bit palettes, 1555/565/4444/YUV422, mipmapped textures use their top level) with a cache checked against VRAM writes per 4 KB page; perspective-correct, depth-tested triangles; the four texture shading modes, offset colour, PowerVR blend modes, punch-through alpha test, translucent list sorted back to front; culling; output to VRAM in the FB_W_CTRL format. Rows are split over up to 8 threads (`M1_THREADS`) | `render.c` |
| Video output from VRAM via FB_R_CTRL/SOF1/SOF2/SIZE (interlace, line doubling); PNG screenshots (`M1_SHOT=<frame>,...`, `M1_SHOT_EVERY=<n>`, F12 in the window); SDL2 window (`M1_WINDOW=1`) paced to 60 Hz, pad on keyboard or game controller (arrows, Enter = Start, Z/X/A/S = A/B/X/Y, Q/W triggers, IJKL stick, Tab = fast) | `display.c` |

Found on the way: `xtrct` had its registers swapped in the translator (it broke Sofdec's video
decoder; any game code using it was affected too).

Speed: menus and movies about 100 frames a second, the first mission about 80, on 8 threads.

Shadows: Army Men uses no modifier volumes (no type-6 parameters, no shadow or two-volume polygons);
its shadows are translucent blob textures under each soldier, and those draw. The missing health-bar
fill was PT_ALPHA_REF: its reset value is 0xFF (only fully opaque texels punch through), the runtime
had 0, so the bar frame's transparent middle wrote depth over the fill.

Not done yet: modifier volumes (no test game uses them so far), fog, mipmap level selection, bump
mapping, the secondary accumulation buffer, SCALER_CTL scaling.

Renderer debug aids:
- `M1_TEXLOG=1`: every texture decoded, to `textures.txt`; `M1_TEXDUMP=1`: each one as
  `textures/<tcw>_<tsp>.png` (with alpha).
- `M1_DLDUMP=<frame>`: the display list drawn at that frame, every strip and vertex, to `dl.txt`.
- `M1_ONLYLIST=0|2|4`: draw only the opaque, translucent or punch-through list.
- `M1_PIXDBG=x,y`: every depth test and colour write at that pixel, on stderr.
- `M1_CULLFLIP=1` flips the culling sign.

## M4 status (2026-12-13): sound plays

The AICA's 64 voices are now mixed to 44.1 kHz stereo (aica.c):
- 16-bit and 8-bit PCM, 4-bit Yamaha ADPCM (format 2 restarts its decoder state at the loop start;
  format 3 is a ring the driver keeps refilling, so it carries on), the noise generator;
- envelopes (attack, decay 1/2 with the decay level, release, key rate scaling, LPSLNK), with the
  real state and level reported through MONEG, so voices stay busy until their release ends;
- TL, DISDL and DIPAN, MVOL and MONO. Linear interpolation between samples.
- The effects DSP: the program the driver loads (up to 128 steps a sample), COEF, MADRS, the ring
  in sound RAM (RBP/RBL) with its 16-bit float words, TEMP/MEMS/MIXS, outputs mixed by EFSDL/EFPAN.
  `native/tests/aica_dsp_test.c` checks it with an echo program. Army Men does not use it: the game
  clears the program the driver loads and sends no voice to it. `M1_DSPLOG=1` (with M1_AICALOG) logs
  writes to the program and coefficients.
- CD audio: the build exports each high-density audio track as `trackNN.raw` (raw CD sectors; from
  a CHD, FLAC hunks are decoded with the `flac` or `ffmpeg` program). The GD-ROM HLE handles PLAY
  (tracks), PLAY2 (FADs), repeat counts, PAUSE/RELEASE/STOP (INIT and SEEK stop it too), GETSCD and
  the playing state in GET_DRV_STAT; the AICA takes it as EXTS 0/1, into the DSP and mixed by
  EFSDL/EFPAN 16/17. Army Men never plays CD audio (its driver keeps those levels at 0).
  `M1_CDPLAY=<track>` plays a track from boot at full level, to check the path.
- Not done: LFOs, the filter envelope; low-density audio tracks (track 2, the CD-player warning) are
  not exported.

Output: in the window, SDL audio, and the sound card paces the frames (it waits while more than
about 60 ms is queued; Tab still fast-forwards); `M1_MUTE=1` turns it off. `M1_WAV=out.wav` writes
everything mixed to a WAV file in any run. Army Men: title music, movie sound, menu sounds,
mission music (ADPCM rings) and gunfire all play.

The studio compares each native build with the runtime and translator sources: when they are newer
the button reads "Update native PC game" and Play rebuilds before it launches, so fixes reach every
game. The build now writes `Projects/<game>/native/game`, a launcher the studio's Play button uses in
(window, sound, no time limit). The studio no longer launches Flycast at all; a game without a
native build cannot be played from it yet.

## One click to play (2026-12-13)

Play does every missing step: decompile with Ghidra (first time only), native build with program
discovery, a rebuild when the runtime is newer, then the game. A new game is Import, then Play
("Make it playable & Play"); double-clicking a game in the list plays it too. Virtua Tennis 2 went
from import to its window in 5 min 19 s with one press, tested in a scratch studio home.

The studio AppImage (~/AppImages) now carries native/ (exactly the files in git). Inside it, the
builder runs on the bundled Python, and hands gcc, pkg-config, Ghidra, flac and the game the
system's own environment (dc_build.host_env). The AppImage built on 2026-12-10 had none of the native
work: the app menu's studio still offered Flycast until this rebuild.

Import now names broken .gdi files: missing track files, or track files shared with another .gdi in
the same folder (all the .gdi games directly in /mnt/6TB/Sega Dreamcast read Quake III's tracks).

Virtua Tennis 2 (fourth game) parked on a grey screen after the SEGA SPORTS logo: it searches the
flash's user partition for the system settings block the BIOS writes at a console's first boot, and
a blank flash never has one. The runtime now gives blank flash what a set-up console has: the
factory region record (partition 0, region from the disc's areas) and, in partition 2, the
KATANA_FLASH header plus a settings block (id 5, English, stereo; CRC-16/CCITT over 62 bytes;
allocation bitmap in the partition's last block, one bit per block after the header, top bit first,
cleared = used). A partition a game formatted itself gets the block added. VT2 now reaches its menus,
player select and matches. `M1_FLASHLOG=1` prints the first 200 FLASHROM calls.

## Quake III Arena (2026-12-13): third game, three programs

The boot program is a 98 KB loader: it loads `QUAKE3/INTRO.BIN`, which loads the game,
`QUAKE3/Q3_USA.BIN`, each over the last at 8C010000. The build now finds these by itself:
`build_native.py --discover <seconds>` runs the game headless (pressing Start every 5 s to get past
intros); when it jumps into a program the build lacks, the runtime saves that RAM to
`snap_unknown.bin`, the build matches it against the disc's .BIN files, decompiles the match with
Ghidra into `native/progs/<NAME>/` and builds again. A snapshot left by a run in the window is
handled the same way by the next build. The studio's Build button uses `--discover 60`, and Play
treats a newer snapshot as an out-of-date build. Quake III: INTRO.BIN (33 s in Ghidra), Q3_USA.BIN
(130 s), 4,079 functions in all.

Result: logo, intro, menus and the attract demo (full 3D, HUD), at 1-2x real time headless. Its
music is CD audio: the game plays tracks 13 and 4 (PLAY by track, repeating) and they are in the mix
at the levels the game sets. GD command 36 (a status query into the disc library's own block) is
not answered; nothing seems to need it.

Mixer: a loud mix (full-level CD music plus gunfire) clipped 1% of samples; the output now has a soft
limiter above 3/4 of full scale instead of a hard clip.

## Sonic Adventure 2 (2026-12-13): second game

Built from the studio's export with no game-specific work: 3,418 functions, 11 s. It boots, plays
the SEGA logo and title, runs its attract-mode demo (City Escape, full 3D), and with Start goes to
the save-file screen (memory card read, a save created) and Story Select, at about 2-3x real time
headless. Its sound driver runs (music streams, menu sounds, a 96-step DSP program).

Fixed for it: FLASHROM PROG/DELETE were ignored, and SA2 retried its settings write for ever at
the save screen. They now work like flash (writes clear bits, delete erases a partition) and the
flash is kept in `flash.bin`.

Music: the title theme (TITLE.ADX, 20.9 s, no loop data in its header) plays once and the game then
stops it, by design; the main menu theme (ADVSNG_2.ADX) streams and loops (checked for 75 s). Open:
the DSP's output is very quiet (worth checking against a reverb game); code it loads at 8C500000
runs through the interpreter.

Debug aids added: `M1_GDTRACE=<from>,<to>` (every GD-ROM call in those frames, to `gdtrace.txt`);
`M1_KEYOFF_STOP=<ch>` (stop when a channel is keyed off, for the call stack); `M1_GDLOG=1` writes every disc read with its frame to `gdlog.txt`;
`M1_VOICEDBG=<sample>` prints the voices behind the first loud samples after it; `M1_NODSP=1`;
the report lists each voice's level, pan, DSP send and envelope, and the DSP output levels.

## Windows CE games (2026-12-13): W1-W4 done, Ducati World is playable with sound (no saves yet)

About one Dreamcast game in ten boots Microsoft's Windows CE (boot file 0WINCEOS.BIN) and runs as a
Windows CE program, a PE .EXE (Ducati World: DUCATI.EXE). Running Microsoft's kernel would need the
SH-4 MMU, its exceptions and thread switching by rte, which the static translation does not suit.
Instead the runtime does what the kernel's loader does and stands in for the system DLLs:

- Studio: for these games it decompiles the game's .EXE (biggest SH-4 Windows CE .EXE on the disc,
  Ghidra's PE loader) instead of the kernel. Play builds and runs them like any other game; the log
  says once that saves are not done.
- Build (native/wince.py): the .EXE as a flat image at its base (exe.bin), wince.txt (base, entry), and
  imports.txt. COREDLL imports are by ordinal only; the names come from the export tables of the DLLs in
  the disc's own 0WINCEOS.BIN (read at build time; nothing of it is kept or run). The translator takes
  the image at its own base (0x00010000).
- Runtime (runtime/wince.c): the program's memory slot 0x00000000-0x01FFFFFF is a host buffer (g_vm,
  a second fast path in rd/wr). Import slots point at THUNK_BASE + 4n; sh4_call hands those to the C
  function written for that import. Calling convention: r4-r7, then the stack after a 16-byte home
  area; doubles in dr4/dr6, results r0 / fr0 / dr0. Implicit kernel calls (jumps to
  0xFFFFFE01 - ((set << 8) | method) * 2) are decoded too (set 2 method 2 = TerminateProcess).
  No Dreamcast interrupts are delivered (no kernel). Virtual time: 200 MHz cycles; Sleep and waits
  advance it.
- Written: memory (Local/Heap/Virtual, first-fit heap 0x00400000-0x01C00000), C strings, printf family
  (the game's format strings and va_lists), compiler helpers (_divls, _muld, _itos ...), maths, time,
  files (CreateFileW on \CD-ROM\... and the game's folder read the disc's ISO 9660 from disc.img; other
  paths go to native/m1/wce_files), FindFirstFile, events and mutexes (one thread), windows and messages
  (the window procedure is called through wince_call), registry in memory.
- m1_report.txt lists every system function the game called, which have no code yet, and the
  implicit kernel calls.

- W2 graphics (runtime/d3d.c): DirectX 6 COM objects (IDirectDraw4, IDirectDrawSurface4, IDirect3D3,
  IDirect3DDevice3, IDirect3DViewport3, IDirect3DTexture2, IDirect3DMaterial3) live in program memory
  as [vtable][refs][kind][index], each vtable entry a thunk (wince_thunk_fn). Front/back buffers are
  RGB565 framebuffers in VRAM (0x000000, 0x096000); Flip sets FB_R_* and waits for a VBlank. Surface
  pixels are host memory (the framebuffer for front/back); Lock hands the program a copy in its heap
  and Unlock copies it back. Textures go to VRAM (64-bit area 0x258000-0x800000, first-fit, freed on
  the last Release) as 16-bit scan-order PowerVR textures when they are drawn. Render states become
  ISP/TSP/TCW words (D3D z-compare mapped onto 1/w), DrawPrimitive/DrawIndexedPrimitive (TL vertices or
  XYZ through world*view*projection) collect an RList, drawn by render.c at EndScene with the viewport's
  clear colour (render_set_background). Methods without code return DD_OK and are listed in the report.
- W4 input (runtime/dinput.c): IDirectInput / IDirectInputDevice2 with one joystick per pad: DIJOYSTATE
  with lX/lY from the stick and 11 buttons in the controller's bit order without C/Z (0 B, 1 A, 2 Start,
  3-6 Up Down Left Right, 7 Y, 8 X, 9 right trigger, 10 left trigger as 0-255). Checked on Ducati World
  (its dialogs and soft reset). maple_get_pad gives the pad with M1_PRESS applied; M1_PRESS now knows
  rt/lt. \Device\... paths open as dummy driver handles.

- W3 sound (runtime/dsound.c): IDirectSound, IDirectSoundBuffer, IDirectSoundNotify. Buffers keep their
  samples in host memory (on the console: AICA sound RAM) with a decoded 16-bit copy made after each
  Unlock; formats PCM 8/16 and the AICA's Yamaha 4-bit ADPCM (tag 0x20, what Ducati uses). Playing buffers
  are mixed once per 44.1 kHz sample through aica_extra_mix (so they reach the window and M1_WAV) and
  their positions move with virtual time even headless; notification events are set as positions pass.
  CD music: the CD-ROM driver's DeviceIoControl codes (READ_TOC 0x24000, GET/SET_VOLUME 0x24014/0x24028,
  STOP 0x24008, play tracks 0x25020 {first, last, repeats}) drive hle.c's CD audio player
  (hle_cd_play_tracks), and wince_start sets the AICA levels a driver would (aica_default_levels).

Ducati World: title, menus, bike and track choice and races work (3D track, bikes, HUD); right trigger
(key W) is the throttle. It asks for a VMU and can continue without one.

Next steps:
- W5: VMU saves through MapleDev (MapleEnumerateDevices returns nothing now), threads (CreateThread on
  the coroutines of threads.c), the unnamed COREDLL ordinals (#690 dialog, ...), resources.
- Direct3D left for later: lighting states (Get/SetLightState are logged), lines/points, fog, VQ and
  palette textures, mipmaps, z-buffer surfaces beyond "attached".

## M3/M4 decision (2026-12-13)

M3 and M4 are written from scratch: our own PowerVR2 renderer and AICA mixer, so the repository stays
MIT. No Flycast code. Other projects (Voldorium) are used for ideas only.

## Notes

- Army Men: boot program `1ST_READ.BIN` is 1.6 MB with 2,417 functions (Ghidra), on track 5 of the
  CHD.
- No game code goes into git: the recompiled C stays under `Projects/`, which is ignored.
