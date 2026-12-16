/*
 * The X-Files Game - static recompilation host.
 *
 * A 32-bit host on pcrecomp's runtime/native32 (the native bridge, callbacks
 * and machine lock; see its header), laid out like discworld-recomp's and
 * shogo-recomp's. The guest modules, all lifted:
 *   - XFILES.EXE: HyperBole's VirtualCinema engine (MSVC 4.2);
 *   - QuickTime.qts: Apple's QuickTime 3.0 for Windows (QTML), from the QTW
 *     installer on CD 1. The game links Apple's QTML glue, whose 1,456 stubs
 *     all call theQuickTimeDispatcher: the movies (Cinepak, IMA 4:1, QDesign,
 *     text tracks) and the Mac Toolbox the engine was written against
 *     (QuickDraw GWorlds, the Memory and File Managers) both run in here;
 *   - XFILESE/C/S/T.DLL: the language DLLs (resources over a tiny CRT).
 * Each is mapped at the base tools/rebase.py gave it, bound, and attached.
 *
 * This file also:
 *   - the CDs: seven virtual CD drives, one per disc folder (dvd\cd1..cd7),
 *     each labelled as its disc (XFILES1..XFILES7). The game finds the disc
 *     a movie is on by volume label; with every disc "inserted" at once it
 *     never asks for a swap. Paths on those letters are redirected to the
 *     folders, for the game and QuickTime alike;
 *   - the registry: HKLM\Software\Fox Interactive is served from xfiles.reg
 *     beside the host (native32_registry);
 *   - diagnostics: crash reports (xfiles_crash.log), a watchdog, --shot,
 *     --key, --click, --msglog.
 *
 * Linked at /BASE:0x60000000 (CMakeLists.txt) so 0x00400000 (the exe),
 * 0x10000000.. (the language DLLs) and 0x6E000000 (QuickTime) are free.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <io.h>
#include <dbghelp.h>
#include <tlhelp32.h>

#include "native32.h"
#include "recomp_trace.h"
#include "present/present.h"

/* ---- the guest modules: same bases as tools/rebase.py ------------------ */
typedef struct {
    const char* name;
    uint32_t    base;
    int         attached;
} module_t;

static module_t g_modules[] = {
    { "xfiles.exe",    0x00400000u },
    { "quicktime.qts", 0x6E000000u },
    { "xfilese.dll",   0x10000000u },
    { "xfilesc.dll",   0x10100000u },
    { "xfiless.dll",   0x10200000u },
    { "xfilest.dll",   0x10300000u },
};
#define NMODULES ((int)(sizeof g_modules / sizeof g_modules[0]))

static module_t* g_exe = &g_modules[0];
static char g_game_dir[MAX_PATH];
static char g_host_dir[MAX_PATH];
static char g_guest_cmdline[1024];
static DWORD g_watchdog_s;
static int g_filelog;                /* --filelog: every path the guest opens */
static int g_volume = -1;             /* --volume N / [sound] volume=N: percent, default 50 */
static int g_dsound;                  /* --dsound: QuickTime may use DirectSound */
static char g_wavdump[MAX_PATH];     /* --wavdump DIR: what QuickTime plays, as .wav files (forces waveOut) */
static int g_wndlog;                 /* --wndlog: top-level windows and sound volume calls */
static int g_classic;                /* --classic: the game's own fullscreen window, no presenter */
static HWND g_game_hwnd;             /* the game's top-level window ("xfiles") */

#define ARG(n) MEM32(g_esp + 4 + 4 * (n))

static IMAGE_NT_HEADERS32* nt_of(uint32_t base) {
    uint8_t* b = (uint8_t*)(uintptr_t)base;
    return (IMAGE_NT_HEADERS32*)(b + ((IMAGE_DOS_HEADER*)b)->e_lfanew);
}

static module_t* module_by_base(uint32_t h) {
    for (int i = 0; i < NMODULES; i++)
        if (g_modules[i].base == h) return &g_modules[i];
    return NULL;
}

static module_t* module_by_name(const char* path) {
    const char* p = path;
    for (const char* s = path; *s; s++)
        if (*s == '\\' || *s == '/' || *s == ':') p = s + 1;
    for (int i = 0; i < NMODULES; i++)
        if (!_stricmp(p, g_modules[i].name)) return &g_modules[i];
    return NULL;
}

static int attach(module_t* m) {
    if (m->attached) return 1;
    m->attached = 1;
    uint8_t* b = (uint8_t*)(uintptr_t)m->base;
    IMAGE_NT_HEADERS32* nt = nt_of(m->base);
    IMAGE_DATA_DIRECTORY dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(b + dd.VirtualAddress);
         dd.VirtualAddress && d->Name; d++) {
        module_t* dep = module_by_name((const char*)(b + d->Name));
        if (dep && !attach(dep)) return 0;
    }
    if (nt->FileHeader.Characteristics & IMAGE_FILE_DLL && nt->OptionalHeader.AddressOfEntryPoint) {
        uint32_t args[3] = { m->base, DLL_PROCESS_ATTACH, 0 };
        fprintf(stderr, "[load] %s: DllMain\n", m->name);
        native32_call_guest(m->base + nt->OptionalHeader.AddressOfEntryPoint, 3, args);
        if (!g_eax) { fprintf(stderr, "[load] %s: DllMain failed\n", m->name); return 0; }
    }
    return 1;
}

/* ---- the loader's shims (stdcall, arguments from g_esp) ----------------- */

static void shim_LoadLibraryA(void) {
    const char* name = (const char*)(uintptr_t)ARG(0);
    module_t* m = module_by_name(name);
    if (!g_dsound && module_by_name(name) == NULL) {
        const char* b = strrchr(name, '\\');
        if (!_stricmp(b ? b + 1 : name, "dsound.dll")) {
            /* QuickTime falls back to waveOut, whose deeper queue rides out
             * the moments its sound thread waits for the machine lock
             * (through DirectSound those were audible crackles). */
            fprintf(stderr, "[load] %s refused (sound through waveOut; --dsound allows it)\n", name);
            g_eax = 0;
            g_esp += 4 + 1 * 4;
            return;
        }
    }
    if (!m && !g_classic) {
        const char* b = strrchr(name, '\\');
        if (!_stricmp(b ? b + 1 : name, "ddraw.dll") || !_stricmp(b ? b + 1 : name, "ddraw")) {
            /* No DirectDraw: QuickTime and the game draw through GDI, into
             * the 640x480 picture the presenter scales (4:3 on any monitor). */
            fprintf(stderr, "[load] %s refused (no DirectDraw; --classic allows it)\n", name);
            g_eax = 0;
            g_esp += 4 + 1 * 4;
            return;
        }
    }
    if (m) {
        g_eax = attach(m) ? m->base : 0;
        fprintf(stderr, "[load] %s -> %08X\n", name, g_eax);
    } else {
        g_eax = (uint32_t)(uintptr_t)LoadLibraryA(name);
        fprintf(stderr, "[load] %s native -> %08X\n", name, g_eax);
    }
    g_esp += 4 + 1 * 4;
}

static void shim_FreeLibrary(void) {
    g_eax = module_by_base(ARG(0)) ? TRUE : FreeLibrary((HMODULE)(uintptr_t)ARG(0));
    g_esp += 4 + 1 * 4;
}

/* The pointer: who shows, hides and sets it (--cursorlog). */
static int g_cursorlog;
static void shim_ShowCursor(void) {
    int r = ShowCursor((BOOL)ARG(0));
    if (g_cursorlog) fprintf(stderr, "[cursor] ShowCursor(%u) -> %d from sub_%08X thread %lu t=%lu\n", ARG(0), r, g_cur_func,
                             GetCurrentThreadId(), GetTickCount());
    g_eax = (uint32_t)r;
    g_esp += 4 + 1 * 4;
}
static void shim_SetCursor(void) {
    static uint32_t last = 1;
    HCURSOR r = SetCursor((HCURSOR)(uintptr_t)ARG(0));
    if (g_cursorlog && ARG(0) != last)
        fprintf(stderr, "[cursor] SetCursor(%08X) from sub_%08X thread %lu t=%lu\n", ARG(0), g_cur_func, GetCurrentThreadId(),
                GetTickCount());
    last = ARG(0);
    g_eax = (uint32_t)(uintptr_t)r;
    g_esp += 4 + 1 * 4;
}
static void shim_CreateCursor(void) {
    HCURSOR r = CreateCursor((HINSTANCE)(uintptr_t)ARG(0), (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4),
                             (const void*)(uintptr_t)ARG(5), (const void*)(uintptr_t)ARG(6));
    if (g_cursorlog) fprintf(stderr, "[cursor] CreateCursor(%dx%d) -> %p from sub_%08X\n", ARG(3), ARG(4), (void*)r, g_cur_func);
    g_eax = (uint32_t)(uintptr_t)r;
    g_esp += 4 + 7 * 4;
}
static void shim_DestroyCursor(void) {
    g_eax = DestroyCursor((HCURSOR)(uintptr_t)ARG(0));
    if (g_cursorlog) fprintf(stderr, "[cursor] DestroyCursor(%08X) -> %u from sub_%08X\n", ARG(0), g_eax, g_cur_func);
    g_esp += 4 + 1 * 4;
}
/* --cursorlog: what the system shows, whenever it changes. */
static DWORD WINAPI cursor_watch(LPVOID unused) {
    (void)unused;
    CURSORINFO last = { 0 };
    HWND lastw = 0;
    for (;;) {
        CURSORINFO ci = { sizeof ci };
        if (GetCursorInfo(&ci)) {
            HWND w = WindowFromPoint(ci.ptScreenPos);
            if (ci.flags != last.flags || ci.hCursor != last.hCursor || w != lastw)
                fprintf(stderr, "[cursor] shown: flags %lu handle %p at %ld,%ld over %p t=%lu\n", ci.flags, (void*)ci.hCursor,
                        ci.ptScreenPos.x, ci.ptScreenPos.y, (void*)w, GetTickCount());
            last = ci, lastw = w;
        }
        Sleep(100);
    }
}

/* DirectDrawCreate, imported by the game: unavailable outside --classic. */
static void shim_DirectDrawCreate(void) {
    static int said;
    if (!g_classic) {
        if (!said++) fprintf(stderr, "[ddraw] DirectDrawCreate refused (no DirectDraw; --classic allows it)\n");
        g_eax = 0x887600FF;   /* DDERR_NODIRECTDRAWSUPPORT */
    } else {
        typedef HRESULT(WINAPI * ddc_t)(void*, void*, void*);
        static ddc_t ddc;
        if (!ddc) ddc = (ddc_t)GetProcAddress(LoadLibraryA("ddraw.dll"), "DirectDrawCreate");
        g_eax = ddc ? (uint32_t)ddc((void*)(uintptr_t)ARG(0), (void*)(uintptr_t)ARG(1), (void*)(uintptr_t)ARG(2))
                    : 0x887600FF;
    }
    g_esp += 4 + 3 * 4;
}

static void shim_GetProcAddress(void) {
    uint32_t h = ARG(0);
    const char* name = (const char*)(uintptr_t)ARG(1);
    if (module_by_base(h)) {
        g_eax = (uint32_t)(uintptr_t)name < 0x10000u ? 0 : native32_export(h, name);
        if (!g_eax) fprintf(stderr, "[load] GetProcAddress(%s, %s) not found\n", module_by_base(h)->name,
                            (uint32_t)(uintptr_t)name < 0x10000u ? "#ordinal" : name);
    } else {
        g_eax = (uint32_t)(uintptr_t)GetProcAddress((HMODULE)(uintptr_t)h, name);
    }
    g_esp += 4 + 2 * 4;
}

static void shim_GetModuleHandleA(void) {
    const char* name = (const char*)(uintptr_t)ARG(0);
    module_t* m = name ? module_by_name(name) : g_exe;
    if (m && m != g_exe && !m->attached) m = NULL;   /* not loaded yet: QTML then loads it */
    g_eax = m ? m->base : (uint32_t)(uintptr_t)GetModuleHandleA(name);
    g_esp += 4 + 1 * 4;
}

static void shim_GetModuleFileNameA(void) {
    char* out = (char*)(uintptr_t)ARG(1);
    uint32_t size = ARG(2);
    module_t* m = ARG(0) ? module_by_base(ARG(0)) : g_exe;
    if (m) {
        char path[MAX_PATH];
        _snprintf(path, sizeof path - 1, "%s\\%s", g_game_dir, m->name);
        path[MAX_PATH - 1] = 0;
        uint32_t len = (uint32_t)strlen(path);
        if (size) {
            uint32_t k = len < size ? len : size - 1;
            memcpy(out, path, k);
            out[k] = 0;
            len = k;
        }
        g_eax = len;
    } else {
        g_eax = GetModuleFileNameA((HMODULE)(uintptr_t)ARG(0), out, size);
    }
    g_esp += 4 + 3 * 4;
}

static void shim_MessageBoxA(void) {
    fprintf(stderr, "[messagebox] %s: %s (from sub_%08X)\n", (char*)(uintptr_t)ARG(2), (char*)(uintptr_t)ARG(1), g_cur_func);
    fflush(stderr);
    if (g_watchdog_s) {
        g_eax = IDOK;   /* a scripted run: nobody to answer */
    } else {
        HWND o = (HWND)(uintptr_t)ARG(0);
        const char* t = (const char*)(uintptr_t)ARG(1);
        const char* c = (const char*)(uintptr_t)ARG(2);
        UINT f = ARG(3);
        int held = mach_release();
        g_eax = (uint32_t)MessageBoxA(o, t, c, f);
        mach_reacquire(held);
    }
    g_esp += 4 + 4 * 4;
}

/* ---- the CDs ---------------------------------------------------------------
 * Seven virtual CD-ROM drives, on the highest letters free on this machine,
 * one per disc folder. The real drives are reported too. */
#define NDISCS 7
static char g_cd_dir[NDISCS][MAX_PATH];   /* dvd\cdN, full paths */
static char g_cd_letter[NDISCS];
static int g_ncd;

static int cd_of(const char* p) {
    if (!p || !p[0] || p[1] != ':') return -1;
    char c = (char)(p[0] & ~0x20);
    for (int i = 0; i < g_ncd; i++)
        if (g_cd_letter[i] == c) return i;
    return -1;
}

/* A guest path on a virtual drive, as the folder's path (in a ring of
 * buffers: a call may redirect two paths). Anything else: unchanged. */
static const char* redirect(const char* p) {
    static char ring[4][2 * MAX_PATH];
    static int k;
    int d = cd_of(p);
    if (d < 0) return p;
    char* o = ring[k++ & 3];
    const char* rest = p + 2;
    while (*rest == '\\' || *rest == '/') rest++;
    _snprintf(o, 2 * MAX_PATH - 1, "%s\\%s", g_cd_dir[d], rest);
    o[2 * MAX_PATH - 1] = 0;
    return o;
}

static void cd_setup(const char* dvd) {
    DWORD used = GetLogicalDrives();
    char letter = 'Y';
    for (int i = 0; i < NDISCS; i++) {
        char dir[MAX_PATH];
        _snprintf(dir, sizeof dir - 1, "%s\\cd%d", dvd, i + 1);
        dir[MAX_PATH - 1] = 0;
        if (GetFileAttributesA(dir) == INVALID_FILE_ATTRIBUTES) {
            fprintf(stderr, "[cd] %s missing: disc %d not available\n", dir, i + 1);
            continue;
        }
        while (letter > 'D' && (used & (1u << (letter - 'A')))) letter--;
        if (letter <= 'D') break;
        GetFullPathNameA(dir, MAX_PATH, g_cd_dir[g_ncd], NULL);
        g_cd_letter[g_ncd++] = letter--;
    }
    for (int i = 0; i < g_ncd; i++)
        printf("  disc %c: %s\n", g_cd_letter[i], g_cd_dir[i]);
}

static int disc_number(int i) {          /* dvd\cdN -> N */
    const char* s = strrchr(g_cd_dir[i], 'd');
    return s ? atoi(s + 1) : i + 1;
}

static void shim_GetLogicalDrives(void) {
    g_eax = GetLogicalDrives();
    for (int i = 0; i < g_ncd; i++) g_eax |= 1u << (g_cd_letter[i] - 'A');
    g_esp += 4;
}

static void shim_GetDriveTypeA(void) {
    const char* p = (const char*)(uintptr_t)ARG(0);
    g_eax = cd_of(p) >= 0 ? DRIVE_CDROM : GetDriveTypeA(p);
    g_esp += 4 + 1 * 4;
}

static void shim_GetVolumeInformationA(void) {
    const char* p = (const char*)(uintptr_t)ARG(0);
    int d = cd_of(p);
    if (d < 0) {
        g_eax = GetVolumeInformationA(p, (char*)(uintptr_t)ARG(1), ARG(2), (DWORD*)(uintptr_t)ARG(3),
                                      (DWORD*)(uintptr_t)ARG(4), (DWORD*)(uintptr_t)ARG(5),
                                      (char*)(uintptr_t)ARG(6), ARG(7));
    } else {
        char label[16];
        _snprintf(label, sizeof label, "XFILES%d", disc_number(d));
        if (ARG(1) && ARG(2)) strncpy_s((char*)(uintptr_t)ARG(1), ARG(2), label, _TRUNCATE);
        if (ARG(3)) MEM32(ARG(3)) = 0x19980604u + disc_number(d);
        if (ARG(4)) MEM32(ARG(4)) = 31;
        if (ARG(5)) MEM32(ARG(5)) = 0x00080000u;   /* FILE_READ_ONLY_VOLUME */
        if (ARG(6) && ARG(7)) strncpy_s((char*)(uintptr_t)ARG(6), ARG(7), "CDFS", _TRUNCATE);
        g_eax = TRUE;
        if (g_filelog) fprintf(stderr, "[cd] label of %s: %s\n", p, label);
    }
    g_esp += 4 + 8 * 4;
}

static void shim_GetDiskFreeSpaceA(void) {
    const char* p = (const char*)(uintptr_t)ARG(0);
    if (cd_of(p) >= 0) {
        if (ARG(1)) MEM32(ARG(1)) = 1;          /* sectors per cluster */
        if (ARG(2)) MEM32(ARG(2)) = 2048;       /* bytes per sector */
        if (ARG(3)) MEM32(ARG(3)) = 0;          /* free */
        if (ARG(4)) MEM32(ARG(4)) = 330000;     /* total: 650 MB */
        g_eax = TRUE;
    } else {
        /* Win9x-era code multiplies these into 32 bits: keep it under 2 GB. */
        DWORD spc = 0, bps = 0, fr = 0, tot = 0;
        g_eax = GetDiskFreeSpaceA(p, &spc, &bps, &fr, &tot);
        if (g_eax && spc && bps) {
            DWORD cap = 0x7FFFFFFFu / (spc * bps);
            if (fr > cap) fr = cap;
            if (tot > cap) tot = cap;
        }
        if (ARG(1)) MEM32(ARG(1)) = spc;
        if (ARG(2)) MEM32(ARG(2)) = bps;
        if (ARG(3)) MEM32(ARG(3)) = fr;
        if (ARG(4)) MEM32(ARG(4)) = tot;
    }
    g_esp += 4 + 5 * 4;
}

static void filelog(const char* what, const char* p, const char* q, uint32_t r) {
    if (g_filelog) fprintf(stderr, "[file] %s %s%s%s -> %08X\n", what, p, q != p ? " = " : "", q != p ? q : "", r);
}

/* --readlog: every read from a movie, checked against a second handle on the
 * same file (the bytes QuickTime got against the bytes on the disc). */
static int g_readlog;
static struct { HANDLE h, check; char name[32]; } g_rl[64];
static void readlog_open(HANDLE h, const char* real) {
    if (!g_readlog || h == INVALID_HANDLE_VALUE) return;
    const char* e = strrchr(real, '.');
    if (!e || (_stricmp(e, ".XMV") && _stricmp(e, ".NMV") && _stricmp(e, ".AMV"))) return;
    for (int i = 0; i < 64; i++)
        if (!g_rl[i].h || g_rl[i].h == h) {
            if (g_rl[i].check) CloseHandle(g_rl[i].check);
            g_rl[i].h = h;
            g_rl[i].check = CreateFileA(real, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            const char* b = strrchr(real, '\\');
            _snprintf(g_rl[i].name, 31, "%s", b ? b + 1 : real);
            return;
        }
}
static int readlog_find(HANDLE h) {
    for (int i = 0; i < 64; i++) if (g_rl[i].h == h) return i;
    return -1;
}

static void shim_ReadFile(void) {
    HANDLE h = (HANDLE)(uintptr_t)ARG(0);
    void* buf = (void*)(uintptr_t)ARG(1);
    DWORD n = ARG(2);
    DWORD* got = (DWORD*)(uintptr_t)ARG(3);
    OVERLAPPED* ov = (OVERLAPPED*)(uintptr_t)ARG(4);
    int k = g_readlog ? readlog_find(h) : -1;
    LONG hi = 0;
    DWORD pos = k < 0 ? 0 : ov ? ov->Offset : SetFilePointer(h, 0, &hi, FILE_CURRENT);
    DWORD t0 = GetTickCount();
    int held = mach_release();
    BOOL r = ReadFile(h, buf, n, got, ov);
    DWORD err = GetLastError();
    mach_reacquire(held);
    SetLastError(err);
    g_eax = r;
    if (k >= 0) {
        DWORD have = got ? *got : 0;
        const char* verdict = "";
        if (r && have) {
            static uint8_t* tmp; static DWORD cap;
            if (cap < have) { free(tmp); tmp = malloc(cap = have); }
            DWORD g2 = 0;
            SetFilePointer(g_rl[k].check, pos, NULL, FILE_BEGIN);
            ReadFile(g_rl[k].check, tmp, have, &g2, NULL);
            verdict = g2 == have && !memcmp(tmp, buf, have) ? "ok" : "MISMATCH";
        }
        fprintf(stderr, "[read] t=%lu %s @%lu n=%lu ov=%p -> r=%d got=%lu err=%lu %lums %s\n", t0, g_rl[k].name, pos, n,
                (void*)ov, r, have, r ? 0 : err, GetTickCount() - t0, verdict);
    }
    g_esp += 4 + 5 * 4;
}

static void shim_CreateFileA(void) {
    const char* p = (const char*)(uintptr_t)ARG(0);
    const char* q = redirect(p);
    DWORD access = ARG(1);
    if (q != p) access &= ~(GENERIC_WRITE | DELETE);   /* a CD */
    /* QuickTime opens movies unbuffered, and reads into buffers that are not
     * sector-aligned: Windows 9x let that pass, NT fails the read (error 87)
     * and the movie lost those 16-32 KB, heard and seen in the Fox logo as
     * bursts of noise and broken blocks. Buffered, every read works. */
    DWORD flags = ARG(5);
    if (g_readlog && (flags & FILE_FLAG_NO_BUFFERING)) fprintf(stderr, "[file] unbuffered open of %s: made buffered\n", q);
    flags &= ~FILE_FLAG_NO_BUFFERING;
    g_eax = (uint32_t)(uintptr_t)CreateFileA(q, access, ARG(2), (SECURITY_ATTRIBUTES*)(uintptr_t)ARG(3), ARG(4),
                                             flags, (HANDLE)(uintptr_t)ARG(6));
    filelog("open", p, q, g_eax);
    readlog_open((HANDLE)(uintptr_t)g_eax, q);
    g_esp += 4 + 7 * 4;
}

static void shim_FindFirstFileA(void) {
    const char* p = (const char*)(uintptr_t)ARG(0);
    const char* q = redirect(p);
    g_eax = (uint32_t)(uintptr_t)FindFirstFileA(q, (WIN32_FIND_DATAA*)(uintptr_t)ARG(1));
    filelog("find", p, q, g_eax);
    g_esp += 4 + 2 * 4;
}

static void shim_GetFileAttributesA(void) {
    const char* p = (const char*)(uintptr_t)ARG(0);
    const char* q = redirect(p);
    g_eax = GetFileAttributesA(q);
    if (q != p && g_eax != INVALID_FILE_ATTRIBUTES) g_eax |= FILE_ATTRIBUTE_READONLY;
    filelog("attr", p, q, g_eax);
    g_esp += 4 + 1 * 4;
}

static void shim_GetShortPathNameA(void) {
    const char* p = (const char*)(uintptr_t)ARG(0);
    const char* q = redirect(p);
    if (q != p) {   /* the guest's own name for it, as a CD has no 8.3 names to give */
        size_t n = strlen(p);
        g_eax = (uint32_t)n;
        if (ARG(2) > n) { memmove((char*)(uintptr_t)ARG(1), p, n + 1); }
        else g_eax = (uint32_t)n + 1;
    } else {
        g_eax = GetShortPathNameA(p, (char*)(uintptr_t)ARG(1), ARG(2));
    }
    g_esp += 4 + 3 * 4;
}

static void shim_SetCurrentDirectoryA(void) {
    const char* p = (const char*)(uintptr_t)ARG(0);
    const char* q = redirect(p);
    g_eax = SetCurrentDirectoryA(q);
    filelog("cd", p, q, g_eax);
    g_esp += 4 + 1 * 4;
}

static void shim_SearchPathA(void) {
    const char* path = (const char*)(uintptr_t)ARG(0);
    g_eax = SearchPathA(path ? redirect(path) : NULL, (const char*)(uintptr_t)ARG(1),
                        (const char*)(uintptr_t)ARG(2), ARG(3), (char*)(uintptr_t)ARG(4),
                        (char**)(uintptr_t)ARG(5));
    filelog("search", (const char*)(uintptr_t)ARG(1), (const char*)(uintptr_t)ARG(1), g_eax);
    g_esp += 4 + 6 * 4;
}

static void shim_mmioOpenA(void) {
    char* p = (char*)(uintptr_t)ARG(0);
    const char* q = p ? redirect(p) : p;
    char buf[2 * MAX_PATH];
    if (q != p) strcpy_s(buf, sizeof buf, q);
    g_eax = (uint32_t)(uintptr_t)mmioOpenA(q != p ? buf : p, (MMIOINFO*)(uintptr_t)ARG(1), ARG(2));
    if (p) filelog("mmio", p, q, g_eax);
    g_esp += 4 + 3 * 4;
}

/* Memory as a 1998 machine would report it. The engine's purgeable-cache
 * budget (0x004945D7) is dwAvailVirtual * 3 / 4 in signed 32 bits, capped
 * at 4 MB from above only. A large-address-aware process has ~3 GB of free
 * address space: the multiply overflows, the budget goes negative, and the
 * purge loop (0x0046ED40 -> 0x0046EAA0) spins forever before the first
 * window. Every field is kept under 2 GB, and AvailVirtual * 3 under 2^31. */
static void shim_GlobalMemoryStatus(void) {
    MEMORYSTATUS* m = (MEMORYSTATUS*)(uintptr_t)ARG(0);
    m->dwLength = sizeof *m;
    m->dwMemoryLoad = 30;
    m->dwTotalPhys = 256u << 20;
    m->dwAvailPhys = 160u << 20;
    m->dwTotalPageFile = 1024u << 20;
    m->dwAvailPageFile = 768u << 20;
    m->dwTotalVirtual = 0x7FFE0000u;
    m->dwAvailVirtual = 512u << 20;
    g_esp += 4 + 1 * 4;
}

/* ---- sound diagnostics: --wavdump DIR, --wndlog ------------------------- */
typedef struct { uint32_t h; FILE* f; WAVEFORMATEX fmt; uint32_t bytes; } wavdump_t;
static wavdump_t g_wd[16];
static int g_nwd;

static void wav_header(FILE* f, const WAVEFORMATEX* w, uint32_t bytes) {
    uint32_t riff = 36 + bytes, fmtlen = 16;
    fseek(f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
    fwrite(&fmtlen, 4, 1, f); fwrite(w, 16, 1, f);
    fwrite("data", 1, 4, f); fwrite(&bytes, 4, 1, f);
    fseek(f, 0, SEEK_END);
}

static void shim_waveOutOpen(void) {
    const WAVEFORMATEX* w = (const WAVEFORMATEX*)(uintptr_t)ARG(2);
    /* winmm calls QuickTime's (lifted) callback from its own thread: give the
     * machine up for the call, as native32's bridge does. */
    int held = mach_release();
    MMRESULT r = waveOutOpen((HWAVEOUT*)(uintptr_t)ARG(0), ARG(1), w, ARG(3), ARG(4), ARG(5));
    mach_reacquire(held);
    g_eax = r;
    if (!g_eax && ARG(0) && !(ARG(5) & WAVE_FORMAT_QUERY)) {
        /* The movies are mastered near full scale: the whole game's sound
         * at g_volume percent (waveOutSetVolume is this program's level in
         * the Windows mixer; the game never sets it itself). */
        DWORD v = (DWORD)(g_volume * 0xFFFF / 100);
        waveOutSetVolume((HWAVEOUT)(uintptr_t)MEM32(ARG(0)), v | v << 16);
    }
    if (w) fprintf(stderr, "[wave] open: tag %u, %u ch, %lu Hz, %u bits, flags %08X -> %u\n", w->wFormatTag,
                   w->nChannels, w->nSamplesPerSec, w->wBitsPerSample, ARG(5), g_eax);
    if (!g_eax && ARG(0) && !(ARG(5) & WAVE_FORMAT_QUERY) && g_wavdump[0] && g_nwd < 16) {
        char path[MAX_PATH];
        _snprintf(path, sizeof path - 1, "%s\\wave%02d.wav", g_wavdump, g_nwd);
        path[MAX_PATH - 1] = 0;
        wavdump_t* d = &g_wd[g_nwd++];
        d->h = MEM32(ARG(0));
        d->fmt = *w;
        d->bytes = 0;
        d->f = fopen(path, "wb");
        if (d->f) wav_header(d->f, w, 0);
    }
    g_esp += 4 + 6 * 4;
}

/* Underruns: a write while none of the device's earlier buffers is still
 * queued means it ran dry (a click). Counted per device, logged now and then. */
static struct { uint32_t h; WAVEHDR* q[64]; int n, writes, dry; } g_wq[8];
static void wave_underrun_check(uint32_t h, WAVEHDR* hdr) {
    int k;
    for (k = 0; k < 8 && g_wq[k].h && g_wq[k].h != h; k++) {}
    if (k == 8) return;
    g_wq[k].h = h;
    int live = 0, j = 0;
    for (int i = 0; i < g_wq[k].n; i++)
        if (!(g_wq[k].q[i]->dwFlags & WHDR_DONE) && g_wq[k].q[i] != hdr) { live++; g_wq[k].q[j++] = g_wq[k].q[i]; }
    g_wq[k].n = j;
    if (g_wq[k].writes++ > 0 && !live) {
        g_wq[k].dry++;
        if (g_wndlog || g_wq[k].dry <= 5 || !(g_wq[k].dry % 50))
            fprintf(stderr, "[wave] underrun %d on %08X (write %d, t=%lu)\n", g_wq[k].dry, h, g_wq[k].writes, GetTickCount());
    }
    if (g_wq[k].n < 64) g_wq[k].q[g_wq[k].n++] = hdr;
}

static void shim_waveOutWrite(void) {
    const WAVEHDR* hdr = (const WAVEHDR*)(uintptr_t)ARG(1);
    if (hdr) wave_underrun_check(ARG(0), (WAVEHDR*)hdr);
    for (int i = 0; i < g_nwd; i++)
        if (g_wd[i].h == ARG(0) && g_wd[i].f && hdr) {
            fwrite(hdr->lpData, 1, hdr->dwBufferLength, g_wd[i].f);
            g_wd[i].bytes += hdr->dwBufferLength;
            wav_header(g_wd[i].f, &g_wd[i].fmt, g_wd[i].bytes);
            fflush(g_wd[i].f);
        }
    uint32_t h = ARG(0), p = ARG(1), n = ARG(2);
    int held = mach_release();
    MMRESULT r = waveOutWrite((HWAVEOUT)(uintptr_t)h, (WAVEHDR*)(uintptr_t)p, n);
    mach_reacquire(held);
    g_eax = r;
    g_esp += 4 + 3 * 4;
}

static void shim_waveOutSetVolume(void) {
    if (g_wndlog) fprintf(stderr, "[wave] SetVolume(%08X, %08X) from sub_%08X\n", ARG(0), ARG(1), g_cur_func);
    uint32_t h = ARG(0), v = ARG(1);
    int held = mach_release();
    MMRESULT r = waveOutSetVolume((HWAVEOUT)(uintptr_t)h, v);
    mach_reacquire(held);
    g_eax = r;
    g_esp += 4 + 2 * 4;
}

static void shim_CreateWindowExA(void) {
    const char* cls = (const char*)(uintptr_t)ARG(1);
    const char* title = (const char*)(uintptr_t)ARG(2);
    g_eax = (uint32_t)(uintptr_t)CreateWindowExA(ARG(0), cls, title, ARG(3), (int)ARG(4), (int)ARG(5), (int)ARG(6),
                                                 (int)ARG(7), (HWND)(uintptr_t)ARG(8), (HMENU)(uintptr_t)ARG(9),
                                                 (HINSTANCE)(uintptr_t)ARG(10), (void*)(uintptr_t)ARG(11));
    if (g_eax && !ARG(8) && (uintptr_t)cls >= 0x10000 && !_stricmp(cls, "xfiles")) g_game_hwnd = (HWND)(uintptr_t)g_eax;
    if (g_wndlog)
        fprintf(stderr, "[wnd] CreateWindowExA(ex %08X, %s, \"%s\", style %08X, %d,%d %dx%d, parent %08X) -> %08X from sub_%08X\n",
                ARG(0), (uintptr_t)cls < 0x10000 ? "#atom" : cls, title ? title : "", ARG(3), (int)ARG(4),
                (int)ARG(5), (int)ARG(6), (int)ARG(7), ARG(8), g_eax, g_cur_func);
    g_esp += 4 + 12 * 4;
}


/* ---- the window ------------------------------------------------------------
 * The game (a Mac program under QTML) makes a popup the size of the screen,
 * blacks it and draws its 640x480 picture in the middle with GDI, as it did
 * on a 1998 monitor. Here (unless --classic) the guest sees a 640x480
 * screen instead, so its window is 640x480 at 0,0, and every DC it gets for
 * that window (GetDC, GetWindowDC, BeginPaint) is one memory DC holding a
 * 640x480 32-bit DIB. That picture goes to pcrecomp's presenter, which takes
 * the real window over: resizable, square pixels scaled to fit, F11
 * fullscreen, F10 settings, F12 scaling. The pointer and the window's own
 * geometry are mapped back to the 640x480 frame for the guest. */
#define VW 640
#define VH 480
present_hooks present_title = {
    .name = "The X-Files", .ini = "xfiles.ini", .section = "display",
    .shape_w = 4, .shape_h = 3,
};
static HDC g_vdc;                    /* the guest's DC for it */
static uint32_t* g_vbits;
static volatile LONG g_vdirty;
static DWORD g_vlast;
static HDC g_paint_real;             /* BeginPaint's own DC, for EndPaint */

static int virt(void) { return !g_classic; }
static int is_game(uint32_t h) { return virt() && g_game_hwnd && (HWND)(uintptr_t)h == g_game_hwnd; }

static HDC vdc(void) {
    if (!g_vdc) {
        BITMAPINFO bi = { { sizeof(BITMAPINFOHEADER), VW, -VH, 1, 32, BI_RGB } };
        HDC scr = GetDC(NULL);
        g_vdc = CreateCompatibleDC(scr);
        ReleaseDC(NULL, scr);
        HBITMAP b = CreateDIBSection(g_vdc, &bi, DIB_RGB_COLORS, (void**)&g_vbits, NULL, 0);
        SelectObject(g_vdc, b);
        PatBlt(g_vdc, 0, 0, VW, VH, BLACKNESS);
    }
    /* As a fresh window DC: no clip, origins at 0. */
    SelectClipRgn(g_vdc, NULL);
    SetViewportOrgEx(g_vdc, 0, 0, NULL);
    SetWindowOrgEx(g_vdc, 0, 0, NULL);
    InterlockedExchange(&g_vdirty, 1);
    return g_vdc;
}

/* The picture to the presenter, at most every 10 ms, on the window's thread. */
static void vpresent(int force) {
    static int said;
    if (!virt() || !g_game_hwnd || !g_vbits) return;
    if (!IsWindowVisible(g_game_hwnd) || GetWindowThreadProcessId(g_game_hwnd, NULL) != GetCurrentThreadId()) {
        if (!said++) fprintf(stderr, "[present] not yet: visible %d, window thread %lu, this thread %lu\n",
                             IsWindowVisible(g_game_hwnd), GetWindowThreadProcessId(g_game_hwnd, NULL),
                             GetCurrentThreadId());
        return;
    }
    DWORD now = GetTickCount();
    if (!force && now - g_vlast < 10) return;
    g_vlast = now;
    GdiFlush();
    present_frame f = { g_vbits, VW, VH, 32, VW * 4, NULL, 0, 0 };
    present_show(g_game_hwnd, &f);
    InterlockedExchange(&g_vdirty, 0);
}

static void shim_GetDC(void) {
    uint32_t h = ARG(0);
    g_eax = is_game(h) ? (uint32_t)(uintptr_t)vdc() : (uint32_t)(uintptr_t)GetDC((HWND)(uintptr_t)h);
    g_esp += 4 + 1 * 4;
}

static void shim_GetWindowDC(void) {
    uint32_t h = ARG(0);
    g_eax = is_game(h) ? (uint32_t)(uintptr_t)vdc() : (uint32_t)(uintptr_t)GetWindowDC((HWND)(uintptr_t)h);
    g_esp += 4 + 1 * 4;
}

static void shim_ReleaseDC(void) {
    if (g_vdc && (HDC)(uintptr_t)ARG(1) == g_vdc) { g_eax = 1; vpresent(0); }
    else g_eax = ReleaseDC((HWND)(uintptr_t)ARG(0), (HDC)(uintptr_t)ARG(1));
    g_esp += 4 + 2 * 4;
}

static void shim_BeginPaint(void) {
    uint32_t h = ARG(0);
    PAINTSTRUCT* ps = (PAINTSTRUCT*)(uintptr_t)ARG(1);
    g_eax = (uint32_t)(uintptr_t)BeginPaint((HWND)(uintptr_t)h, ps);
    if (g_eax && is_game(h)) {
        g_paint_real = ps->hdc;
        ps->hdc = vdc();
        SetRect(&ps->rcPaint, 0, 0, VW, VH);
        g_eax = (uint32_t)(uintptr_t)ps->hdc;
    }
    g_esp += 4 + 2 * 4;
}

static void shim_EndPaint(void) {
    uint32_t h = ARG(0);
    PAINTSTRUCT* ps = (PAINTSTRUCT*)(uintptr_t)ARG(1);
    if (is_game(h) && ps->hdc == g_vdc) { ps->hdc = g_paint_real; vpresent(1); }
    g_eax = EndPaint((HWND)(uintptr_t)h, ps);
    g_esp += 4 + 2 * 4;
}

static void shim_WindowFromDC(void) {
    HDC dc = (HDC)(uintptr_t)ARG(0);
    g_eax = g_vdc && dc == g_vdc ? (uint32_t)(uintptr_t)g_game_hwnd : (uint32_t)(uintptr_t)WindowFromDC(dc);
    g_esp += 4 + 1 * 4;
}

static void shim_GetSystemMetrics(void) {
    int i = (int)ARG(0);
    g_eax = GetSystemMetrics(i);
    if (virt()) switch (i) {
    case SM_CXSCREEN: case SM_CXFULLSCREEN: case SM_CXVIRTUALSCREEN: case SM_CXMAXIMIZED: g_eax = VW; break;
    case SM_CYSCREEN: case SM_CYFULLSCREEN: case SM_CYVIRTUALSCREEN: case SM_CYMAXIMIZED: g_eax = VH; break;
    case SM_XVIRTUALSCREEN: case SM_YVIRTUALSCREEN: g_eax = 0; break;
    case SM_CMONITORS: g_eax = 1; break;
    }
    g_esp += 4 + 1 * 4;
}

static void shim_GetDeviceCaps(void) {
    int i = (int)ARG(1);
    g_eax = GetDeviceCaps((HDC)(uintptr_t)ARG(0), i);
    if (virt() && (GetObjectType((HDC)(uintptr_t)ARG(0)) == OBJ_DC || (HDC)(uintptr_t)ARG(0) == g_vdc)) {
        if (i == HORZRES || i == DESKTOPHORZRES) g_eax = VW;
        if (i == VERTRES || i == DESKTOPVERTRES) g_eax = VH;
    }
    g_esp += 4 + 2 * 4;
}

static void shim_SystemParametersInfoA(void) {
    if (virt() && ARG(0) == SPI_GETWORKAREA && ARG(2)) {
        SetRect((RECT*)(uintptr_t)ARG(2), 0, 0, VW, VH);
        g_eax = TRUE;
    } else {
        g_eax = SystemParametersInfoA(ARG(0), ARG(1), (void*)(uintptr_t)ARG(2), ARG(3));
    }
    g_esp += 4 + 4 * 4;
}

static int is_screenish(uint32_t h) {   /* the game's window, or the desktop */
    return virt() && (is_game(h) || (HWND)(uintptr_t)h == GetDesktopWindow());
}

static void shim_GetClientRect(void) {
    uint32_t h = ARG(0);
    if (is_screenish(h)) { SetRect((RECT*)(uintptr_t)ARG(1), 0, 0, VW, VH); g_eax = TRUE; }
    else g_eax = GetClientRect((HWND)(uintptr_t)h, (RECT*)(uintptr_t)ARG(1));
    g_esp += 4 + 2 * 4;
}

static void shim_GetWindowRect(void) {
    uint32_t h = ARG(0);
    if (is_screenish(h)) { SetRect((RECT*)(uintptr_t)ARG(1), 0, 0, VW, VH); g_eax = TRUE; }
    else g_eax = GetWindowRect((HWND)(uintptr_t)h, (RECT*)(uintptr_t)ARG(1));
    g_esp += 4 + 2 * 4;
}

/* The pointer, in the guest's screen coordinates: frame pixels. */
static void real_to_frame(POINT* p) {
    if (!g_game_hwnd) return;
    ScreenToClient(g_game_hwnd, p);
    int x = p->x, y = p->y;
    if (!present_client_to_frame(g_game_hwnd, &x, &y)) {
        x = x < 0 ? 0 : x >= VW ? VW - 1 : x;
        y = y < 0 ? 0 : y >= VH ? VH - 1 : y;
    }
    p->x = x, p->y = y;
}

static volatile LONG g_ptr_x = -1, g_ptr_y = -1;   /* --click: the pointer the guest reads */
static void shim_GetCursorPos(void) {
    POINT* p = (POINT*)(uintptr_t)ARG(0);
    g_eax = GetCursorPos(p);
    if (g_eax && virt()) {
        real_to_frame(p);
        if (g_ptr_x >= 0) p->x = g_ptr_x, p->y = g_ptr_y;
    }
    g_esp += 4 + 1 * 4;
}

static void shim_GetMessagePos(void) {
    DWORD r = GetMessagePos();
    if (virt()) {
        POINT p = { (short)LOWORD(r), (short)HIWORD(r) };
        real_to_frame(&p);
        if (g_ptr_x >= 0) p.x = g_ptr_x, p.y = g_ptr_y;
        r = MAKELONG(p.x, p.y);
    }
    g_eax = r;
    g_esp += 4;
}

/* Guest screen = guest client for its windows (all at 0,0 in its world). */
static void shim_ScreenToClient(void) {
    if (virt()) g_eax = TRUE;
    else g_eax = ScreenToClient((HWND)(uintptr_t)ARG(0), (POINT*)(uintptr_t)ARG(1));
    g_esp += 4 + 2 * 4;
}

static void shim_ClientToScreen(void) {
    if (virt()) g_eax = TRUE;
    else g_eax = ClientToScreen((HWND)(uintptr_t)ARG(0), (POINT*)(uintptr_t)ARG(1));
    g_esp += 4 + 2 * 4;
}

static void shim_MapWindowPoints(void) {
    if (virt()) g_eax = 0;
    else g_eax = MapWindowPoints((HWND)(uintptr_t)ARG(0), (HWND)(uintptr_t)ARG(1), (POINT*)(uintptr_t)ARG(2), ARG(3));
    g_esp += 4 + 4 * 4;
}

static void shim_SetCursorPos(void) {
    if (virt()) g_eax = TRUE;
    else g_eax = SetCursorPos((int)ARG(0), (int)ARG(1));
    g_esp += 4 + 2 * 4;
}

static void shim_ClipCursor(void) {
    if (virt()) g_eax = TRUE;
    else g_eax = ClipCursor((const RECT*)(uintptr_t)ARG(0));
    g_esp += 4 + 1 * 4;
}

/* The game's own moves, sizes and styles for its window: the presenter's. */
static void shim_MoveWindow(void) {
    if (is_game(ARG(0)) && g_present_owns_window) g_eax = TRUE;
    else g_eax = MoveWindow((HWND)(uintptr_t)ARG(0), (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4), ARG(5));
    g_esp += 4 + 6 * 4;
}

static void shim_SetWindowPos(void) {
    uint32_t h = ARG(0), flags = ARG(6);
    if (is_game(h) && g_present_owns_window) {
        g_eax = SetWindowPos((HWND)(uintptr_t)h, NULL, 0, 0, 0, 0,
                             (flags & (SWP_SHOWWINDOW | SWP_HIDEWINDOW)) | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER |
                             SWP_NOACTIVATE);
    } else {
        g_eax = SetWindowPos((HWND)(uintptr_t)h, (HWND)(uintptr_t)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4),
                             (int)ARG(5), flags);
    }
    g_esp += 4 + 7 * 4;
}

static void shim_SetWindowLongA(void) {
    uint32_t h = ARG(0);
    int i = (int)ARG(1);
    if (is_game(h) && g_present_owns_window && (i == GWL_STYLE || i == GWL_EXSTYLE)) {
        g_eax = GetWindowLongA((HWND)(uintptr_t)h, i);
    } else if (is_game(h) && g_present_owns_window && i == GWL_WNDPROC) {
        g_eax = (uint32_t)(uintptr_t)present_swap_game_proc((void*)(uintptr_t)ARG(2));
    } else {
        g_eax = SetWindowLongA((HWND)(uintptr_t)h, i, (LONG)ARG(2));
    }
    g_esp += 4 + 3 * 4;
}

static void shim_InvalidateRect(void) {
    uint32_t h = ARG(0);
    g_eax = InvalidateRect((HWND)(uintptr_t)h, is_game(h) ? NULL : (const RECT*)(uintptr_t)ARG(1), ARG(2));
    g_esp += 4 + 3 * 4;
}

static void shim_GetUpdateRect(void) {
    uint32_t h = ARG(0);
    RECT* r = (RECT*)(uintptr_t)ARG(1);
    g_eax = GetUpdateRect((HWND)(uintptr_t)h, r, ARG(2));
    if (is_game(h) && r) { if (g_eax) SetRect(r, 0, 0, VW, VH); else SetRectEmpty(r); }
    g_esp += 4 + 3 * 4;
}

static void map_msg(MSG* m) {
    if (!virt() || !m) return;
    POINT p = m->pt;
    real_to_frame(&p);
    m->pt = p;
}

/* The guest's message pumps: the picture goes out from here too, and the
 * presenter's keys (F9-F12, Alt+Enter, its menu) never reach the game. */
static void shim_PeekMessageA(void) {
    MSG* m = (MSG*)(uintptr_t)ARG(0);
    uint32_t h = ARG(1), lo = ARG(2), hi = ARG(3), rm = ARG(4);
    vpresent(0);
    for (;;) {
        BOOL r = PeekMessageA(m, (HWND)(uintptr_t)h, lo, hi, rm);
        if (r && virt() && (rm & PM_REMOVE) && present_takes_message(m)) {
            TranslateMessage(m);
            DispatchMessageA(m);
            continue;
        }
        g_eax = r;
        break;
    }
    if (g_eax) map_msg(m);
    g_esp += 4 + 5 * 4;
}

static void shim_GetMessageA(void) {
    MSG* m = (MSG*)(uintptr_t)ARG(0);
    uint32_t h = ARG(1), lo = ARG(2), hi = ARG(3);
    vpresent(1);
    for (;;) {
        BOOL r;
        if (virt()) {
            /* Not a plain GetMessage: while the game waits here QuickTime
             * still draws (a movie playing on), and the picture must reach
             * the window. Wake every 15 ms and show what changed. */
            if (PeekMessageA(m, (HWND)(uintptr_t)h, lo, hi, PM_REMOVE)) {
                r = m->message == WM_QUIT ? 0 : 1;
            } else {
                int held = mach_release();
                MsgWaitForMultipleObjects(0, NULL, FALSE, 15, QS_ALLINPUT);
                mach_reacquire(held);
                vpresent(0);
                continue;
            }
        } else {
            int held = mach_release();
            r = GetMessageA(m, (HWND)(uintptr_t)h, lo, hi);
            mach_reacquire(held);
        }
        if (r > 0 && virt() && present_takes_message(m)) {
            TranslateMessage(m);
            DispatchMessageA(m);
            continue;
        }
        g_eax = (uint32_t)r;
        break;
    }
    if ((int)g_eax > 0) map_msg(m);
    g_esp += 4 + 4 * 4;
}

/* The game's own exit: logged with where it came from, then the real call. */
static void shim_ExitProcess(void) {
    fprintf(stderr, "[exit] ExitProcess(%u) in sub_%08X, last native call %s\n", ARG(0), g_cur_func, g_cur_import);
    fflush(stderr);
    ExitProcess(ARG(0));
}

static void shim_SetUnhandledExceptionFilter(void);
static native32_shim_t g_shims[] = {
    { "ExitProcess", shim_ExitProcess },
    { "GlobalMemoryStatus", shim_GlobalMemoryStatus },
    { "waveOutOpen", shim_waveOutOpen },
    { "waveOutWrite", shim_waveOutWrite },
    { "waveOutSetVolume", shim_waveOutSetVolume },
    { "CreateWindowExA", shim_CreateWindowExA },
    { "DirectDrawCreate", shim_DirectDrawCreate },
    { "ReadFile", shim_ReadFile },
    { "ShowCursor", shim_ShowCursor },
    { "SetCursor", shim_SetCursor },
    { "CreateCursor", shim_CreateCursor },
    { "DestroyCursor", shim_DestroyCursor },
    { "GetDC", shim_GetDC },
    { "GetWindowDC", shim_GetWindowDC },
    { "ReleaseDC", shim_ReleaseDC },
    { "BeginPaint", shim_BeginPaint },
    { "EndPaint", shim_EndPaint },
    { "WindowFromDC", shim_WindowFromDC },
    { "GetSystemMetrics", shim_GetSystemMetrics },
    { "GetDeviceCaps", shim_GetDeviceCaps },
    { "SystemParametersInfoA", shim_SystemParametersInfoA },
    { "GetClientRect", shim_GetClientRect },
    { "GetWindowRect", shim_GetWindowRect },
    { "GetCursorPos", shim_GetCursorPos },
    { "GetMessagePos", shim_GetMessagePos },
    { "ScreenToClient", shim_ScreenToClient },
    { "ClientToScreen", shim_ClientToScreen },
    { "MapWindowPoints", shim_MapWindowPoints },
    { "SetCursorPos", shim_SetCursorPos },
    { "ClipCursor", shim_ClipCursor },
    { "MoveWindow", shim_MoveWindow },
    { "SetWindowPos", shim_SetWindowPos },
    { "SetWindowLongA", shim_SetWindowLongA },
    { "InvalidateRect", shim_InvalidateRect },
    { "GetUpdateRect", shim_GetUpdateRect },
    { "PeekMessageA", shim_PeekMessageA },
    { "GetMessageA", shim_GetMessageA },
    { "LoadLibraryA", shim_LoadLibraryA },
    { "FreeLibrary", shim_FreeLibrary },
    { "GetProcAddress", shim_GetProcAddress },
    { "GetModuleHandleA", shim_GetModuleHandleA },
    { "GetModuleFileNameA", shim_GetModuleFileNameA },
    { "MessageBoxA", shim_MessageBoxA },
    { "SetUnhandledExceptionFilter", shim_SetUnhandledExceptionFilter },
    { "GetLogicalDrives", shim_GetLogicalDrives },
    { "GetDriveTypeA", shim_GetDriveTypeA },
    { "GetVolumeInformationA", shim_GetVolumeInformationA },
    { "GetDiskFreeSpaceA", shim_GetDiskFreeSpaceA },
    { "CreateFileA", shim_CreateFileA },
    { "FindFirstFileA", shim_FindFirstFileA },
    { "GetFileAttributesA", shim_GetFileAttributesA },
    { "GetShortPathNameA", shim_GetShortPathNameA },
    { "SetCurrentDirectoryA", shim_SetCurrentDirectoryA },
    { "SearchPathA", shim_SearchPathA },
    { "mmioOpenA", shim_mmioOpenA },
};

/* ---- the registry --------------------------------------------------------
 * xfiles.reg beside the host; made on the first run, with what the installer
 * (SETUP.INS) writes under Software\Fox Interactive\The X-Files. */
static void reg_escape(char* out, size_t n, const char* in) {
    size_t k = 0;
    for (; *in && k + 2 < n; in++) {
        if (*in == '\\' || *in == '"') out[k++] = '\\';
        out[k++] = *in;
    }
    out[k] = 0;
}

static int registry_setup(void) {
    char file[MAX_PATH];
    _snprintf(file, sizeof file - 1, "%s\\xfiles.reg", g_host_dir);
    file[sizeof file - 1] = 0;
    if (GetFileAttributesA(file) == INVALID_FILE_ATTRIBUTES) {
        char exe[2 * MAX_PATH], path[MAX_PATH];
        _snprintf(path, sizeof path - 1, "%s\\XFiles.exe", g_game_dir);
        path[MAX_PATH - 1] = 0;
        reg_escape(exe, sizeof exe, path);
        FILE* f = fopen(file, "w");
        if (!f) { fprintf(stderr, "cannot write %s\n", file); return 0; }
        fprintf(f, "REGEDIT4\n\n[HKEY_LOCAL_MACHINE\\Software\\Fox Interactive\\The X-Files]\n"
                   "\"Exe Full Path\"=\"%s\"\n\n"
                   "[HKEY_CURRENT_USER\\Software\\Fox Interactive\\The X-Files]\n",
                exe);
        fclose(f);
        printf("  made %s\n", file);
    }
    return native32_registry(file);
}

/* ---- diagnostics ---------------------------------------------------------- */

void recomp_not_lifted(uint32_t va) {
    fprintf(stderr, "\n[not-lifted] sub_%08X  (called from 0x%08X)\n", va, g_cur_func);
    recomp_dump_trace("not-lifted");
    native32_dump_icalls(8);
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 2);
}

static const char* module_of(uint32_t va) {
    for (int i = 0; i < NMODULES; i++) {
        if (va < g_modules[i].base || !native32_in_guest(g_modules[i].base)) continue;
        if (va < g_modules[i].base + nt_of(g_modules[i].base)->OptionalHeader.SizeOfImage)
            return g_modules[i].name;
    }
    return "";
}

static char g_crash_buf[8192];
static int g_crash_len;
static void crash_emit(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnprintf(g_crash_buf + g_crash_len, sizeof g_crash_buf - 1 - g_crash_len, fmt, ap);
    va_end(ap);
    if (n > 0) g_crash_len += n;
}

/* The report and the end of the process: a fault in lifted code (the host
 * image), an execute fault anywhere, or whatever no handler took. */
static LONG crash_report(EXCEPTION_POINTERS* ep) {
    static volatile LONG once;
    EXCEPTION_RECORD* r = ep->ExceptionRecord;
    if (InterlockedExchange(&once, 1)) {
        char buf[160];
        int n = _snprintf(buf, sizeof buf, "\n[crash] SECOND fault 0x%08lX at %p while reporting; terminating\n",
                          r->ExceptionCode, r->ExceptionAddress);
        DWORD w;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), buf, n > 0 ? (DWORD)n : 0, &w, NULL);
        Sleep(15000);
        TerminateProcess(GetCurrentProcess(), 3);
    }
    crash_emit("\n=== fault 0x%08lX at 0x%p, thread %lu, t=%lu ===\n", r->ExceptionCode, r->ExceptionAddress,
               GetCurrentThreadId(), GetTickCount());
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2) {
        ULONG_PTR op = r->ExceptionInformation[0];
        uint32_t at = (uint32_t)r->ExceptionInformation[1];
        crash_emit("  %s of 0x%08X %s\n", op == 0 ? "read" : op == 1 ? "write" : "execute", at, module_of(at));
    }
    crash_emit("  in lifted sub_%08X (%s), last native call %s\n", g_cur_func, module_of(g_cur_func),
               g_cur_import);
    if (r->ExceptionCode == EXCEPTION_STACK_OVERFLOW) {
        crash_emit("  stack overflow: esp 0x%p\n", (void*)(uintptr_t)ep->ContextRecord->Esp);
    } else {
        HANDLE proc = GetCurrentProcess(), thr = GetCurrentThread();
        STACKFRAME64 sf;
        CONTEXT ctx = *ep->ContextRecord;
        memset(&sf, 0, sizeof sf);
        sf.AddrPC.Offset = ctx.Eip; sf.AddrPC.Mode = AddrModeFlat;
        sf.AddrFrame.Offset = ctx.Ebp; sf.AddrFrame.Mode = AddrModeFlat;
        sf.AddrStack.Offset = ctx.Esp; sf.AddrStack.Mode = AddrModeFlat;
        SymSetOptions(SymGetOptions() | SYMOPT_LOAD_LINES);
        SymInitialize(proc, NULL, TRUE);
        __try {
            char sym[256] = "";
            DWORD64 disp = 0;
            SYMBOL_INFO* si = (SYMBOL_INFO*)sym;
            si->SizeOfStruct = sizeof(SYMBOL_INFO);
            si->MaxNameLen = sizeof(sym) - sizeof(SYMBOL_INFO);
            if (SymFromAddr(proc, (DWORD64)(uintptr_t)r->ExceptionAddress, &disp, si))
                crash_emit("  faulting instruction in %s+0x%X\n", si->Name, (unsigned)disp);
            IMAGEHLP_LINE64 ln;
            DWORD ld = 0;
            memset(&ln, 0, sizeof ln);
            ln.SizeOfStruct = sizeof ln;
            if (SymGetLineFromAddr64(proc, (DWORD64)(uintptr_t)r->ExceptionAddress, &ld, &ln)) {
                crash_emit("  at %s:%lu\n", ln.FileName, ln.LineNumber);
                FILE* src = fopen(ln.FileName, "r");
                char line[512];
                for (DWORD k = 1; src && fgets(line, sizeof line, src); k++)
                    if (k + 2 >= ln.LineNumber && k <= ln.LineNumber + 1)
                        crash_emit("    %s%5lu: %s", k == ln.LineNumber ? ">" : " ", k, line);
                    else if (k > ln.LineNumber + 1) break;
                if (src) fclose(src);
            }
            crash_emit("  native stack:\n");
            for (int i = 0; i < 16; i++) {
                if (!StackWalk64(IMAGE_FILE_MACHINE_I386, proc, thr, &sf, &ctx, NULL,
                                 SymFunctionTableAccess64, SymGetModuleBase64, NULL) || !sf.AddrPC.Offset)
                    break;
                char sname[160] = "";
                DWORD64 sd = 0;
                SYMBOL_INFO* si2 = (SYMBOL_INFO*)sname;
                si2->SizeOfStruct = sizeof(SYMBOL_INFO);
                si2->MaxNameLen = sizeof(sname) - sizeof(SYMBOL_INFO);
                if (SymFromAddr(proc, sf.AddrPC.Offset, &sd, si2))
                    crash_emit("    %p  %s+0x%X\n", (void*)(uintptr_t)sf.AddrPC.Offset, si2->Name, (unsigned)sd);
                else
                    crash_emit("    %p\n", (void*)(uintptr_t)sf.AddrPC.Offset);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            crash_emit("  (native stack walk faulted; the rest of the report stands)\n");
        }
    }
    crash_emit("  eax=%08X ecx=%08X edx=%08X ebx=%08X esp=%08X ebp=%08X esi=%08X edi=%08X\n",
               g_eax, g_ecx, g_edx, g_ebx, g_esp, g_ebp, g_esi, g_edi);
    crash_emit("last indirect calls (newest first):\n");
    for (int i = 1; i <= 12 && i <= (int)g_icall_trace_idx; i++) {
        uint32_t k = (g_icall_trace_idx - i) & (ICALL_TRACE_SIZE - 1);
        const char* nm = native32_name(g_icall_trace[k]);
        if (!nm) nm = native32_shim_name_by_va(g_icall_trace[k]);
        crash_emit("  0x%08X  from 0x%08X  %s%s\n", g_icall_trace[k], g_icall_from[k], nm ? nm : "",
                   nm ? "" : module_of(g_icall_trace[k]));
    }
    DWORD w;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), g_crash_buf, (DWORD)g_crash_len, &w, NULL);
    char path[MAX_PATH];
    _snprintf(path, sizeof path - 1, "%s\\xfiles_crash.log", g_host_dir);
    path[sizeof path - 1] = 0;
    HANDLE f = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f != INVALID_HANDLE_VALUE) {
        WriteFile(f, g_crash_buf, (DWORD)g_crash_len, &w, NULL);
        CloseHandle(f);
    }
    recomp_trace_flush();
    TerminateProcess(GetCurrentProcess(), 3);
    return EXCEPTION_CONTINUE_SEARCH;
}

static LONG CALLBACK crash(EXCEPTION_POINTERS* ep) {
    EXCEPTION_RECORD* r = ep->ExceptionRecord;
    if ((r->ExceptionCode & 0xF0000000u) != 0xC0000000u) return EXCEPTION_CONTINUE_SEARCH;
    /* A fault inside a native DLL that is not an execute fault is first-chance:
     * leave it to the DLL's own __try; one nobody handles reaches
     * crash_unhandled. */
    if (!(r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2 &&
          r->ExceptionInformation[0] == 8)) {
        HMODULE fm = NULL;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)r->ExceptionAddress, &fm) && fm && fm != GetModuleHandleA(NULL))
            return EXCEPTION_CONTINUE_SEARCH;
    }
    return crash_report(ep);
}

static LONG WINAPI crash_unhandled(EXCEPTION_POINTERS* ep) { return crash_report(ep); }

/* The guest CRTs install their own unhandled-exception filters: a lifted
 * address native code cannot call, and it would replace the host's report. */
static void shim_SetUnhandledExceptionFilter(void) { g_eax = 0; g_esp += 4 + 4; }

/* ---- --shot S FILE: the game window, from the screen, as a .bmp ----------- */
static DWORD g_shot_s[16];
static char g_shot_file[16][MAX_PATH];
static int g_shots;

static BOOL CALLBACK find_window(HWND w, LPARAM out) {
    DWORD pid;
    GetWindowThreadProcessId(w, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(w) && !GetParent(w)) {
        RECT rc;
        GetClientRect(w, &rc);
        if (rc.right >= 320 && rc.bottom >= 200) { *(HWND*)out = w; return FALSE; }
    }
    return TRUE;
}

static HWND game_window(void) {
    if (g_game_hwnd && IsWindow(g_game_hwnd)) return g_game_hwnd;
    HWND w = NULL;
    EnumWindows(find_window, (LPARAM)&w);
    return w;
}

/* The window's client area, from the screen (the game and QuickTime both
 * draw with GDI into it): bring it to the front first. Also the mean
 * brightness, so a run's log says whether a picture was there at all. */
/* The guest's own 640x480 picture (the presenter's input). */
static int shot_frame(const char* file) {
    if (!virt() || !g_vbits) return 0;
    DWORD stride = VW * 3, size = stride * VH;
    uint8_t* out = (uint8_t*)malloc(size);
    double sum = 0;
    for (int y = 0; y < VH; y++)
        for (int x = 0; x < VW; x++) {
            uint32_t p = g_vbits[(size_t)y * VW + x];
            uint8_t* o = out + (size_t)(VH - 1 - y) * stride + x * 3;
            o[0] = (uint8_t)p, o[1] = (uint8_t)(p >> 8), o[2] = (uint8_t)(p >> 16);
            sum += o[0] + o[1] + o[2];
        }
    BITMAPINFOHEADER bh = { sizeof bh, VW, VH, 1, 24, BI_RGB };
    BITMAPFILEHEADER fh = { 0x4D42, sizeof fh + sizeof bh + size, 0, 0, sizeof fh + sizeof bh };
    FILE* f = fopen(file, "wb");
    if (f) {
        fwrite(&fh, sizeof fh, 1, f);
        fwrite(&bh, sizeof bh, 1, f);
        fwrite(out, size, 1, f);
        fclose(f);
        printf("[shot] t=%lu frame %dx%d mean %.1f -> %s\n", GetTickCount(), VW, VH, sum / (VW * VH * 3.0), file);
    }
    free(out);
    return 1;
}

static void shot_screen(const char* file);
static void shot(const char* file) {
    if (shot_frame(file)) {
        /* And what the window really shows, beside it as NAME_win.bmp. */
        char win[MAX_PATH];
        const char* dot = strrchr(file, '.');
        int n = dot ? (int)(dot - file) : (int)strlen(file);
        _snprintf(win, sizeof win - 1, "%.*s_win.bmp", n, file);
        win[sizeof win - 1] = 0;
        shot_screen(win);
        return;
    }
    shot_screen(file);
}

static void shot_screen(const char* file) {
    HWND w = game_window();
    RECT rc;
    if (!w || !GetClientRect(w, &rc) || !rc.right || !rc.bottom) { printf("[shot] no window\n"); return; }
    POINT o = { 0, 0 };
    ClientToScreen(w, &o);
    int cw = rc.right, ch = rc.bottom;
    HDC scr = GetDC(NULL), mem = CreateCompatibleDC(scr);
    BITMAPINFO bi = { { sizeof(BITMAPINFOHEADER), cw, ch, 1, 24, BI_RGB } };
    void* bits;
    HBITMAP bmp = CreateDIBSection(scr, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    SelectObject(mem, bmp);
    /* Asynchronously: a window whose thread is busy must not hang the shot. */
    SetWindowPos(w, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_ASYNCWINDOWPOS);
    SetForegroundWindow(w);
    Sleep(200);
    BitBlt(mem, 0, 0, cw, ch, scr, o.x, o.y, SRCCOPY);
    GdiFlush();
    DWORD stride = (cw * 3 + 3) & ~3u, size = stride * ch;
    double sum = 0;
    for (int y = 0; y < ch; y++)
        for (int x = 0; x < cw * 3; x++) sum += ((uint8_t*)bits)[(size_t)y * stride + x];
    BITMAPFILEHEADER fh = { 0x4D42, sizeof fh + sizeof bi.bmiHeader + size, 0, 0, sizeof fh + sizeof bi.bmiHeader };
    FILE* f = fopen(file, "wb");
    if (f) {
        fwrite(&fh, sizeof fh, 1, f);
        fwrite(&bi.bmiHeader, sizeof bi.bmiHeader, 1, f);
        fwrite(bits, size, 1, f);
        fclose(f);
        printf("[shot] t=%lu %dx%d mean %.1f -> %s\n", GetTickCount(), cw, ch, sum / ((double)cw * ch * 3), file);
    }
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(NULL, scr);
}

static DWORD WINAPI shot_thread(LPVOID unused) {
    (void)unused;
    DWORD t0 = GetTickCount();
    for (int i = 0; i < g_shots; i++) {
        DWORD at = t0 + g_shot_s[i] * 1000, now = GetTickCount();
        if (at > now) Sleep(at - now);
        shot(g_shot_file[i]);
    }
    return 0;
}

/* --key VK@S: a key press posted to the game window at S seconds.
 * --click X,Y@S: a left click at client pixel X,Y. */
static struct { WORD vk; DWORD at; int x, y; } g_keys[64];   /* vk 0: a click at x,y */
static int g_nkeys;

static DWORD WINAPI key_thread(LPVOID unused) {
    (void)unused;
    DWORD t0 = GetTickCount();
    for (int i = 0; i < g_nkeys; i++) {
        DWORD at = t0 + g_keys[i].at, now = GetTickCount();
        if (at > now) Sleep(at - now);
        HWND w = game_window();
        if (!w) { printf("[input] no window\n"); continue; }
        if (!g_keys[i].vk || g_keys[i].vk == 0xFFFF) {
            int cx = g_keys[i].x, cy = g_keys[i].y;
            if (virt()) {
                /* Frame pixels: held for the guest's GetCursorPos, and posted
                 * at the client point the presenter maps back to them. */
                RECT rc;
                GetClientRect(w, &rc);
                double k = min((double)rc.right / VW, (double)rc.bottom / VH);
                InterlockedExchange(&g_ptr_x, cx), InterlockedExchange(&g_ptr_y, cy);
                cx = (int)((rc.right - VW * k) / 2 + (g_keys[i].x + 0.5) * k);
                cy = (int)((rc.bottom - VH * k) / 2 + (g_keys[i].y + 0.5) * k);
            }
            POINT p = { cx, cy };
            ClientToScreen(w, &p);
            SetCursorPos(p.x, p.y);
            PostMessageA(w, WM_MOUSEMOVE, 0, MAKELPARAM(cx, cy));
            if (g_keys[i].vk) { printf("[move] t=%lu %d,%d\n", GetTickCount(), g_keys[i].x, g_keys[i].y); continue; }
            Sleep(100);
            PostMessageA(w, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(cx, cy));
            Sleep(150);
            PostMessageA(w, WM_LBUTTONUP, 0, MAKELPARAM(cx, cy));
            printf("[click] t=%lu %d,%d (client %d,%d)\n", GetTickCount(), g_keys[i].x, g_keys[i].y, cx, cy);
            continue;
        }
        UINT sc = MapVirtualKeyA(g_keys[i].vk, MAPVK_VK_TO_VSC);
        PostMessageA(w, WM_KEYDOWN, g_keys[i].vk, 1 | (sc << 16));
        Sleep(100);
        PostMessageA(w, WM_KEYUP, g_keys[i].vk, 1 | (sc << 16) | 0xC0000000u);
        printf("[key] t=%lu 0x%02X\n", GetTickCount(), g_keys[i].vk);
    }
    return 0;
}

static DWORD WINAPI watchdog(LPVOID unused) {
    (void)unused;
    Sleep(g_watchdog_s * 1000);
    fprintf(stderr, "\n[watchdog] %lu s: in sub_%08X (%s), last native call %s, %u indirect calls\n",
            g_watchdog_s, g_cur_func, module_of(g_cur_func), g_cur_import, g_icall_count);
    native32_dump_icalls(8);
    recomp_trace_flush();
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 4);
    return 0;
}

/* --msglog: window messages the guest's window procedures get, without the
 * noisy ones. */
static int g_msglog;
static void msglog_in(uint32_t* a) {
    uint32_t m = a[1];
    if (m == WM_TIMER || m == WM_SETCURSOR || m == WM_NCHITTEST || m == WM_MOUSEMOVE || m == WM_PAINT ||
        m == WM_NCMOUSEMOVE || m == WM_GETICON || m == 0x0119 /* WM_GESTURE */) return;
    printf("[msg] t=%lu hwnd=%08X msg=%04X w=%08X l=%08X\n", GetTickCount(), a[0], m, a[2], a[3]);
}

recomp_func_t recomp_lookup_manual(uint32_t va) {
    (void)va;
    return NULL;
}

#define GAME_STACK (64u << 20)          /* the game thread's stack reserve */
static const char* g_run_rebased;
static int g_run;
static int g_color_bpp;                 /* --bpp 16|8: run under Windows' colour layer */
static DWORD WINAPI game_thread(LPVOID unused);

int main(int argc, char** argv) {
    const char* game = "game";
    const char* dvd = "..\\dvd";
    char rebased[MAX_PATH] = "work\\rebased";
    int run = 0;
    setvbuf(stderr, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);
    fprintf(stderr, "[host] pid %lu%s%s t=%lu\n", GetCurrentProcessId(),
            getenv("PCRECOMP_COLOR_CHILD") ? " color-child" : "", getenv("NATIVE32_HELD") ? " held" : "", GetTickCount());
    present_load_settings();   /* xfiles.ini beside the program; the command line wins */
    for (int i = 1; i < argc; i++) {
        int n = recomp_trace_arg(argc, argv, i);
        if (n) { i += n - 1; continue; }
        if (present_arg(argc, argv, &i)) continue;   /* --fullscreen, --windowed, --scale NAME, ... */
        if (!strcmp(argv[i], "--run")) run = 1;
        else if (!strcmp(argv[i], "--game") && i + 1 < argc) game = argv[++i];
        else if (!strcmp(argv[i], "--dvd") && i + 1 < argc) dvd = argv[++i];
        else if (!strcmp(argv[i], "--rebased") && i + 1 < argc) strcpy_s(rebased, sizeof rebased, argv[++i]);
        else if (!strcmp(argv[i], "--watchdog") && i + 1 < argc) g_watchdog_s = strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--bpp") && i + 1 < argc) g_color_bpp = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--msglog")) g_msglog = 1;
        else if (!strcmp(argv[i], "--filelog")) g_filelog = 1;
        else if (!strcmp(argv[i], "--classic")) g_classic = 1;
        else if (!strcmp(argv[i], "--wndlog")) g_wndlog = 1;
        else if (!strcmp(argv[i], "--dsound")) g_dsound = 1;
        else if (!strcmp(argv[i], "--readlog")) g_readlog = 1;
        else if (!strcmp(argv[i], "--cursorlog")) g_cursorlog = 1;
        else if (!strcmp(argv[i], "--volume") && i + 1 < argc) g_volume = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--wavdump") && i + 1 < argc) {
            GetFullPathNameA(argv[++i], MAX_PATH, g_wavdump, NULL);
            CreateDirectoryA(g_wavdump, NULL);
        }
        else if (!strcmp(argv[i], "--shot") && i + 2 < argc && g_shots < 16) {
            g_shot_s[g_shots] = strtoul(argv[++i], NULL, 0);
            GetFullPathNameA(argv[++i], MAX_PATH, g_shot_file[g_shots++], NULL);
        }
        else if (!strcmp(argv[i], "--key") && i + 1 < argc && g_nkeys < 64) {
            char* at = strchr(argv[++i], '@');
            if (!at) { fprintf(stderr, "--key wants VK@seconds\n"); return 1; }
            g_keys[g_nkeys].vk = (WORD)strtoul(argv[i], NULL, 0);
            g_keys[g_nkeys++].at = (DWORD)(atof(at + 1) * 1000);
        }
        else if ((!strcmp(argv[i], "--click") || !strcmp(argv[i], "--move")) && i + 1 < argc && g_nkeys < 64) {
            int x, y; double at;
            WORD vk = argv[i][2] == 'm' ? 0xFFFF : 0;
            if (sscanf(argv[++i], "%d,%d@%lf", &x, &y, &at) != 3) { fprintf(stderr, "--click/--move want X,Y@seconds\n"); return 1; }
            g_keys[g_nkeys].vk = vk, g_keys[g_nkeys].x = x, g_keys[g_nkeys].y = y;
            g_keys[g_nkeys++].at = (DWORD)(at * 1000);
        }
        else if (!strcmp(argv[i], "--native-trace")) native32_trace_native = 1;
        else if (!strcmp(argv[i], "--callbacks")) native32_trace_callbacks = 1;
        else {
            printf("usage: xfiles [--run] [--classic] [--fullscreen|--windowed] [--game game] [--dvd ..\\dvd] [--rebased work\\rebased] [--watchdog S]\n"
                   "              [--shot S FILE.bmp] [--key VK@S] [--click X,Y@S] [--bpp 16|8] [--volume PERCENT] [--dsound]\n"
                   "              [--msglog] [--filelog] [--wndlog] [--wavdump DIR] [--native-trace] [--callbacks]\n");
            recomp_trace_help();
            return argv[i][1] == 'h' || argv[i][2] == 'h' ? 0 : 1;
        }
    }
    if (g_volume < 0) {   /* xfiles.ini [sound] volume, written there so it can be found */
        g_volume = present_ini_int("sound", "volume", -1);
        if (g_volume < 0) present_ini_set_int("sound", "volume", g_volume = 50);
    }
    if (g_volume > 100) g_volume = 100;
    GetFullPathNameA(game, MAX_PATH, g_game_dir, NULL);
    GetModuleFileNameA(NULL, g_host_dir, MAX_PATH);
    { char* s = strrchr(g_host_dir, '\\'); if (s) *s = 0; }
    {   /* Started from Explorer or a console: the log goes to xfiles.log
         * beside the program, so a run that went wrong leaves its story. */
        DWORD t = GetFileType(GetStdHandle(STD_ERROR_HANDLE));
        if (t != FILE_TYPE_DISK && t != FILE_TYPE_PIPE) {
            char log[MAX_PATH];
            _snprintf(log, sizeof log - 1, "%s\\xfiles.log", g_host_dir);
            log[sizeof log - 1] = 0;
            if (freopen(log, "w", stderr)) {
                setvbuf(stderr, NULL, _IONBF, 0);
                _dup2(_fileno(stderr), _fileno(stdout));
                setvbuf(stdout, NULL, _IONBF, 0);
            }
        }
    }
    /* A window whose thread is busy for 5 s (QuickTime starting a movie)
     * is not swapped for a frozen "Not responding" copy. */
    DisableProcessWindowsGhosting();
    _snprintf(g_guest_cmdline, sizeof g_guest_cmdline - 1, "\"%s\\XFILES.EXE\"", g_game_dir);
    cd_setup(dvd);

    if (run && g_color_bpp) {
        int rc = native32_require_color_depth(g_color_bpp);
        if (rc >= 0) return rc;
    }
    {
        /* Again with the game's spans reserved before the loader runs, so
         * the main thread's stack is not placed over 0x00400000. */
        char layer[64];
        if (GetEnvironmentVariableA("PCRECOMP_COLOR_CHILD", layer, sizeof layer))
            SetEnvironmentVariableA("__COMPAT_LAYER", layer);
        char exe[MAX_PATH];
        _snprintf(exe, sizeof exe - 1, "%s\\%s", rebased, g_modules[0].name);
        /* One span per module: the loader takes over a held span whole. */
        for (int i = 1; i < NMODULES; i++)
            native32_hold_range(g_modules[i].base, i == 1 ? 0x00550000u : 0x00020000u);
        if (!native32_hold_image(exe, g_modules[0].base))
            fprintf(stderr, "warning: could not reserve the game's address range; running without\n");
    }
    g_run_rebased = rebased;
    g_run = run;
    HANDLE t = CreateThread(NULL, GAME_STACK, game_thread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!t) { fprintf(stderr, "cannot start the game thread (%lu)\n", GetLastError()); return 1; }
    WaitForSingleObject(t, INFINITE);
    DWORD code = 1;
    GetExitCodeThread(t, &code);
    fprintf(stderr, "[host] pid %lu: the game thread ended, %lu\n", GetCurrentProcessId(), code);
    return (int)code;
}

static DWORD WINAPI game_thread(LPVOID unused) {
    (void)unused;
    const char* rebased = g_run_rebased;
    int run = g_run;
    if (virt()) present_dpi_aware();
    native32_init();
    if (g_msglog) native32_cb_in = msglog_in;
    native32_set_command_line(g_guest_cmdline);
    if (!registry_setup()) { fprintf(stderr, "no registry file\n"); return 1; }
    AddVectoredExceptionHandler(0, crash);
    SetUnhandledExceptionFilter(crash_unhandled);
    printf("The X-Files Game recomp host\n  lifted functions in dispatch: %u\n", recomp_dispatch_count);

    for (int i = 0; i < NMODULES; i++) {
        char path[MAX_PATH];
        module_t* m = &g_modules[i];
        _snprintf(path, sizeof path - 1, "%s\\%s", rebased, m->name);
        uint32_t span = native32_map(path, m->base);
        if (!span) { fprintf(stderr, "cannot map %s at 0x%08X\n", path, m->base); return 1; }
        printf("  mapped %-14s 0x%08X-0x%08X\n", m->name, m->base, m->base + span);
    }
    int missing = 0;
    for (int i = 0; i < NMODULES; i++)
        missing += native32_bind(g_modules[i].base, g_shims, (int)(sizeof g_shims / sizeof g_shims[0]));
    if (missing) fprintf(stderr, "warning: %d imports unresolved\n", missing);

    uint32_t entry = g_exe->base + nt_of(g_exe->base)->OptionalHeader.AddressOfEntryPoint;
    if (!run) {
        printf("\n(dry run: mapped and bound; --run enters 0x%08X)\n", entry);
        return 0;
    }
    if (!SetCurrentDirectoryA(g_game_dir)) { fprintf(stderr, "cannot enter %s\n", g_game_dir); return 1; }
    if (g_watchdog_s) CloseHandle(CreateThread(NULL, 0, watchdog, NULL, 0, NULL));
    if (g_shots) CloseHandle(CreateThread(NULL, 0, shot_thread, NULL, 0, NULL));
    if (g_nkeys) CloseHandle(CreateThread(NULL, 0, key_thread, NULL, 0, NULL));
    if (g_cursorlog) CloseHandle(CreateThread(NULL, 0, cursor_watch, NULL, 0, NULL));
    if (!attach(g_exe)) return 1;
    printf("  entering 0x%08X\n\n", entry);
    native32_call_guest(entry, 0, NULL);
    printf("\nentry returned eax=%08X\n", g_eax);
    return (DWORD)g_eax;
}
