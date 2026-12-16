/*
 * audio_meter: does a process actually make sound? Prints the default output
 * device, its mix format, and once per interval the peak level of every audio
 * session on it (WASAPI IAudioMeterInformation) with the owning process.
 * What reaches the speakers/headphones, measured where Windows mixes it --
 * no guessing from inside the game.
 *
 *   audio_meter [seconds=30] [interval_ms=500]
 * Build: tools\cl32.bat tools\audio_meter.c /Fe:tools\audio_meter.exe ole32.lib
 */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>

/* The C headers declare these IIDs without defining them. */
static const GUID MY_IID_IAudioSessionManager2 = {0x77AA99A0,0x1BD6,0x484F,{0x8B,0xC7,0x2C,0x65,0x4C,0x9A,0x9B,0x6F}};
static const GUID MY_IID_IAudioSessionControl2 = {0xBFB7FF88,0x7239,0x4FC9,{0x8F,0xA2,0x07,0xC9,0x50,0xBE,0x9C,0x6D}};
static const GUID MY_IID_IAudioEndpointVolume   = {0x5CDF2C82,0x841E,0x4546,{0x97,0x22,0x0C,0xF7,0x40,0x78,0x22,0x9A}};
static const GUID MY_IID_IAudioMeterInformation = {0xC02216F6,0x8C67,0x4B5B,{0x9D,0x00,0xD0,0x08,0xE7,0x3E,0x00,0x64}};
static const GUID MY_IID_ISimpleAudioVolume     = {0x87CE5498,0x68D6,0x44E5,{0x92,0x15,0x6D,0xA4,0x7E,0xF8,0x83,0xD8}};
static const GUID MY_IID_IMMDeviceEnumerator    = {0xA95664D2,0x9614,0x4F35,{0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6}};
static const GUID MY_CLSID_MMDeviceEnumerator   = {0xBCDE0395,0xE52F,0x467C,{0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E}};

static void proc_name(DWORD pid, char* out, int n) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    DWORD len = (DWORD)n;
    out[0] = 0;
    if (h) { QueryFullProcessImageNameA(h, 0, out, &len); CloseHandle(h); }
    char* b = strrchr(out, '\\');
    if (b) memmove(out, b + 1, strlen(b));
    if (!out[0]) snprintf(out, n, pid ? "pid %lu" : "system", pid);
}

int main(int argc, char** argv) {
    int secs = argc > 1 ? atoi(argv[1]) : 30, ms = argc > 2 ? atoi(argv[2]) : 500;
    setvbuf(stdout, NULL, _IONBF, 0);
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* en = NULL;
    IMMDevice* dev = NULL;
    if (FAILED(CoCreateInstance(&MY_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &MY_IID_IMMDeviceEnumerator, (void**)&en)) ||
        FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev))) {
        printf("no default render device\n");
        return 1;
    }
    IPropertyStore* ps = NULL;
    if (SUCCEEDED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &ps))) {
        PROPVARIANT v; PropVariantInit(&v);
        if (SUCCEEDED(IPropertyStore_GetValue(ps, &PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR)
            printf("default output: %ls\n", v.pwszVal);
        PropVariantClear(&v);
        IPropertyStore_Release(ps);
    }
    IAudioEndpointVolume* ev = NULL;
    if (SUCCEEDED(IMMDevice_Activate(dev, &MY_IID_IAudioEndpointVolume, CLSCTX_ALL, NULL, (void**)&ev))) {
        float lvl = 0; BOOL mute = 0;
        IAudioEndpointVolume_GetMasterVolumeLevelScalar(ev, &lvl);
        IAudioEndpointVolume_GetMute(ev, &mute);
        printf("endpoint volume %.0f%%%s\n", lvl * 100, mute ? " MUTED" : "");
    }
    IAudioSessionManager2* mgr = NULL;
    if (FAILED(IMMDevice_Activate(dev, &MY_IID_IAudioSessionManager2, CLSCTX_ALL, NULL, (void**)&mgr))) {
        printf("no session manager\n");
        return 1;
    }
    for (int t = 0; t * ms < secs * 1000; t++) {
        IAudioSessionEnumerator* se = NULL;
        int n = 0;
        IAudioSessionManager2_GetSessionEnumerator(mgr, &se);
        if (se) IAudioSessionEnumerator_GetCount(se, &n);
        printf("t=%5.1fs", t * ms / 1000.0);
        for (int i = 0; i < n; i++) {
            IAudioSessionControl* c = NULL;
            IAudioSessionControl2* c2 = NULL;
            IAudioMeterInformation* m = NULL;
            ISimpleAudioVolume* sv = NULL;
            if (FAILED(IAudioSessionEnumerator_GetSession(se, i, &c))) continue;
            IAudioSessionControl_QueryInterface(c, &MY_IID_IAudioSessionControl2, (void**)&c2);
            IAudioSessionControl_QueryInterface(c, &MY_IID_IAudioMeterInformation, (void**)&m);
            IAudioSessionControl_QueryInterface(c, &MY_IID_ISimpleAudioVolume, (void**)&sv);
            DWORD pid = 0; AudioSessionState st = 0; float peak = 0, vol = 1; BOOL mute = 0;
            if (c2) IAudioSessionControl2_GetProcessId(c2, &pid);
            IAudioSessionControl_GetState(c, &st);
            if (m) IAudioMeterInformation_GetPeakValue(m, &peak);
            if (sv) { ISimpleAudioVolume_GetMasterVolume(sv, &vol); ISimpleAudioVolume_GetMute(sv, &mute); }
            if (st == AudioSessionStateActive || peak > 0) {
                char nm[MAX_PATH];
                proc_name(pid, nm, sizeof nm);
                printf("  | %s peak=%.3f vol=%.0f%%%s", nm, peak, vol * 100, mute ? " MUTED" : "");
            }
            if (sv) ISimpleAudioVolume_Release(sv);
            if (m) IAudioMeterInformation_Release(m);
            if (c2) IAudioSessionControl2_Release(c2);
            IAudioSessionControl_Release(c);
        }
        printf("\n");
        if (se) IAudioSessionEnumerator_Release(se);
        Sleep(ms);
    }
    return 0;
}
