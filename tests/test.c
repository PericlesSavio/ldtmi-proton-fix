/* Drives AVProVideoWinRT.dll as the game does and checks pictures, times, tracks and errors. */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <stdint.h>
#include <stdio.h>
typedef void P;
#define FN(r, n, ...) static r (*n)(__VA_ARGS__)
FN(P *, CreatePlayer, void); FN(void, DestroyPlayer, P *); FN(int, OpenMedia, P *, const wchar_t *, const wchar_t *, int, int, int);
FN(void, CloseMedia, P *); FN(void, Play_, P *); FN(void, Pause_, P *); FN(void, Update_, P *); FN(double, GetDuration, P *);
FN(double, GetCurrentPosition, P *); FN(int, GetPlaybackState, P *); FN(int, GetLastErrorCode, P *);
FN(int, GetLatestFrame, P *, void **, void **, uint64_t *, int *, int *); FN(int, GetTrackCount, P *, int);
FN(int, GetTrackInfo, P *, int, int, int *, int *, wchar_t *, int, wchar_t *, int); FN(int, SetActiveTrack, P *, int, int);
FN(void, SetLooping, P *, int); FN(void, SetPlaybackRate, P *, float); FN(void, SetAudioVolume, P *, float);
FN(int, IsChangedTracks, P *, int); FN(void *, GetRenderEventFunc, void);
#pragma pack(push, 1)
typedef struct { const wchar_t *u, *t; const void *k; int n; } Auth; typedef struct { double t; int m; } SeekP;
#pragma pack(pop)
FN(void, SetNextAuthData, P *, const Auth *); FN(void, Seek_, P *, const SeekP *);
static ID3D11Device *dev; static ID3D11DeviceContext *ctx; static void (__stdcall *render)(int);
static ID3D11Device *__stdcall get_device(void) { return dev; }
static struct { void *f; } d3d = {get_device};
static void *__stdcall split(unsigned long long h, unsigned long long l) { (void)h, (void)l; return &d3d; }
static int bad;
static void check(int ok, const char *what) { printf("%s %s\n", ok ? "ok  " : "FAIL", what); fflush(stdout); bad += !ok; }
static void run(P *p, double sec) {
    DWORD end = GetTickCount() + (DWORD)(sec * 1000);
    while ((int)(end - GetTickCount()) > 0) { Update_(p); render(1); Sleep(5); }
}
static int settle(P *p) {   /* waits for the end of opening or seeking */
    for (int i = 0; i < 1000; i++) {
        run(p, 0.005);
        if (GetLastErrorCode(p)) return 0;
        int s = GetPlaybackState(p);
        if (!(s & 32) && (s & 7) >= 3) { run(p, 0.02); return 1; }
    }
    return 0;
}
static char colour(P *p) {
    void *l, *r; uint64_t st; int w, h;
    if (!GetLatestFrame(p, &l, &r, &st, &w, &h) || w != 1280 || h != 720) return '-';
    ID3D11Resource *res; ID3D11ShaderResourceView_GetResource((ID3D11ShaderResourceView *)l, &res);
    D3D11_TEXTURE2D_DESC d; ID3D11Texture2D_GetDesc((ID3D11Texture2D *)res, &d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *t; ID3D11Device_CreateTexture2D(dev, &d, NULL, &t);
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)t, res);
    D3D11_MAPPED_SUBRESOURCE m; ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)t, 0, D3D11_MAP_READ, 0, &m);
    uint8_t *c = (uint8_t *)m.pData + 360 * m.RowPitch + 640 * 4; int b = c[0], g = c[1], rr = c[2], a = c[3];
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)t, 0); ID3D11Texture2D_Release(t); ID3D11Resource_Release(res);
    if (a != 255) return 'a';
    return rr > 240 && g < 15 && b < 15 ? 'r' : g > 240 && rr < 15 && b < 15 ? 'g' : b > 240 && rr < 15 && g < 15 ? 'b' : '?';
}
int wmain(int c, wchar_t **v) {
    if (c < 3) return 2;
    if (FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &dev, NULL, &ctx))) return 3;
    HMODULE m = LoadLibraryW(v[1]);
    if (!m) { printf("load error %lu\n", GetLastError()); return 4; }
#define G(n) *(void **)&n = (void *)GetProcAddress(m, #n)
    G(CreatePlayer); G(DestroyPlayer); G(OpenMedia); G(CloseMedia); G(GetDuration); G(GetCurrentPosition); G(GetPlaybackState);
    G(GetLastErrorCode); G(GetLatestFrame); G(GetTrackCount); G(GetTrackInfo); G(SetActiveTrack); G(SetLooping); G(SetPlaybackRate);
    G(SetAudioVolume); G(IsChangedTracks); G(GetRenderEventFunc); G(SetNextAuthData);
    *(void **)&Play_ = (void *)GetProcAddress(m, "Play"); *(void **)&Pause_ = (void *)GetProcAddress(m, "Pause");
    *(void **)&Update_ = (void *)GetProcAddress(m, "Update"); *(void **)&Seek_ = (void *)GetProcAddress(m, "Seek");
    void *ifs[4] = {NULL, NULL, split, NULL};
    ((void (__stdcall *)(void *))(void *)GetProcAddress(m, "UnityPluginLoad"))(ifs);
    *(void **)&render = GetRenderEventFunc();

    CloseMedia(NULL);
    P *p = CreatePlayer();
    SetAudioVolume(p, 0);
    Auth good = {NULL, NULL, "ldtmi-proton-tst", 16}, wrong = {NULL, NULL, "0123456789abcdef", 16};
    SetNextAuthData(p, &good);
    check(OpenMedia(p, v[2], NULL, 0, 0, 0), "open");
    check(settle(p), "becomes ready");
    double d = GetDuration(p); printf("     duration %.3f\n", d);
    check(d > 5.9 && d < 6.2, "duration");
    check(GetPlaybackState(p) == 4 && GetCurrentPosition(p) == 0, "opens paused at 0");
    check(colour(p) == 'r', "first picture while paused");
    int uid = -1, act = -1; wchar_t n[128], l[16];
    check(GetTrackCount(p, 0) == 1 && GetTrackCount(p, 1) == 2 && GetTrackCount(p, 2) == 0, "track counts");
    check(GetTrackInfo(p, 1, 1, &uid, &act, n, 128, l, 16) && uid == 1 && !act && !wcscmp(n, L"second") && !wcscmp(l, L"zh"), "track names");
    Play_(p); run(p, 1.0);
    double t = GetCurrentPosition(p); printf("     position after 1 s: %.3f\n", t);
    check(t > 0.85 && t < 1.15 && GetPlaybackState(p) == 3, "plays in real time");
    run(p, 1.5); check(colour(p) == 'g', "picture follows the time");
    SeekP s = {4.5, 1}; Seek_(p, &s); check(GetPlaybackState(p) & 32, "seeking state");
    check(settle(p) && colour(p) == 'b', "seek forward"); t = GetCurrentPosition(p); printf("     position %.3f\n", t);
    check(t >= 4.5 && t < 4.7, "position after seek");
    check(SetActiveTrack(p, 1, 1) && settle(p) && GetCurrentPosition(p) < 5.2 && colour(p) == 'b', "audio track change");
    GetTrackInfo(p, 1, 1, &uid, &act, n, 128, l, 16); check(act, "second track active");
    s.t = 3.9; Pause_(p); Seek_(p, &s); check(settle(p) && colour(p) == 'g', "seek backward while paused");
    run(p, 0.3); check(GetCurrentPosition(p) == 3.9 && GetPlaybackState(p) == 4, "stays paused");
    s.t = 0; Seek_(p, &s); SetPlaybackRate(p, 2); settle(p); Play_(p); run(p, 1.5);
    t = GetCurrentPosition(p); printf("     position after 1.5 s at 2x: %.3f\n", t);
    check(t > 2.7 && t < 3.3 && colour(p) == 'g', "double speed"); SetPlaybackRate(p, 1);
    s.t = 5.5; Seek_(p, &s); settle(p); run(p, 1.0);
    check(GetPlaybackState(p) == 4 && GetCurrentPosition(p) >= GetDuration(p), "finishes at the end");
    SetLooping(p, 1); Play_(p); s.t = 5.7; Seek_(p, &s); settle(p); run(p, 1.2);
    t = GetCurrentPosition(p); printf("     position after loop: %.3f\n", t);
    check(t > 0.3 && t < 1.3 && GetPlaybackState(p) == 3 && colour(p) == 'r', "loops");
    SetNextAuthData(p, &wrong); OpenMedia(p, v[2], NULL, 0, 0, 0);
    int ready = settle(p); check(!ready || colour(p) == '-' || colour(p) == '?', "wrong key shows nothing"); printf("     error code %d\n", GetLastErrorCode(p));
    OpenMedia(p, L"Z:\\nothing\\master.m3u8", NULL, 0, 0, 0); settle(p); check(GetLastErrorCode(p) == 100, "missing file");
    SetNextAuthData(p, &good);
    for (int i = 0; i < 40; i++) { OpenMedia(p, v[2], NULL, 0, 0, 0); Play_(p); run(p, i % 5 * 0.03); if (i % 3 == 0) Seek_(p, &s); }
    check(settle(p), "survives quick changes");
    DestroyPlayer(p); for (int i = 0; i < 200; i++) render(2);
    Sleep(500);
    printf(bad ? "%d FAILED\n" : "all passed\n", bad);
    return bad != 0;
}
