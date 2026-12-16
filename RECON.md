# The X-Files Game: recon and first lift

The X-Files Game (HyperBole Studios / Fox Interactive, 1998, Windows and Mac),
recompiled statically with the pcrecomp toolchain the way Shogo and
Discworld Noir were. This file covers what the game is, how it plays its
movies, why it fails on Windows 10/11, and the plan. The state of the
recompilation is in [README.md](README.md).

## Layout

```
X-Files Game\
  dvd\                 the 7 ISOs (never committed) and their contents, cd1\..cd7\
  pcrecomp\            a copy of the toolchain from discworld-noir (with Noir's changes)
  xfiles-recomp\       the project, laid out like discworld-recomp and shogo-recomp
    game\              the installed files: dvd\cd1\MININST\ plus QuickTime.qts (gitignored)
    work\              rebased images, catalogs, run logs (gitignored)
    src\recomp\gen\    the lifted C (gitignored)
    src\runtime\       host.c: the only hand-written game code
    tools\             rebase.py, catalog.py, setup_game.py, disasm_at.py, cl32.bat, stacks.c, dbgrun.c, audio_meter.c
    run_lift.py, CMakeLists.txt, build.cmd
```

## 1. Inventory

The download is 7 ISO images (`XFiles-TheGame_CD1of7.iso` .. `CD7of7`,
3.8 GB). They are **hybrid Mac/PC discs** (ISO 9660 + HFS, built with Toast):
7-Zip lists each Mac file twice, a 286-byte resource fork and the data fork,
and extracting with overwrite keeps the data fork. Volume labels `XFILES1` to
`XFILES7`.

| Disc | Contents |
|---|---|
| CD 1 | `SETUP.EXE` (InstallShield 5), `AUTORUN.EXE`, `DIRECTX\DX5INST.EXE`, `QTW\QTW3INST.EXE` + `DATA.Z` (QuickTime 3.0 for Windows), `MININST\` (the minimum install: the exe and its data), `MEDINST\` (extra movies a medium install copies), `NAV1.NMV`, `XV\`, `XN\` |
| CD 2..6 | `NAVn.NMV`, `XV\`, `XN\`, and on 4..6 `XS\` |
| CD 7 | `NAV7.NMV`, `X7.PFF`, `XG\`, `XV\`, `XN\` |

`MININST\` (52 MB), what the installer copies to the hard disk:

| File | What | Format |
|---|---|---|
| `XFILES.EXE` (3,360,768 bytes, 1998-05-18) | the engine, HyperBole's **VirtualCinema** (`VCDefaultHotSpots`, `VCDbIdList`; PDB `WinReleaseVCEngine.pdb`) | PE32 i386 GUI, **MSVC 4.2** (linker 4.20), base 0x00400000, **has relocations** (169 KB). `.text` 2.4 MB, entry 0x0063D6D0 |
| `XFILESE.DLL`, `XFILESC.DLL`, `XFILESS.DLL`, `XFILEST.DLL` | language/resource DLLs (English, Chinese, Spanish?, and a text DLL with 56 KB of resources). Byte-identical code: an MSVC CRT `DllMain` and nothing else. No exports | PE32 DLL, all linked at 0x10000000, relocations |
| `XFILES.GAM`, `XFILES.HDB` | the game database (nodes, hotspots); big-endian, Mac-native (`\Natasha\vendor\neo\cinclude`... in the header) | VirtualCinema |
| `X.PFF` (44 MB), `XG\*.PFF` | picture files: `PFF ` header, then Photoshop/PICT data (`8BIM`) | VirtualCinema |
| `XV\`, `XS\`, `XT\` | movies (`.XMV`), sounds/music (`.AMV`, `.MUS`), text | QuickTime |
| `DLG.TTR`, `HCD.TTR`, `JRN.TTR`, `PHN.TTR` | dialogue, the hand-held computer, journal, phone text | VirtualCinema |

**No copy protection** was found: no SafeDisc/SecuROM sections, no packer,
code entropy normal. The game finds each disc by its volume label
(`GetLogicalDrives`, `GetDriveTypeA`, `GetVolumeInformationA` at 0x0047B070)
and asks for a swap (`SwapDisc`) when the one it needs is not in a drive.

## 2. The movies: QuickTime 3 (QTML)

Every `.XMV`, `.NMV` and `.AMV` is a plain **QuickTime movie** (`moov`
atom first). ffprobe over all 7 discs (about 4,000 movies):

| Track | Codec | Count |
|---|---|---|
| video | Cinepak (`cvid`), 600x240 mostly (also 600x400, 560x400) | 1,256 |
| video | Photo-JPEG (`jpeg`), 600x240 | 42 |
| audio | IMA 4:1 (`ima4`), 22,050 Hz stereo mostly | 1,243 |
| audio | QDesign Music (`QDMC`), 44,100 Hz | 38 |
| audio | 16-bit big-endian PCM (`twos`), 8-bit (`raw `) | 10 |
| text | QuickTime text tracks (subtitles), 600x20 | 3,060 |
| other | 1,538 tracks ffprobe cannot name (codec tag 0): VirtualCinema's own data tracks or tween tracks | |

So the movies are decoded by **QuickTime**, not by the engine or a VfW/DirectShow
codec. `XFILES.EXE` imports no QuickTime DLL. It links **Apple's QTML client
glue** (the "QuickTime Media Layer", QuickTime 3's port of the Mac Toolbox to
Windows):

- at startup, 0x00599A90 finds `QuickTime.qts` (`GetModuleHandleA`, then
  beside the exe, then the system folder), `LoadLibraryA`s it and takes
  `theQuickTimeDispatcher` and two more entry points with `GetProcAddress`;
- **1,456 stubs** (0x00592A40..0x005ADA10), each
  `mov eax, selector; jmp [0x006B35F4]`: the selector's high word is a
  Toolbox/QuickTime manager, the low word the call. The game calls **168** of
  them: 72 in group 0x0002 (QuickDraw, by size), 38 in 0x001E (the Movie
  Toolbox, by size), 12 in 0x0015, 10 in 0x001C, 9 in 0x0003, 7 in 0x001F,
  and a few in eight more groups.

The engine is a Mac program brought to Windows through QTML: its pictures
(GWorlds, `CopyBits`), files (FSSpecs), memory (Handles) and movies all go
through `QuickTime.qts`. The disc's `QTW\DATA.Z` (InstallShield 3) holds
QuickTime 3.0: `QuickTime.qts` (6,047,744 bytes, PE32 DLL, MSVC 4.2, base
0x6E000000, relocations, 206 exports: `theQuickTimeDispatcher`,
`theQTMLDispatcher` and the component dispatchers, IMA, QDMC, JPEG...),
`QuickTimeMusicalInstruments.qtx`, `QuickTimeVR.qtx`, `Indeo4.qtx`, the
players and the control panel. `QuickTime.qts` imports only system DLLs
(WINMM `waveOut*` for sound, GDI `CreateDIBSection`/`BitBlt`/`StretchBlt` for
pictures, USER, KERNEL, ADVAPI, SHELL, ole32, VERSION, comdlg32).

### What that means for the recompile

| Option | For | Against |
|---|---|---|
| Keep a native QuickTime (the user installs QuickTime 7, as the community does) | no work | the rules here (nothing from the game files runs except the recompiled build), QuickTime 7 is unsupported and has known security holes, and it is a separate install |
| Replace QuickTime with host code (ffmpeg, like win32hle's `bink.c`) | modern decoders | 168 calls that are not only movies: QuickDraw, the Memory and File Managers, all with Mac semantics (GWorlds, regions, `CopyBits` modes, PixMaps, Handles). Their names are not in the binary (selectors only), and every one would have to be rebuilt from its use |
| **Lift `QuickTime.qts` with the game** | behaviour identical to 1998: QuickTime's own Cinepak, IMA, QDesign and text decoders, its own sound mixer to `waveOut`, its own QuickDraw. It is a normal MSVC 4.2 DLL with relocations, from the game's own disc, and it calls only Win32 | 4.4 MB of code, about 3x the exe, so the lift and the build are bigger. Threads and timers (`timeSetEvent`, `CreateThread`) call back into lifted code |

**Chosen: lift `QuickTime.qts`**, as Noir lifted Borland's `cw3220.dll`. The
host maps it at its own base (0x6E000000) and serves `LoadLibraryA("...QuickTime.qts")`
and `GetProcAddress(..., "theQuickTimeDispatcher")` from the lifted copy. If a
piece of it does not survive (generated code, a timing assumption), that
piece can be replaced in the host with ffmpeg, one function at a time.

## 3. How it fails on Windows 10/11

The original was **not run** here: the rules for this project allow nothing
from the game files to run except the recompiled build. From the binaries
and from players' reports:

1. **QuickTime 3 does not install** on Windows 10/11: `QTW3INST.EXE` is a
   16/32-bit InstallShield 3 setup, and players report it failing or the
   game finding no QuickTime. The game cannot play a frame without it (it
   checks `theQuickTimeDispatcher` at startup).
2. The community fix is to **install QuickTime 7.6** instead (its QTML still
   serves QuickTime 3's dispatcher) and mount the ISOs; reports say that
   works on Windows 10 and 11 23H2, and on a Steam Deck with Proton 3.7,
   QuickTime 7.6 in Safe Mode (GDI only) and Wine set to Windows XP.
   QuickTime 7 for Windows has been unsupported since 2016.
3. **Seven discs.** Each disc is found by volume label, so with ISOs the
   player mounts and swaps images by hand when the game asks.
4. **The installer** writes `HKLM\Software\Fox Interactive\The X-Files`
   (`Exe Full Path`, `Install Level`), which needs administrator rights.
5. Smaller things from the imports: `GetDiskFreeSpaceA` (32-bit sizes; a
   free-space check against a large disk can overflow), DirectDraw
   (`DirectDrawCreate`) and a 1998 palette path (`SetSystemPaletteUse`,
   `RealizePalette`) for 256-colour displays.

Sources: [VOGONS thread](https://www.vogons.org/viewtopic.php?p=1264600),
[VOGONS thread 2](https://www.vogons.org/viewtopic.php?p=1264491),
[GameBoomers](https://www.gameboomers.com/forum/ubbthreads.php/topics/732108/fiery),
[GOG dreamlist](https://www.gog.com/dreamlist/game/the-x-files-game),
[My Abandonware](https://www.myabandonware.com/game/the-x-files-game-f7n).

## 4. Plan

1. `tools\rebase.py`: `XFILES.EXE` at 0x00400000, `QuickTime.qts` at
   0x6E000000 (both their own bases), the four language DLLs moved to
   0x10000000, 0x10100000, 0x10200000, 0x10300000 (all are linked at
   0x10000000).
2. `tools\catalog.py` → `run_lift.py` → `build.cmd`, as in Noir. `run_lift.py`
   reads the code as mapped, since `QuickTime.qts` has two executable
   sections (`.text` and `CODE`).
3. The host (`src\runtime\host.c`):
   - **the CDs**: seven virtual CD-ROM drives on free letters, one per
     `dvd\cdN`, each with its disc's label. With every disc "in" at once the
     game never asks for a swap. `CreateFileA`, `FindFirstFileA`,
     `GetFileAttributesA`, `SearchPathA`, `SetCurrentDirectoryA`,
     `GetShortPathNameA` and `mmioOpenA` map those letters to the folders,
     for the game and QuickTime alike;
   - **the registry** from `xfiles.reg` (native32_registry);
   - the loader shims (`LoadLibraryA`, `GetProcAddress`, `GetModuleHandleA`)
     for the lifted modules;
   - diagnostics and scripted tests from Noir: `--watchdog`, `--shot`,
     `--key`, `--click`, `--msglog`, `--filelog`, crash reports,
     `tools\stacks.exe`.
4. Then whatever the runs show: QTML's threads and timers, colour depth
   (`--bpp 16|8` runs under Windows' colour layer if the 32-bit desktop is a
   problem), sound.

## 5. What the runs found

The plan held: the lift has 0 errors (exe 50,929 functions, QuickTime.qts
29,549, each language DLL 88), and the game boots, plays its movies and
plays in game. What had to be fixed on the way:

| Problem | Cause | Fix |
|---|---|---|
| Fullscreen only, stretched to the whole screen on an ultrawide | The game draws through DirectDraw, so the presenter never saw a frame to adopt | `LoadLibraryA("ddraw.dll")` and `DirectDrawCreate` fail (outside `--classic`). The game and QuickTime fall back to GDI, which draws into the host's 640x480 virtual DC, and the presenter takes over the window |
| Fox logo: missing first second, crackle at 4 s, a "boom" at 7.5 s, blocky frames | QuickTime opens movies with `FILE_FLAG_NO_BUFFERING`, then reads unaligned offsets and sizes into unaligned buffers. Windows 95 ignored the flag; NT fails those reads with error 87, and QuickTime decodes whatever was in the buffer. Each bad spot started at a 1 s audio chunk the read failed for | The `CreateFileA` shim clears the flag. Checked with `--readlog` (every movie read compared against the file) and a dump of the mixed sound compared block by block against an ffmpeg decode: identical |
| Crackle in every movie | DirectSound's buffer underran on the lifted mixer | `dsound.dll` is refused, so QuickTime uses `waveOut`; 0 underruns logged. `--dsound` allows it again |
| Very loud | The movies are mastered near full scale | `waveOutSetVolume` at open, 50% by default (`xfiles.ini` / `--volume`) |
| Window "not responding" during movies | `GetMessageA` blocked in the real call while QuickTime played on | In the virtual mode `GetMessageA` waits 15 ms at a time, without the lock, and presents frames between waits; window ghosting is off |
| Freeze on the hand-held device's switch | Deadlock. The shims call `PeekMessageA` holding the machine lock; Windows delivered a sent message to the game's window procedure from inside it, so the main thread held the lock twice (depth 2). In that procedure the game called QuickTime, which called `EnterCriticalSection` on a lock a QuickTime callback thread held. The native bridge's `mach_leave` gave back one level only, and the callback thread waited for the machine forever. Found by reading the hung process: the owner of `g_mach` and the threads' stacks, with the linker map | The native bridge releases every level (`mach_release` / `mach_reacquire`), as `native32_wait` already did. In `pcrecomp/runtime/native32/native32.c`; a candidate for pcrecomp upstream |
| "The cursor disappears" | Not a bug: the game's cursor (resource 129) is a 7-pixel cross, a hand over hotspots, and it is hidden for each short clip. At 2-3x scale it looks tiny | None |

Other pcrecomp change: `native32_yield` hands the machine over at any depth
(it yielded only at depth 1). It made no difference to the bugs above but is
right for the same reason as the bridge.
