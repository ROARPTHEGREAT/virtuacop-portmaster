/*
 * test_dsound.c - Live 32-bit stress test for our custom dsound.dll.
 * Exercises Primary buffer, 8-bit & 16-bit mono/stereo secondary buffers,
 * rapid 40x DuplicateSoundBuffer + SetFrequency + SetPan + SetVolume + Play
 * + Release (simulating intense Virtua Cop 2 / House of the Dead multi-shots),
 * and streaming Lock wraparound + GetCurrentPosition cursor advancement.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdint.h>
#include <math.h>

typedef HRESULT (WINAPI *fn_DirectSoundCreate)(const GUID *, void **, void *);

typedef struct {
    DWORD dwSize, dwFlags, dwBufferBytes, dwReserved;
    LPWAVEFORMATEX lpwfxFormat;
    GUID guid3DAlgorithm;
} MY_DSBUFFERDESC;

typedef struct IDSVtbl {
    HRESULT (WINAPI *QueryInterface)(void *, const GUID *, void **);
    ULONG   (WINAPI *AddRef)(void *);
    ULONG   (WINAPI *Release)(void *);
    HRESULT (WINAPI *CreateSoundBuffer)(void *, const MY_DSBUFFERDESC *, void **, void *);
    HRESULT (WINAPI *GetCaps)(void *, void *);
    HRESULT (WINAPI *DuplicateSoundBuffer)(void *, void *, void **);
    HRESULT (WINAPI *SetCooperativeLevel)(void *, HWND, DWORD);
    HRESULT (WINAPI *Compact)(void *);
    HRESULT (WINAPI *GetSpeakerConfig)(void *, LPDWORD);
    HRESULT (WINAPI *SetSpeakerConfig)(void *, DWORD);
    HRESULT (WINAPI *Initialize)(void *, const GUID *);
} IDSVtbl;

typedef struct IDSBVtbl {
    HRESULT (WINAPI *QueryInterface)(void *, const GUID *, void **);
    ULONG   (WINAPI *AddRef)(void *);
    ULONG   (WINAPI *Release)(void *);
    HRESULT (WINAPI *GetCaps)(void *, void *);
    HRESULT (WINAPI *GetCurrentPosition)(void *, LPDWORD, LPDWORD);
    HRESULT (WINAPI *GetFormat)(void *, LPWAVEFORMATEX, DWORD, LPDWORD);
    HRESULT (WINAPI *GetVolume)(void *, LPLONG);
    HRESULT (WINAPI *GetPan)(void *, LPLONG);
    HRESULT (WINAPI *GetFrequency)(void *, LPDWORD);
    HRESULT (WINAPI *GetStatus)(void *, LPDWORD);
    HRESULT (WINAPI *Initialize)(void *, void *, const MY_DSBUFFERDESC *);
    HRESULT (WINAPI *Lock)(void *, DWORD, DWORD, LPVOID *, LPDWORD, LPVOID *, LPDWORD, DWORD);
    HRESULT (WINAPI *Play)(void *, DWORD, DWORD, DWORD);
    HRESULT (WINAPI *SetCurrentPosition)(void *, DWORD);
    HRESULT (WINAPI *SetFormat)(void *, const WAVEFORMATEX *);
    HRESULT (WINAPI *SetVolume)(void *, LONG);
    HRESULT (WINAPI *SetPan)(void *, LONG);
    HRESULT (WINAPI *SetFrequency)(void *, DWORD);
    HRESULT (WINAPI *Stop)(void *);
    HRESULT (WINAPI *Unlock)(void *, LPVOID, DWORD, LPVOID, DWORD);
    HRESULT (WINAPI *Restore)(void *);
} IDSBVtbl;

typedef struct { IDSVtbl *v; } IDS;
typedef struct { IDSBVtbl *v; } IDSB;

int main(void) {
    HMODULE h = LoadLibraryA(".\\dsound.dll");
    if (!h) { printf("FAIL: LoadLibrary dsound.dll err=%lu\n", GetLastError()); return 1; }
    fn_DirectSoundCreate pCreate = (fn_DirectSoundCreate)GetProcAddress(h, "DirectSoundCreate");
    if (!pCreate) { printf("FAIL: DirectSoundCreate missing\n"); return 2; }

    IDS *ds = NULL;
    if (pCreate(NULL, (void **)&ds, NULL) != 0 || !ds) { printf("FAIL: DirectSoundCreate\n"); return 3; }
    ds->v->SetCooperativeLevel(ds, GetDesktopWindow(), 1);

    /* Primary buffer */
    MY_DSBUFFERDESC pdesc = { sizeof(MY_DSBUFFERDESC), 1 /* PRIMARY */, 0, 0, NULL, {0} };
    IDSB *prim = NULL;
    if (ds->v->CreateSoundBuffer(ds, &pdesc, (void **)&prim, NULL) != 0) { printf("FAIL: primary\n"); return 4; }
    prim->v->Play(prim, 0, 0, 1);

    /* 16-bit 22050 Hz mono gunshot-like buffer (0.2s = 4410 frames) */
    WAVEFORMATEX wfx = { WAVE_FORMAT_PCM, 1, 22050, 44100, 2, 16, 0 };
    MY_DSBUFFERDESC sdesc = { sizeof(MY_DSBUFFERDESC), 0xEA, 4410 * 2, 0, &wfx, {0} };
    IDSB *shot = NULL;
    if (ds->v->CreateSoundBuffer(ds, &sdesc, (void **)&shot, NULL) != 0) { printf("FAIL: sec\n"); return 5; }
    void *p1 = NULL, *p2 = NULL;
    DWORD b1 = 0, b2 = 0;
    if (shot->v->Lock(shot, 0, 4410 * 2, &p1, &b1, &p2, &b2, 0) != 0 || b1 != 4410 * 2) {
        printf("FAIL: Lock\n"); return 6;
    }
    int16_t *pcm = (int16_t *)p1;
    for (int i = 0; i < 4410; i++) pcm[i] = (int16_t)(sin((double)i * 0.15) * 4000.0);
    shot->v->Unlock(shot, p1, b1, p2, b2);

    /* Test wraparound Lock */
    if (shot->v->Lock(shot, 4000 * 2, 1000 * 2, &p1, &b1, &p2, &b2, 0) != 0 || b1 != 410 * 2 || b2 != 590 * 2 || !p2) {
        printf("FAIL: wraparound Lock b1=%lu b2=%lu\n", b1, b2); return 7;
    }
    shot->v->Unlock(shot, p1, b1, p2, b2);

    /* Stress test: 40 rapid DuplicateSoundBuffer + Play + SetFrequency + SetPan + SetVolume */
    DWORD t0 = GetTickCount();
    IDSB *dups[40];
    for (int i = 0; i < 40; i++) {
        if (ds->v->DuplicateSoundBuffer(ds, shot, (void **)&dups[i]) != 0) {
            printf("FAIL: dup %d\n", i); return 8;
        }
        dups[i]->v->SetFrequency(dups[i], 20000 + i * 200);
        dups[i]->v->SetVolume(dups[i], -600);
        dups[i]->v->SetPan(dups[i], (i - 20) * 200);
        dups[i]->v->Play(dups[i], 0, 0, 0);
    }
    DWORD elapsed_dup = GetTickCount() - t0;
    printf("40x Duplicate+Play completed in %lu ms\n", elapsed_dup);
    if (elapsed_dup > 50) { printf("FAIL: main thread blocked >50ms\n"); return 9; }

    /* Verify playback cursor advances (allow up to 250ms for cold waveOutOpen) */
    DWORD pcur = 0, wcur = 0, st = 0;
    for (int i = 0; i < 15; i++) {
        Sleep(20);
        dups[0]->v->GetCurrentPosition(dups[0], &pcur, &wcur);
        dups[0]->v->GetStatus(dups[0], &st);
        if (pcur > 0 || st == 0) break;
    }
    printf("After active mix: play_cursor=%lu write_cursor=%lu status=0x%lx\n", pcur, wcur, st);
    if (pcur == 0 && st == 1) { printf("FAIL: cursor did not advance\n"); return 10; }

    /* Wait for one-shot completion */
    Sleep(350);
    dups[0]->v->GetStatus(dups[0], &st);
    printf("After completion: status=0x%lx (expect 0)\n", st);
    if (st != 0) { printf("FAIL: one-shot did not finish\n"); return 11; }

    for (int i = 0; i < 40; i++) dups[i]->v->Release(dups[i]);
    shot->v->Release(shot);
    prim->v->Release(prim);
    ds->v->Release(ds);
    printf("TEST_DSOUND=0\n");
    return 0;
}
