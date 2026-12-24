/* Opens several media at once and swaps between them, as the game does when it shows a choice. */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <stdint.h>
#include <stdio.h>
typedef void P;
static ID3D11Device *dev; static ID3D11DeviceContext *ctx;
static ID3D11Device *__stdcall gd(void) { return dev; }
static struct { void *f; } d3d = {gd};
static void *__stdcall split(unsigned long long h, unsigned long long l) { (void)h, (void)l; return &d3d; }
#pragma pack(push, 1)
typedef struct { const wchar_t *u, *t; const void *k; int n; } Auth;
typedef struct { double t; int m; } SeekP;
#pragma pack(pop)
int wmain(int c, wchar_t **v) {
    (void)c;
    if (FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &dev, NULL, &ctx))) return 3;
    HMODULE m = LoadLibraryW(v[1]);
    void *ifs[4] = {NULL, NULL, split, NULL};
    ((void (__stdcall *)(void *))(void *)GetProcAddress(m, "UnityPluginLoad"))(ifs);
    P *(*create)(void) = (void *)GetProcAddress(m, "CreatePlayer"); void (*destroy)(P *) = (void *)GetProcAddress(m, "DestroyPlayer");
    int (*open)(P *, const wchar_t *, const wchar_t *, int, int, int) = (void *)GetProcAddress(m, "OpenMedia");
    void (*play)(P *) = (void *)GetProcAddress(m, "Play"); void (*pause)(P *) = (void *)GetProcAddress(m, "Pause");
    void (*update)(P *) = (void *)GetProcAddress(m, "Update"); void (*seek)(P *, const SeekP *) = (void *)GetProcAddress(m, "Seek");
    void (*auth)(P *, const Auth *) = (void *)GetProcAddress(m, "SetNextAuthData"); int (*state)(P *) = (void *)GetProcAddress(m, "GetPlaybackState");
    void (*vol)(P *, float) = (void *)GetProcAddress(m, "SetAudioVolume"); int (*err)(P *) = (void *)GetProcAddress(m, "GetLastErrorCode");
    void (__stdcall *render)(int) = ((void *(*)(void))(void *)GetProcAddress(m, "GetRenderEventFunc"))();
    Auth a = {NULL, NULL, "ldtmi-proton-tst", 16}; SeekP z = {0, 1};
    P *p[5]; for (int i = 0; i < 5; i++) { p[i] = create(); auth(p[i], &a); vol(p[i], 0); }
    int errors = 0;
    for (int round = 0; round < 60; round++) {
        for (int i = 0; i < 5; i++) { open(p[i], v[2], NULL, 0, 0, 0); if (i == round % 5) play(p[i]); }
        for (int t = 0; t < 45; t++) { for (int i = 0; i < 5; i++) update(p[i]); render(1); Sleep(8); if (t == 25) { seek(p[0], &z); pause(p[1]); play(p[2]); } }
        for (int i = 0; i < 5; i++) errors += err(p[i]) != 0;
        if (round % 7 == 6) { destroy(p[4]); p[4] = create(); auth(p[4], &a); vol(p[4], 0); }
        if (round % 15 == 0) { printf("round %d: state %d, errors %d\n", round, state(p[0]), errors); fflush(stdout); }
    }
    printf(errors ? "%d FAILED\n" : "all passed\n", errors);
    return errors != 0;
}
