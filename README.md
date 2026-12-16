# The X-Files Game: static recompilation

The X-Files Game (HyperBole Studios / Fox Interactive, 1998), **statically
recompiled to C** so it runs on Windows 10 and 11 without installing
QuickTime. The original needs QuickTime 3, whose installer doesn't work on
today's Windows.

It uses the [pcrecomp](https://github.com/sp00nznet/pcrecomp) toolkit (MIT),
the same way as [shogo-mad-recompile](https://github.com/Norther85/shogo-mad-recompile)
and [discworld-noir-recompilation](https://github.com/Norther85/discworld-noir-recompilation).
The copy of pcrecomp in `pcrecomp/` is the one from the Discworld Noir
project, with one file changed (`runtime/native32/native32.c`, see
[What was done](#what-was-done)). Its `LICENSE` and `NOTICE` are kept.

> **No game files are included, and none are downloaded for you.** You need
> your own copy of The X-Files Game (the 7 PC/Mac CDs). The recompiled C is
> generated on your machine from your copy and stays there: it is gitignored,
> like the game itself.

| Main menu | In game |
|---|---|
| ![The main menu in the recompiled game](screenshots/1.png) | ![A scene in the FBI office in the recompiled game](screenshots/2.png) |

## Status

Playable. Tested by hand on Windows 11:

| | Status |
|---|---|
| Fox logo, intro movies | Work, with clean picture and sound (the sound was checked sample-for-sample against an ffmpeg decode) |
| Main menu, Options | Work. Esc skips the intro movies |
| New Game | Works: the opening scenes play with video and sound |
| In-game play | Works: scenes, hotspots, inventory and the hand-held device were all tried |
| Mouse | Works in the scaled window. The cursor is the game's own: a small cross that turns into a hand over hotspots |
| Sound | Works through `waveOut`, at 50% volume by default (the movies are mastered loud) |
| Window | Windowed by default at 4:3, also on ultrawide screens. F11 fullscreen, F12 scaling, F10 settings |
| CDs | No swapping: all 7 discs are "in" at once as virtual drives |
| Saving and loading | Work: saves are `.x` files, chosen in a normal file dialog (the game folder by default). A save brought from another copy of the game loads too |
| Play-through | Not played through from start to end yet |

## Why the original doesn't run

The game is a Mac program brought to Windows with Apple's QuickTime Media
Layer (QTML): its pictures, files, memory and movies all go through
`QuickTime.qts`. QuickTime 3's installer fails on Windows 10/11, and the
community fix is installing QuickTime 7, which has been unsupported since
2016. The details are in [RECON.md](RECON.md).

## What was done

- **The lift:** `XFILES.EXE` (MSVC 4.2, 50,929 functions), Apple's
  `QuickTime.qts` from the game's own CD 1 (29,549 functions) and the four
  language DLLs are lifted to C, with 0 lift errors. QuickTime's own Cinepak,
  IMA, QDesign and text decoders and its sound mixer run as recompiled code, so
  nothing has to be installed.
- **The CDs:** seven virtual CD drives, one per extracted disc, each with its
  disc's volume label. The game finds every disc it asks for.
- **The registry** is a private file beside the program (`xfiles.reg`), so no
  administrator rights are needed.
- **The window:** DirectDraw is refused, so the game and QuickTime draw with
  GDI into a 640x480 picture that pcrecomp's presenter scales into a normal
  window at the right shape. `--classic` brings back the original DirectDraw
  fullscreen.
- **Movie reads:** QuickTime opens movies with `FILE_FLAG_NO_BUFFERING` and
  then reads into unaligned buffers. Windows 95 allowed that; NT fails those
  reads with error 87, which gave the Fox logo its crackle, its missing first
  second and its blocky frames. The host opens those files buffered.
- **Sound** goes through `waveOut` (DirectSound is refused: it crackled), with
  a volume setting.
- **Two deadlocks in the runtime** (fixed in `pcrecomp/runtime/native32`):
  - The game thread could hold the runtime's lock twice: Windows ran the
    game's window code from inside a host call. A Windows call then gave back
    only one level, so QuickTime's threads waited forever. This froze the
    hand-held device screen. Windows calls now give back every level.
  - `native32_yield` now also hands over the lock at any depth.

## Known problems

- The cursor is small in a large window: the game's cross is 7 pixels wide at
  640x480, and it isn't scaled with the picture.
- The game hides the cursor for a moment while each short clip plays. The
  original did the same.
- The whole game hasn't been played through yet. If something stops working,
  `build\xfiles.log` from that run says where.

## Building

You need Windows 10/11, Visual Studio 2022 (or the Build Tools) with the C++
x86 tools, CMake, Ninja, Python 3 and 7-Zip.

1. Extract the seven ISOs to `dvd\cd1` .. `dvd\cd7` (7-Zip, overwriting, so
   the data forks of the hybrid Mac/PC discs win):
   ```
   7z x -aoa -odvd\cd1 XFiles-TheGame_CD1of7.iso
   ```
2. In `xfiles-recomp\`:
   ```
   py -3 tools\setup_game.py     # game\ from dvd\cd1 (the minimum install and QuickTime.qts)
   py -3 tools\rebase.py         # work\rebased\
   py -3 tools\catalog.py        # the function catalog
   py -3 run_lift.py             # src\recomp\gen\
   build.cmd                     # build\xfiles.exe
   ```
   The lift and build take a while: there are about 80,000 functions.

## Playing

From `xfiles-recomp\`:

```
build\xfiles.exe --run
```

| Key | |
|---|---|
| Esc | skip a movie |
| F11 | fullscreen on/off |
| F12 | scaling (sharp, smooth, crt, nearest, integer) |
| F10 | settings |

Settings are kept in `build\xfiles.ini`; the volume is `[sound] volume=`
(0 to 100), or `--volume N`. Each run writes `build\xfiles.log`.

Options for testing: `--watchdog S`, `--shot S FILE.bmp`, `--key VK@S`,
`--click X,Y@S`, `--move X,Y@S`, `--cursorlog`, `--readlog`, `--msglog`,
`--filelog`, `--dsound`, `--classic`.
