/*
 * dsound.c - Lightweight, lock-free-playback DirectSound (DX1-DX7) mixer for
 * Virtua Cop 2 (PPJ2DD.EXE) and The House of the Dead (THOTD.EXE) on PortMaster.
 *
 * Why this eliminates multi-shot stutters on RG34XXSP / Box64 / Wine:
 *   - Both PPJ2DD.EXE and THOTD.EXE call IDirectSound::DuplicateSoundBuffer(),
 *     SetVolume/SetPan/SetFrequency, Play(), Stop(), and Release() on the main
 *     game render thread whenever you shoot rapidly.
 *   - Wine's built-in dsound.dll holds a global mixer lock while mixing x86
 *     float audio into a tiny 10 ms ALSA buffer, triggering 50+ ALSA underruns
 *     and stalling the main render thread on every rapid shot.
 *   - This drop-in replacement implements zero-copy DuplicateSoundBuffer()
 *     (ref-counted shared PCM data), pure integer 16.16 fixed-point mixing,
 *     non-blocking main-thread API calls (< 1 us, NEVER waits on mixing or ALSA),
 *     and a generous 5 x 20 ms (100 ms) stereo 44.1 kHz waveOut ring buffer
 *     calling the real system winmm.dll directly.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MIX_RATE       44100
#define MIX_CH         2
#define CHUNK_FRAMES   882    /* 20 ms @ 44100 Hz */
#define NUM_WAVE_BUFS  5      /* 100 ms smooth ring buffer (~40-60 ms latency) */
#define MAX_VOICES     256

/* DirectSound constants */
#ifndef DS_OK
#define DS_OK                       0
#endif
#define DSERR_GENERIC               ((HRESULT)0x80004005L)
#define DSERR_INVALIDPARAM          ((HRESULT)0x80070057L)
#define DSERR_OUTOFMEMORY           ((HRESULT)0x8007000EL)
#define DSERR_UNSUPPORTED           ((HRESULT)0x80004001L)
#define DSERR_NODRIVER              ((HRESULT)0x88780078L)
#define DSERR_NOINTERFACE           ((HRESULT)0x80004002L)

#define DSBCAPS_PRIMARYBUFFER       0x00000001
#define DSBCAPS_STATIC              0x00000002
#define DSBCAPS_LOCHARDWARE         0x00000004
#define DSBCAPS_LOCSOFTWARE         0x00000008
#define DSBCAPS_CTRL3D              0x00000010
#define DSBCAPS_CTRLFREQUENCY       0x00000020
#define DSBCAPS_CTRLPAN             0x00000040
#define DSBCAPS_CTRLVOLUME          0x00000080
#define DSBCAPS_GETCURRENTPOSITION2 0x00010000

#define DSBPLAY_LOOPING             0x00000001
#define DSBSTATUS_PLAYING           0x00000001
#define DSBSTATUS_LOOPING           0x00000004

#define DSBLOCK_FROMWRITECURSOR     0x00000001
#define DSBLOCK_ENTIREBUFFER        0x00000002

#define DSSPEAKER_STEREO            0x00000004

typedef struct {
    DWORD dwSize;
    DWORD dwFlags;
    DWORD dwBufferBytes;
    DWORD dwReserved;
    LPWAVEFORMATEX lpwfxFormat;
    GUID guid3DAlgorithm;
} MY_DSBUFFERDESC;

typedef struct {
    DWORD dwSize;
    DWORD dwFlags;
    DWORD dwBufferBytes;
    DWORD dwUnlockTransferRate;
    DWORD dwPlayCpuOverhead;
} MY_DSBCAPS;

typedef struct {
    DWORD dwSize;
    DWORD dwFlags;
    DWORD dwMinSecondarySampleRate;
    DWORD dwMaxSecondarySampleRate;
    DWORD dwPrimaryBuffers;
    DWORD dwMaxHwMixingAllBuffers;
    DWORD dwMaxHwMixingStaticBuffers;
    DWORD dwMaxHwMixingStreamingBuffers;
    DWORD dwFreeHwMixingAllBuffers;
    DWORD dwFreeHwMixingStaticBuffers;
    DWORD dwFreeHwMixingStreamingBuffers;
    DWORD dwMaxHw3DAllBuffers;
    DWORD dwMaxHw3DStaticBuffers;
    DWORD dwMaxHw3DStreamingBuffers;
    DWORD dwFreeHw3DAllBuffers;
    DWORD dwFreeHw3DStaticBuffers;
    DWORD dwFreeHw3DStreamingBuffers;
    DWORD dwTotalHwMemBytes;
    DWORD dwFreeHwMemBytes;
    DWORD dwMaxContigFreeHwMemBytes;
    DWORD dwUnlockTransferRateHwBuffers;
    DWORD dwPlayCpuOverheadHwBuffers;
    DWORD dwReserved1;
    DWORD dwReserved2;
} MY_DSCAPS;

typedef BOOL (CALLBACK *LPDSENUMCALLBACKA)(LPGUID, LPCSTR, LPCSTR, LPVOID);
typedef BOOL (CALLBACK *LPDSENUMCALLBACKW)(LPGUID, LPCWSTR, LPCWSTR, LPVOID);

/* Direct system winmm.dll waveOut pointers (bypasses game-folder winmm.dll proxy) */
typedef MMRESULT (WINAPI *fn_waveOutOpen)(LPHWAVEOUT, UINT, LPCWAVEFORMATEX, DWORD_PTR, DWORD_PTR, DWORD);
typedef MMRESULT (WINAPI *fn_waveOutClose)(HWAVEOUT);
typedef MMRESULT (WINAPI *fn_waveOutPrepareHeader)(HWAVEOUT, LPWAVEHDR, UINT);
typedef MMRESULT (WINAPI *fn_waveOutUnprepareHeader)(HWAVEOUT, LPWAVEHDR, UINT);
typedef MMRESULT (WINAPI *fn_waveOutWrite)(HWAVEOUT, LPWAVEHDR, UINT);
typedef MMRESULT (WINAPI *fn_waveOutReset)(HWAVEOUT);

static HMODULE                  g_sys_winmm = NULL;
static fn_waveOutOpen           p_waveOutOpen = NULL;
static fn_waveOutClose          p_waveOutClose = NULL;
static fn_waveOutPrepareHeader  p_waveOutPrepareHeader = NULL;
static fn_waveOutUnprepareHeader p_waveOutUnprepareHeader = NULL;
static fn_waveOutWrite          p_waveOutWrite = NULL;
static fn_waveOutReset          p_waveOutReset = NULL;

static int load_sys_winmm(void) {
    if (p_waveOutWrite) return 1;
    char path[MAX_PATH];
    UINT n = GetSystemDirectoryA(path, MAX_PATH - 12);
    if (n == 0 || n >= MAX_PATH - 12) return 0;
    strcpy(path + n, "\\winmm.dll");
    HMODULE h = LoadLibraryA(path);
    if (!h) return 0;
    g_sys_winmm = h;
    p_waveOutOpen            = (fn_waveOutOpen)GetProcAddress(h, "waveOutOpen");
    p_waveOutClose           = (fn_waveOutClose)GetProcAddress(h, "waveOutClose");
    p_waveOutPrepareHeader   = (fn_waveOutPrepareHeader)GetProcAddress(h, "waveOutPrepareHeader");
    p_waveOutUnprepareHeader = (fn_waveOutUnprepareHeader)GetProcAddress(h, "waveOutUnprepareHeader");
    p_waveOutWrite           = (fn_waveOutWrite)GetProcAddress(h, "waveOutWrite");
    p_waveOutReset           = (fn_waveOutReset)GetProcAddress(h, "waveOutReset");
    return (p_waveOutOpen && p_waveOutClose && p_waveOutPrepareHeader &&
            p_waveOutUnprepareHeader && p_waveOutWrite && p_waveOutReset);
}

/*
 * Fast DirectSound dB (-10000..0 hundredths of dB) to Q16 linear gain (0..65536).
 * DirectSound attenuation formula: gain = 10^(dB_hundredths / 2000.0).
 */
static uint32_t g_db_lut[1001]; /* index 0 = 0 dB -> 65536, index 1000 = -100 dB -> 0 */
static volatile LONG g_lut_ready = 0;

static void init_db_lut(void) {
    if (g_lut_ready) return;
    g_db_lut[0] = 65536u;
    for (int i = 1; i < 1000; i++) {
        /* i = tenths of dB attenuation (0.1 dB per step) */
        double g = pow(10.0, -(double)i / 200.0);
        uint32_t q = (uint32_t)(g * 65536.0 + 0.5);
        if (q > 65536u) q = 65536u;
        g_db_lut[i] = q;
    }
    g_db_lut[1000] = 0u;
    InterlockedExchange(&g_lut_ready, 1);
}

static inline uint32_t ds_db_to_q16(LONG db_hundredths) {
    if (db_hundredths >= 0) return 65536u;
    if (db_hundredths <= -10000) return 0u;
    int idx = (int)((-db_hundredths + 5) / 10);
    if (idx < 0) idx = 0;
    if (idx > 1000) idx = 1000;
    return g_db_lut[idx];
}

/* Ref-counted PCM memory block (shared zero-copy across DuplicateSoundBuffer) */
typedef struct {
    volatile LONG ref;
    uint8_t *data;
    DWORD size_bytes;
    WAVEFORMATEX wfx;
    uint32_t total_frames;
} PcmData;

static PcmData *pcm_alloc(const WAVEFORMATEX *wfx, DWORD bytes) {
    if (!wfx || bytes == 0) return NULL;
    PcmData *p = (PcmData *)calloc(1, sizeof(PcmData));
    if (!p) return NULL;
    p->data = (uint8_t *)malloc(bytes);
    if (!p->data) {
        free(p);
        return NULL;
    }
    /* Initialize silence: 0x80 for 8-bit unsigned PCM, 0x00 for 16-bit signed PCM */
    memset(p->data, (wfx->wBitsPerSample == 8) ? 0x80 : 0x00, bytes);
    p->ref = 1;
    p->size_bytes = bytes;
    memcpy(&p->wfx, wfx, 16); /* safe even for 16-byte PCMWAVEFORMAT */
    p->wfx.cbSize = 0;
    if (p->wfx.nChannels < 1) p->wfx.nChannels = 1;
    if (p->wfx.nChannels > 2) p->wfx.nChannels = 2;
    if (p->wfx.wBitsPerSample != 8 && p->wfx.wBitsPerSample != 16) p->wfx.wBitsPerSample = 16;
    if (p->wfx.nSamplesPerSec < 100) p->wfx.nSamplesPerSec = 22050;
    p->wfx.nBlockAlign = (WORD)(p->wfx.nChannels * (p->wfx.wBitsPerSample / 8));
    p->wfx.nAvgBytesPerSec = p->wfx.nSamplesPerSec * p->wfx.nBlockAlign;
    p->total_frames = bytes / p->wfx.nBlockAlign;
    return p;
}

static void pcm_addref(PcmData *p) {
    if (p) InterlockedIncrement(&p->ref);
}

static void pcm_release(PcmData *p) {
    if (p && InterlockedDecrement(&p->ref) == 0) {
        free(p->data);
        free(p);
    }
}

typedef struct MyDS MyDS;
typedef struct MyDSB MyDSB;

struct MyDSB {
    const void *lpVtbl;
    volatile LONG ext_ref;   /* COM refcount visible to the game */
    volatile LONG int_ref;   /* internal refcount (1 while alive + 1 per active mixer snapshot) */
    MyDS *ds;
    int is_primary;
    DWORD flags;
    PcmData *pcm;
    WAVEFORMATEX prim_wfx;

    /* Playback state (read/written atomically or under micro-lock, NEVER blocks on ALSA) */
    volatile LONG playing;
    volatile LONG looping;
    volatile LONG volume_db;     /* -10000..0 */
    volatile LONG pan_db;        /* -10000..10000 */
    volatile DWORD freq;         /* Hz */
    volatile uint32_t step_fp16; /* (freq << 16) / MIX_RATE */
    volatile uint32_t gain_l;    /* Q16 0..65536 */
    volatile uint32_t gain_r;    /* Q16 0..65536 */
    volatile LONG pos_frame;     /* atomic 32-bit sample frame index on x86 */
    uint32_t pos_frac;           /* mixer-thread-private 16-bit fractional part */
    volatile LONG pos_gen;       /* incremented by SetCurrentPosition so mixer never clobbers seek */
    LONG mix_gen;                /* last pos_gen observed by mixer thread */
    int slot_idx;
};

struct MyDS {
    const void *lpVtbl;
    volatile LONG ref;
    CRITICAL_SECTION list_cs;    /* held ONLY for ~1 us slot add/remove/snapshot, NEVER during mix/ALSA */
    MyDSB *voices[MAX_VOICES];
    int voice_count;
    volatile LONG master_vol_db; /* controlled by primary buffer SetVolume */
    volatile uint32_t master_gain_q16;
    DWORD speaker_cfg;

    HANDLE mix_thread;
    HANDLE stop_ev;
    volatile LONG stop_req;
};

static void dsb_recalc_gains(MyDSB *b) {
    uint32_t base = ds_db_to_q16(b->volume_db);
    LONG pan = b->pan_db;
    uint32_t gl = base, gr = base;
    if (pan > 0) {
        gl = (uint32_t)(((uint64_t)base * ds_db_to_q16(-pan)) >> 16);
    } else if (pan < 0) {
        gr = (uint32_t)(((uint64_t)base * ds_db_to_q16(pan)) >> 16);
    }
    b->gain_l = gl;
    b->gain_r = gr;
}

static void dsb_recalc_step(MyDSB *b) {
    DWORD f = b->freq;
    if (f < 100) f = 100;
    if (f > 200000) f = 200000;
    uint32_t st = (uint32_t)((((uint64_t)f << 16) + (MIX_RATE / 2)) / MIX_RATE);
    if (st == 0) st = 1;
    b->step_fp16 = st;
}

static void dsb_int_release(MyDSB *b) {
    if (b && InterlockedDecrement(&b->int_ref) == 0) {
        pcm_release(b->pcm);
        free(b);
    }
}

static void ds_register_voice(MyDS *ds, MyDSB *b) {
    EnterCriticalSection(&ds->list_cs);
    b->slot_idx = -1;
    for (int i = 0; i < MAX_VOICES; i++) {
        if (ds->voices[i] == NULL) {
            ds->voices[i] = b;
            b->slot_idx = i;
            if (i >= ds->voice_count) ds->voice_count = i + 1;
            break;
        }
    }
    LeaveCriticalSection(&ds->list_cs);
}

static void ds_unregister_voice(MyDS *ds, MyDSB *b) {
    EnterCriticalSection(&ds->list_cs);
    int idx = b->slot_idx;
    if (idx >= 0 && idx < MAX_VOICES && ds->voices[idx] == b) {
        ds->voices[idx] = NULL;
        b->slot_idx = -1;
        while (ds->voice_count > 0 && ds->voices[ds->voice_count - 1] == NULL) {
            ds->voice_count--;
        }
    }
    LeaveCriticalSection(&ds->list_cs);
}

/* Pure integer fixed-point software mixer (runs completely lock-free on snapshotted voices) */
static void mix_voice_into(MyDSB *b, int32_t *accum, int frames) {
    if (!b->playing || !b->pcm || b->pcm->total_frames == 0) return;

    const PcmData *pcm = b->pcm;
    const uint8_t *data = pcm->data;
    const uint32_t total = pcm->total_frames;
    const int ch = pcm->wfx.nChannels;
    const int is16 = (pcm->wfx.wBitsPerSample == 16);

    LONG gen0 = b->pos_gen;
    if (b->mix_gen != gen0) {
        b->pos_frac = 0;
        b->mix_gen = gen0;
    }
    uint64_t pos = ((uint64_t)(uint32_t)b->pos_frame << 16) | (uint64_t)b->pos_frac;
    uint32_t step = b->step_fp16;
    uint32_t gl = b->gain_l;
    uint32_t gr = b->gain_r;
    int loop = (b->looping != 0);
    uint64_t total_fp = (uint64_t)total << 16;

    if (gl == 0 && gr == 0) {
        /* Still advance playback cursor even if muted */
        uint64_t end_pos = pos + (uint64_t)step * (uint64_t)frames;
        if (end_pos >= total_fp) {
            if (loop) {
                end_pos %= total_fp;
            } else {
                end_pos = 0;
                if (b->pos_gen == gen0) InterlockedExchange(&b->playing, 0);
            }
        }
        if (b->pos_gen == gen0) {
            b->pos_frame = (LONG)(uint32_t)(end_pos >> 16);
            b->pos_frac = (uint32_t)(end_pos & 0xFFFFu);
        }
        return;
    }

    int finished = 0;
    for (int i = 0; i < frames; i++) {
        uint32_t idx = (uint32_t)(pos >> 16);
        if (idx >= total) {
            if (loop) {
                pos %= total_fp;
                idx = (uint32_t)(pos >> 16);
            } else {
                finished = 1;
                break;
            }
        }
        uint32_t next_idx = idx + 1;
        if (next_idx >= total) next_idx = loop ? 0 : idx;
        int32_t frac = (int32_t)(pos & 0xFFFFu);

        int32_t sl, sr;
        if (is16) {
            const int16_t *s16 = (const int16_t *)data;
            if (ch == 1) {
                int32_t s0 = s16[idx];
                int32_t s1 = s16[next_idx];
                int32_t s = s0 + (((s1 - s0) * frac) >> 16);
                sl = sr = s;
            } else {
                int32_t l0 = s16[idx * 2];
                int32_t r0 = s16[idx * 2 + 1];
                int32_t l1 = s16[next_idx * 2];
                int32_t r1 = s16[next_idx * 2 + 1];
                sl = l0 + (((l1 - l0) * frac) >> 16);
                sr = r0 + (((r1 - r0) * frac) >> 16);
            }
        } else {
            if (ch == 1) {
                int32_t s0 = ((int32_t)data[idx] - 128) << 8;
                int32_t s1 = ((int32_t)data[next_idx] - 128) << 8;
                int32_t s = s0 + (((s1 - s0) * frac) >> 16);
                sl = sr = s;
            } else {
                int32_t l0 = ((int32_t)data[idx * 2] - 128) << 8;
                int32_t r0 = ((int32_t)data[idx * 2 + 1] - 128) << 8;
                int32_t l1 = ((int32_t)data[next_idx * 2] - 128) << 8;
                int32_t r1 = ((int32_t)data[next_idx * 2 + 1] - 128) << 8;
                sl = l0 + (((l1 - l0) * frac) >> 16);
                sr = r0 + (((r1 - r0) * frac) >> 16);
            }
        }

        accum[i * 2]     += (int32_t)(((int64_t)sl * (int64_t)gl) >> 16);
        accum[i * 2 + 1] += (int32_t)(((int64_t)sr * (int64_t)gr) >> 16);
        pos += step;
    }

    if (b->pos_gen == gen0) {
        if (finished) {
            b->pos_frame = 0;
            b->pos_frac = 0;
            InterlockedExchange(&b->playing, 0);
        } else {
            if (loop && pos >= total_fp) pos %= total_fp;
            b->pos_frame = (LONG)(uint32_t)(pos >> 16);
            b->pos_frac = (uint32_t)(pos & 0xFFFFu);
        }
    }
}

static DWORD WINAPI mixer_thread_proc(LPVOID param) {
    MyDS *ds = (MyDS *)param;
    if (!load_sys_winmm()) return 0;

    WAVEFORMATEX fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.wFormatTag      = WAVE_FORMAT_PCM;
    fmt.nChannels       = MIX_CH;
    fmt.nSamplesPerSec  = MIX_RATE;
    fmt.wBitsPerSample  = 16;
    fmt.nBlockAlign     = MIX_CH * 2;
    fmt.nAvgBytesPerSec = MIX_RATE * fmt.nBlockAlign;

    HANDLE wave_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    HWAVEOUT hwo = NULL;
    MMRESULT mr = p_waveOutOpen(&hwo, WAVE_MAPPER, &fmt, (DWORD_PTR)wave_ev, 0, CALLBACK_EVENT);
    if (mr != MMSYSERR_NOERROR) {
        /* Fallback silent clock so games polling GetStatus/GetCurrentPosition never hang */
        MyDSB *snap[MAX_VOICES];
        int32_t dummy[CHUNK_FRAMES * MIX_CH];
        while (!ds->stop_req) {
            int nsnap = 0;
            EnterCriticalSection(&ds->list_cs);
            for (int v = 0; v < ds->voice_count; v++) {
                MyDSB *b = ds->voices[v];
                if (b && b->playing) { InterlockedIncrement(&b->int_ref); snap[nsnap++] = b; }
            }
            LeaveCriticalSection(&ds->list_cs);
            for (int v = 0; v < nsnap; v++) {
                mix_voice_into(snap[v], dummy, CHUNK_FRAMES);
                dsb_int_release(snap[v]);
            }
            if (WaitForSingleObject(ds->stop_ev, 20) == WAIT_OBJECT_0) break;
        }
        CloseHandle(wave_ev);
        return 0;
    }

    const int chunk_bytes = CHUNK_FRAMES * MIX_CH * 2;
    WAVEHDR hdrs[NUM_WAVE_BUFS];
    int16_t *bufs[NUM_WAVE_BUFS];
    int in_use[NUM_WAVE_BUFS];
    int32_t accum[CHUNK_FRAMES * MIX_CH];
    MyDSB *snap[MAX_VOICES];

    memset(hdrs, 0, sizeof(hdrs));
    for (int i = 0; i < NUM_WAVE_BUFS; i++) {
        bufs[i] = (int16_t *)calloc(CHUNK_FRAMES * MIX_CH, sizeof(int16_t));
        in_use[i] = 0;
    }

    HANDLE waits[2] = { ds->stop_ev, wave_ev };

    while (!ds->stop_req) {
        for (int i = 0; i < NUM_WAVE_BUFS && !ds->stop_req; i++) {
            if (in_use[i] && (hdrs[i].dwFlags & WHDR_DONE)) {
                p_waveOutUnprepareHeader(hwo, &hdrs[i], sizeof(WAVEHDR));
                in_use[i] = 0;
            }
            if (!in_use[i] && !ds->stop_req) {
                /* Micro-lock snapshot of currently playing voices (~1 us) */
                int nsnap = 0;
                EnterCriticalSection(&ds->list_cs);
                int vc = ds->voice_count;
                for (int v = 0; v < vc; v++) {
                    MyDSB *b = ds->voices[v];
                    if (b && b->playing) {
                        InterlockedIncrement(&b->int_ref);
                        snap[nsnap++] = b;
                    }
                }
                LeaveCriticalSection(&ds->list_cs);

                if (nsnap == 0) {
                    memset(bufs[i], 0, (size_t)chunk_bytes);
                } else {
                    memset(accum, 0, sizeof(accum));
                    for (int v = 0; v < nsnap; v++) {
                        mix_voice_into(snap[v], accum, CHUNK_FRAMES);
                        dsb_int_release(snap[v]);
                    }
                    uint32_t mg = ds->master_gain_q16;
                    int16_t *out = bufs[i];
                    int nsamples = CHUNK_FRAMES * MIX_CH;
                    if (mg == 65536u) {
                        for (int k = 0; k < nsamples; k++) {
                            int32_t s = accum[k];
                            if (s > 32767) s = 32767;
                            else if (s < -32768) s = -32768;
                            out[k] = (int16_t)s;
                        }
                    } else {
                        for (int k = 0; k < nsamples; k++) {
                            int32_t s = (int32_t)(((int64_t)accum[k] * (int64_t)mg) >> 16);
                            if (s > 32767) s = 32767;
                            else if (s < -32768) s = -32768;
                            out[k] = (int16_t)s;
                        }
                    }
                }

                memset(&hdrs[i], 0, sizeof(WAVEHDR));
                hdrs[i].lpData = (LPSTR)bufs[i];
                hdrs[i].dwBufferLength = (DWORD)chunk_bytes;
                p_waveOutPrepareHeader(hwo, &hdrs[i], sizeof(WAVEHDR));
                p_waveOutWrite(hwo, &hdrs[i], sizeof(WAVEHDR));
                in_use[i] = 1;
            }
        }

        DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 25);
        if (wr == WAIT_OBJECT_0) break;
    }

    p_waveOutReset(hwo);
    for (int i = 0; i < NUM_WAVE_BUFS; i++) {
        if (in_use[i]) p_waveOutUnprepareHeader(hwo, &hdrs[i], sizeof(WAVEHDR));
        free(bufs[i]);
    }
    p_waveOutClose(hwo);
    CloseHandle(wave_ev);
    return 0;
}

static const GUID MY_IID_IUnknown            = {0x00000000,0x0000,0x0000,{0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46}};
static const GUID MY_IID_IDirectSound        = {0x279AFA83,0x4981,0x11CE,{0xA5,0x21,0x00,0x20,0xAF,0x0B,0xE5,0x60}};
static const GUID MY_IID_IDirectSound8       = {0xC50A7E93,0xF395,0x4834,{0x9E,0xF6,0x7F,0xA9,0x9D,0xE5,0x09,0x66}};
static const GUID MY_IID_IDirectSoundBuffer  = {0x279AFA85,0x4981,0x11CE,{0xA5,0x21,0x00,0x20,0xAF,0x0B,0xE5,0x60}};
static const GUID MY_IID_IDirectSoundBuffer8 = {0x6825A449,0x7524,0x4D82,{0x92,0x0F,0x50,0xE3,0x6A,0xB3,0xAB,0x1E}};

static int guid_eq(const GUID *a, const GUID *b) {
    return a && b && memcmp(a, b, sizeof(GUID)) == 0;
}

/* ==================== IDirectSoundBuffer vtable ==================== */

static HRESULT WINAPI dsb_QueryInterface(MyDSB *self, const GUID *riid, void **ppv) {
    if (!ppv) return DSERR_INVALIDPARAM;
    *ppv = NULL;
    if (guid_eq(riid, &MY_IID_IUnknown) || guid_eq(riid, &MY_IID_IDirectSoundBuffer) || guid_eq(riid, &MY_IID_IDirectSoundBuffer8)) {
        InterlockedIncrement(&self->ext_ref);
        *ppv = self;
        return DS_OK;
    }
    return DSERR_NOINTERFACE;
}

static ULONG WINAPI dsb_AddRef(MyDSB *self) {
    return (ULONG)InterlockedIncrement(&self->ext_ref);
}

static ULONG WINAPI dsb_Release(MyDSB *self) {
    LONG r = InterlockedDecrement(&self->ext_ref);
    if (r == 0) {
        InterlockedExchange(&self->playing, 0);
        if (!self->is_primary && self->ds) {
            ds_unregister_voice(self->ds, self);
        }
        dsb_int_release(self);
    }
    return (ULONG)r;
}

static HRESULT WINAPI dsb_GetCaps(MyDSB *self, MY_DSBCAPS *caps) {
    if (!caps || caps->dwSize < sizeof(MY_DSBCAPS)) return DSERR_INVALIDPARAM;
    caps->dwFlags = self->flags;
    caps->dwBufferBytes = self->pcm ? self->pcm->size_bytes : 0;
    caps->dwUnlockTransferRate = 0;
    caps->dwPlayCpuOverhead = 0;
    return DS_OK;
}

static HRESULT WINAPI dsb_GetCurrentPosition(MyDSB *self, LPDWORD pplay, LPDWORD pwrite) {
    if (self->is_primary || !self->pcm || self->pcm->size_bytes == 0) {
        if (pplay) *pplay = 0;
        if (pwrite) *pwrite = 0;
        return DS_OK;
    }
    DWORD sz = self->pcm->size_bytes;
    DWORD ba = self->pcm->wfx.nBlockAlign;
    uint32_t frame = (uint32_t)self->pos_frame;
    DWORD play_b = (frame * ba) % sz;
    DWORD lead = (self->freq / 25) * ba; /* ~40 ms write-cursor lead */
    if (lead >= sz) lead = sz / 4;
    lead = (lead / ba) * ba;
    if (pplay) *pplay = play_b;
    if (pwrite) *pwrite = (play_b + lead) % sz;
    return DS_OK;
}

static HRESULT WINAPI dsb_GetFormat(MyDSB *self, LPWAVEFORMATEX wfx, DWORD alloc_sz, LPDWORD written) {
    const WAVEFORMATEX *src = self->pcm ? &self->pcm->wfx : &self->prim_wfx;
    DWORD need = sizeof(WAVEFORMATEX);
    if (written) *written = need;
    if (!wfx) return DS_OK;
    if (alloc_sz < need) return DSERR_INVALIDPARAM;
    memcpy(wfx, src, need);
    return DS_OK;
}

static HRESULT WINAPI dsb_GetVolume(MyDSB *self, LPLONG vol) {
    if (!vol) return DSERR_INVALIDPARAM;
    *vol = self->is_primary && self->ds ? self->ds->master_vol_db : self->volume_db;
    return DS_OK;
}

static HRESULT WINAPI dsb_GetPan(MyDSB *self, LPLONG pan) {
    if (!pan) return DSERR_INVALIDPARAM;
    *pan = self->pan_db;
    return DS_OK;
}

static HRESULT WINAPI dsb_GetFrequency(MyDSB *self, LPDWORD freq) {
    if (!freq) return DSERR_INVALIDPARAM;
    *freq = self->freq;
    return DS_OK;
}

static HRESULT WINAPI dsb_GetStatus(MyDSB *self, LPDWORD status) {
    if (!status) return DSERR_INVALIDPARAM;
    DWORD st = 0;
    if (self->playing) {
        st |= DSBSTATUS_PLAYING;
        if (self->looping) st |= DSBSTATUS_LOOPING;
    }
    *status = st;
    return DS_OK;
}

static HRESULT WINAPI dsb_Initialize(MyDSB *self, MyDS *ds, const MY_DSBUFFERDESC *desc) {
    (void)self; (void)ds; (void)desc;
    return DS_OK;
}

static HRESULT WINAPI dsb_Lock(
    MyDSB *self, DWORD offset, DWORD bytes,
    LPVOID *ptr1, LPDWORD bytes1, LPVOID *ptr2, LPDWORD bytes2, DWORD flags
) {
    if (ptr1) *ptr1 = NULL;
    if (bytes1) *bytes1 = 0;
    if (ptr2) *ptr2 = NULL;
    if (bytes2) *bytes2 = 0;
    if (!self->pcm || !self->pcm->data || self->pcm->size_bytes == 0) return DSERR_INVALIDPARAM;

    DWORD sz = self->pcm->size_bytes;
    if (flags & DSBLOCK_FROMWRITECURSOR) {
        DWORD wcur = 0;
        dsb_GetCurrentPosition(self, NULL, &wcur);
        offset = wcur;
    }
    if (flags & DSBLOCK_ENTIREBUFFER) {
        bytes = sz;
    }
    if (offset >= sz) offset %= sz;
    if (bytes > sz) bytes = sz;

    DWORD b1 = (offset + bytes <= sz) ? bytes : (sz - offset);
    DWORD b2 = bytes - b1;
    if (ptr1) *ptr1 = self->pcm->data + offset;
    if (bytes1) *bytes1 = b1;
    if (ptr2) *ptr2 = (b2 > 0) ? self->pcm->data : NULL;
    if (bytes2) *bytes2 = b2;
    return DS_OK;
}

static HRESULT WINAPI dsb_Play(MyDSB *self, DWORD res1, DWORD prio, DWORD flags) {
    (void)res1; (void)prio;
    InterlockedExchange(&self->looping, (flags & DSBPLAY_LOOPING) ? 1 : 0);
    InterlockedExchange(&self->playing, 1);
    return DS_OK;
}

static HRESULT WINAPI dsb_SetCurrentPosition(MyDSB *self, DWORD new_pos) {
    if (self->pcm && self->pcm->size_bytes > 0) {
        DWORD ba = self->pcm->wfx.nBlockAlign;
        if (new_pos >= self->pcm->size_bytes) new_pos %= self->pcm->size_bytes;
        uint32_t frame = new_pos / ba;
        self->pos_frame = (LONG)frame;
        InterlockedIncrement(&self->pos_gen);
    }
    return DS_OK;
}

static HRESULT WINAPI dsb_SetFormat(MyDSB *self, const WAVEFORMATEX *wfx) {
    if (wfx) {
        memcpy(&self->prim_wfx, wfx, 16);
        self->prim_wfx.cbSize = 0;
    }
    return DS_OK;
}

static HRESULT WINAPI dsb_SetVolume(MyDSB *self, LONG vol) {
    if (vol > 0) vol = 0;
    if (vol < -10000) vol = -10000;
    self->volume_db = vol;
    if (self->is_primary && self->ds) {
        self->ds->master_vol_db = vol;
        self->ds->master_gain_q16 = ds_db_to_q16(vol);
    } else {
        dsb_recalc_gains(self);
    }
    return DS_OK;
}

static HRESULT WINAPI dsb_SetPan(MyDSB *self, LONG pan) {
    if (pan > 10000) pan = 10000;
    if (pan < -10000) pan = -10000;
    self->pan_db = pan;
    dsb_recalc_gains(self);
    return DS_OK;
}

static HRESULT WINAPI dsb_SetFrequency(MyDSB *self, DWORD freq) {
    if (freq == 0 && self->pcm) freq = self->pcm->wfx.nSamplesPerSec;
    if (freq < 100) freq = 100;
    if (freq > 200000) freq = 200000;
    self->freq = freq;
    dsb_recalc_step(self);
    return DS_OK;
}

static HRESULT WINAPI dsb_Stop(MyDSB *self) {
    InterlockedExchange(&self->playing, 0);
    return DS_OK;
}

static HRESULT WINAPI dsb_Unlock(MyDSB *self, LPVOID p1, DWORD b1, LPVOID p2, DWORD b2) {
    (void)self; (void)p1; (void)b1; (void)p2; (void)b2;
    return DS_OK;
}

static HRESULT WINAPI dsb_Restore(MyDSB *self) {
    (void)self;
    return DS_OK;
}

static const void *const g_dsb_vtbl[21] = {
    (const void *)dsb_QueryInterface,     /* 0x00 */
    (const void *)dsb_AddRef,             /* 0x04 */
    (const void *)dsb_Release,            /* 0x08 */
    (const void *)dsb_GetCaps,            /* 0x0C */
    (const void *)dsb_GetCurrentPosition, /* 0x10 */
    (const void *)dsb_GetFormat,          /* 0x14 */
    (const void *)dsb_GetVolume,          /* 0x18 */
    (const void *)dsb_GetPan,             /* 0x1C */
    (const void *)dsb_GetFrequency,       /* 0x20 */
    (const void *)dsb_GetStatus,          /* 0x24 */
    (const void *)dsb_Initialize,         /* 0x28 */
    (const void *)dsb_Lock,               /* 0x2C */
    (const void *)dsb_Play,               /* 0x30 */
    (const void *)dsb_SetCurrentPosition, /* 0x34 */
    (const void *)dsb_SetFormat,          /* 0x38 */
    (const void *)dsb_SetVolume,          /* 0x3C */
    (const void *)dsb_SetPan,             /* 0x40 */
    (const void *)dsb_SetFrequency,       /* 0x44 */
    (const void *)dsb_Stop,               /* 0x48 */
    (const void *)dsb_Unlock,             /* 0x4C */
    (const void *)dsb_Restore             /* 0x50 */
};

/* ==================== IDirectSound vtable ==================== */

static HRESULT WINAPI ds_QueryInterface(MyDS *self, const GUID *riid, void **ppv) {
    if (!ppv) return DSERR_INVALIDPARAM;
    *ppv = NULL;
    if (guid_eq(riid, &MY_IID_IUnknown) || guid_eq(riid, &MY_IID_IDirectSound) || guid_eq(riid, &MY_IID_IDirectSound8)) {
        InterlockedIncrement(&self->ref);
        *ppv = self;
        return DS_OK;
    }
    return DSERR_NOINTERFACE;
}

static ULONG WINAPI ds_AddRef(MyDS *self) {
    return (ULONG)InterlockedIncrement(&self->ref);
}

static ULONG WINAPI ds_Release(MyDS *self) {
    LONG r = InterlockedDecrement(&self->ref);
    if (r == 0) {
        InterlockedExchange(&self->stop_req, 1);
        if (self->stop_ev) SetEvent(self->stop_ev);
        if (self->mix_thread) {
            WaitForSingleObject(self->mix_thread, 2000);
            CloseHandle(self->mix_thread);
        }
        if (self->stop_ev) CloseHandle(self->stop_ev);
        EnterCriticalSection(&self->list_cs);
        for (int i = 0; i < MAX_VOICES; i++) {
            if (self->voices[i]) {
                self->voices[i]->ds = NULL;
                self->voices[i]->slot_idx = -1;
                self->voices[i] = NULL;
            }
        }
        self->voice_count = 0;
        LeaveCriticalSection(&self->list_cs);
        DeleteCriticalSection(&self->list_cs);
        free(self);
    }
    return (ULONG)r;
}

static HRESULT WINAPI ds_CreateSoundBuffer(MyDS *self, const MY_DSBUFFERDESC *desc, MyDSB **out, void *unk) {
    (void)unk;
    if (!desc || !out) return DSERR_INVALIDPARAM;
    *out = NULL;

    MyDSB *b = (MyDSB *)calloc(1, sizeof(MyDSB));
    if (!b) return DSERR_OUTOFMEMORY;
    b->lpVtbl = g_dsb_vtbl;
    b->ext_ref = 1;
    b->int_ref = 1;
    b->ds = self;
    b->flags = desc->dwFlags;
    b->slot_idx = -1;
    b->volume_db = 0;
    b->pan_db = 0;

    if (desc->dwFlags & DSBCAPS_PRIMARYBUFFER) {
        b->is_primary = 1;
        b->prim_wfx.wFormatTag = WAVE_FORMAT_PCM;
        b->prim_wfx.nChannels = MIX_CH;
        b->prim_wfx.nSamplesPerSec = MIX_RATE;
        b->prim_wfx.wBitsPerSample = 16;
        b->prim_wfx.nBlockAlign = MIX_CH * 2;
        b->prim_wfx.nAvgBytesPerSec = MIX_RATE * MIX_CH * 2;
        b->freq = MIX_RATE;
        *out = b;
        return DS_OK;
    }

    if (!desc->lpwfxFormat || desc->dwBufferBytes == 0) {
        free(b);
        return DSERR_INVALIDPARAM;
    }

    b->pcm = pcm_alloc(desc->lpwfxFormat, desc->dwBufferBytes);
    if (!b->pcm) {
        free(b);
        return DSERR_OUTOFMEMORY;
    }
    b->freq = b->pcm->wfx.nSamplesPerSec;
    dsb_recalc_gains(b);
    dsb_recalc_step(b);
    ds_register_voice(self, b);
    *out = b;
    return DS_OK;
}

static HRESULT WINAPI ds_GetCaps(MyDS *self, MY_DSCAPS *caps) {
    (void)self;
    if (!caps || caps->dwSize < 20) return DSERR_INVALIDPARAM;
    MY_DSCAPS tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.dwSize = caps->dwSize;
    tmp.dwFlags = 0x00000FFF; /* continuous rate, primary 8/16 mono/stereo, secondary 8/16 mono/stereo */
    tmp.dwMinSecondarySampleRate = 100;
    tmp.dwMaxSecondarySampleRate = 200000;
    tmp.dwPrimaryBuffers = 1;
    tmp.dwMaxHwMixingAllBuffers = 64;
    tmp.dwMaxHwMixingStaticBuffers = 64;
    tmp.dwMaxHwMixingStreamingBuffers = 64;
    tmp.dwFreeHwMixingAllBuffers = 64;
    tmp.dwFreeHwMixingStaticBuffers = 64;
    tmp.dwFreeHwMixingStreamingBuffers = 64;
    tmp.dwTotalHwMemBytes = 16 * 1024 * 1024;
    tmp.dwFreeHwMemBytes = 16 * 1024 * 1024;
    DWORD copy_sz = caps->dwSize < sizeof(tmp) ? caps->dwSize : (DWORD)sizeof(tmp);
    memcpy(caps, &tmp, copy_sz);
    return DS_OK;
}

static HRESULT WINAPI ds_DuplicateSoundBuffer(MyDS *self, MyDSB *orig, MyDSB **out) {
    if (!orig || !out || orig->is_primary || !orig->pcm) return DSERR_INVALIDPARAM;
    *out = NULL;

    MyDSB *b = (MyDSB *)calloc(1, sizeof(MyDSB));
    if (!b) return DSERR_OUTOFMEMORY;
    b->lpVtbl = g_dsb_vtbl;
    b->ext_ref = 1;
    b->int_ref = 1;
    b->ds = self;
    b->flags = orig->flags;
    b->pcm = orig->pcm;
    pcm_addref(b->pcm);
    b->volume_db = orig->volume_db;
    b->pan_db = orig->pan_db;
    b->freq = orig->freq;
    b->slot_idx = -1;
    dsb_recalc_gains(b);
    dsb_recalc_step(b);
    ds_register_voice(self, b);
    *out = b;
    return DS_OK;
}

static HRESULT WINAPI ds_SetCooperativeLevel(MyDS *self, HWND hwnd, DWORD level) {
    (void)self; (void)hwnd; (void)level;
    return DS_OK;
}

static HRESULT WINAPI ds_Compact(MyDS *self) {
    (void)self;
    return DS_OK;
}

static HRESULT WINAPI ds_GetSpeakerConfig(MyDS *self, LPDWORD cfg) {
    if (!cfg) return DSERR_INVALIDPARAM;
    *cfg = self->speaker_cfg;
    return DS_OK;
}

static HRESULT WINAPI ds_SetSpeakerConfig(MyDS *self, DWORD cfg) {
    self->speaker_cfg = cfg;
    return DS_OK;
}

static HRESULT WINAPI ds_Initialize(MyDS *self, const GUID *guid) {
    (void)self; (void)guid;
    return DS_OK;
}

static const void *const g_ds_vtbl[11] = {
    (const void *)ds_QueryInterface,      /* 0x00 */
    (const void *)ds_AddRef,              /* 0x04 */
    (const void *)ds_Release,             /* 0x08 */
    (const void *)ds_CreateSoundBuffer,   /* 0x0C */
    (const void *)ds_GetCaps,             /* 0x10 */
    (const void *)ds_DuplicateSoundBuffer,/* 0x14 */
    (const void *)ds_SetCooperativeLevel, /* 0x18 */
    (const void *)ds_Compact,             /* 0x1C */
    (const void *)ds_GetSpeakerConfig,    /* 0x20 */
    (const void *)ds_SetSpeakerConfig,    /* 0x24 */
    (const void *)ds_Initialize           /* 0x28 */
};

/* ==================== Exported DLL Entrypoints ==================== */

HRESULT WINAPI DirectSoundCreate(const GUID *guid, void **ppDS, void *unk) {
    (void)guid; (void)unk;
    if (!ppDS) return DSERR_INVALIDPARAM;
    *ppDS = NULL;
    init_db_lut();

    MyDS *ds = (MyDS *)calloc(1, sizeof(MyDS));
    if (!ds) return DSERR_OUTOFMEMORY;
    ds->lpVtbl = g_ds_vtbl;
    ds->ref = 1;
    ds->master_vol_db = 0;
    ds->master_gain_q16 = 65536u;
    ds->speaker_cfg = DSSPEAKER_STEREO;
    InitializeCriticalSection(&ds->list_cs);
    ds->stop_ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    ds->mix_thread = CreateThread(NULL, 0, mixer_thread_proc, ds, 0, NULL);
    if (ds->mix_thread) {
        SetThreadPriority(ds->mix_thread, THREAD_PRIORITY_ABOVE_NORMAL);
    }
    *ppDS = ds;
    return DS_OK;
}

HRESULT WINAPI DirectSoundCreate8(const GUID *guid, void **ppDS, void *unk) {
    return DirectSoundCreate(guid, ppDS, unk);
}

HRESULT WINAPI DirectSoundEnumerateA(LPDSENUMCALLBACKA cb, LPVOID ctx) {
    if (!cb) return DSERR_INVALIDPARAM;
    cb(NULL, "Primary Sound Driver", "", ctx);
    return DS_OK;
}

HRESULT WINAPI DirectSoundEnumerateW(LPDSENUMCALLBACKW cb, LPVOID ctx) {
    if (!cb) return DSERR_INVALIDPARAM;
    cb(NULL, L"Primary Sound Driver", L"", ctx);
    return DS_OK;
}

HRESULT WINAPI DirectSoundCaptureCreate(const GUID *guid, void **ppDSC, void *unk) {
    (void)guid; (void)ppDSC; (void)unk;
    return DSERR_NODRIVER;
}

HRESULT WINAPI DirectSoundCaptureCreate8(const GUID *guid, void **ppDSC, void *unk) {
    (void)guid; (void)ppDSC; (void)unk;
    return DSERR_NODRIVER;
}

HRESULT WINAPI DirectSoundCaptureEnumerateA(LPDSENUMCALLBACKA cb, LPVOID ctx) {
    (void)cb; (void)ctx;
    return DS_OK;
}

HRESULT WINAPI DirectSoundCaptureEnumerateW(LPDSENUMCALLBACKW cb, LPVOID ctx) {
    (void)cb; (void)ctx;
    return DS_OK;
}

HRESULT WINAPI GetDeviceID(const GUID *src, GUID *dst) {
    if (!src || !dst) return DSERR_INVALIDPARAM;
    *dst = *src;
    return DS_OK;
}

HRESULT WINAPI DirectSoundFullDuplexCreate(
    const GUID *g1, const GUID *g2, const void *d1, const void *d2,
    HWND hwnd, DWORD lvl, void **p1, void **p2, void **p3, void *unk
) {
    (void)g1; (void)g2; (void)d1; (void)d2; (void)hwnd; (void)lvl; (void)p1; (void)p2; (void)p3; (void)unk;
    return DSERR_UNSUPPORTED;
}

HRESULT WINAPI DllCanUnloadNow(void) {
    return S_FALSE;
}

HRESULT WINAPI DllGetClassObject(const GUID *rclsid, const GUID *riid, void **ppv) {
    (void)rclsid; (void)riid; (void)ppv;
    return DSERR_NOINTERFACE;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
    }
    return TRUE;
}
