/*
 * winmm.c - Clean, thread-safe OGG CD-Audio MCI proxy for Virtua Cop 1 (PPJDD.EXE)
 *
 * - Intercepts ONLY cdaudio MCI commands (MAGIC_DEVICEID = 0xBEEF).
 * - Forwards ALL non-cdaudio MCI commands (such as open320.avi / "movie") to the
 *   real system winmm.dll so video playback and wave/joystick APIs work cleanly.
 * - Dynamically loads libvorbisfile-3.dll lazily (outside DllMain loader lock).
 * - Uses clean event-signaled playback thread shutdown (no TerminateThread).
 * - Reports millisecond-accurate track lengths for MCI_FORMAT_MILLISECONDS.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAGIC_DEVICEID 0xBEEF
#define MAX_TRACKS 100
#define NUM_BUFS 6

/* From stubs.c */
extern HINSTANCE loadRealDLL(void);
extern MMRESULT WINAPI fake_waveOutOpen(LPHWAVEOUT a0, UINT a1, LPCWAVEFORMATEX a2, DWORD a3, DWORD a4, DWORD a5);
extern MMRESULT WINAPI fake_waveOutClose(HWAVEOUT a0);
extern MMRESULT WINAPI fake_waveOutPrepareHeader(HWAVEOUT a0, LPWAVEHDR a1, UINT a2);
extern MMRESULT WINAPI fake_waveOutUnprepareHeader(HWAVEOUT a0, LPWAVEHDR a1, UINT a2);
extern MMRESULT WINAPI fake_waveOutWrite(HWAVEOUT a0, LPWAVEHDR a1, UINT a2);
extern MMRESULT WINAPI fake_waveOutReset(HWAVEOUT a0);

typedef struct {
    int version;
    int channels;
    long rate;
    long bitrate_upper;
    long bitrate_nominal;
    long bitrate_lower;
    long bitrate_window;
    void *codec_setup;
} vorbis_info;

typedef int    (__cdecl *fn_ov_fopen)(const char *path, void *vf);
typedef int    (__cdecl *fn_ov_clear)(void *vf);
typedef vorbis_info *(__cdecl *fn_ov_info)(void *vf, int link);
typedef double (__cdecl *fn_ov_time_total)(void *vf, int i);
typedef long   (__cdecl *fn_ov_read)(void *vf, char *buffer, int length, int bigendianp, int word, int sgned, int *bitstream);

static fn_ov_fopen      p_ov_fopen      = NULL;
static fn_ov_clear      p_ov_clear      = NULL;
static fn_ov_info       p_ov_info       = NULL;
static fn_ov_time_total p_ov_time_total = NULL;
static fn_ov_read       p_ov_read       = NULL;

struct track_info {
    char path[MAX_PATH];
    unsigned int length_ms;
    unsigned int pos_ms;
};

static HINSTANCE g_hinst = NULL;
static CRITICAL_SECTION g_cs;
static int g_inited = 0;
static int g_vorbis_ok = 0;
static char g_dll_dir[MAX_PATH];
static struct track_info g_tracks[MAX_TRACKS];
static int g_first_track = -1;
static int g_last_track = 0;
static int g_num_tracks = 1; /* track 1 = data track */
static int g_time_format = MCI_FORMAT_TMSF;
static volatile LONG g_volume = 100;

static HANDLE g_thread = NULL;
static HANDLE g_stop_ev = NULL;
static volatile LONG g_stop_req = 0;
static volatile LONG g_playing = 0;
static volatile LONG g_paused = 0;
static int g_notify = 0;
static HWND g_notify_hwnd = NULL;
static int g_cur_track = 1;
static int g_play_first = 1;
static int g_play_last = 1;

static void init_once(void) {
    EnterCriticalSection(&g_cs);
    if (g_inited) {
        LeaveCriticalSection(&g_cs);
        return;
    }
    g_inited = 1;

    char modpath[MAX_PATH];
    modpath[0] = '\0';
    GetModuleFileNameA(g_hinst, modpath, sizeof(modpath));
    char *slash = strrchr(modpath, '\\');
    if (slash) *slash = '\0';
    strncpy(g_dll_dir, modpath, sizeof(g_dll_dir) - 1);
    g_dll_dir[sizeof(g_dll_dir) - 1] = '\0';

    /* Optional volume override from winmm.ini */
    char inipath[MAX_PATH];
    snprintf(inipath, sizeof(inipath), "%s\\winmm.ini", g_dll_dir);
    FILE *fp = fopen(inipath, "r");
    if (fp) {
        int v = 100;
        if (fscanf(fp, "%d", &v) == 1) {
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            g_volume = v;
        }
        fclose(fp);
    }

    /* Load libvorbisfile-3.dll from game folder */
    char vfpath[MAX_PATH];
    snprintf(vfpath, sizeof(vfpath), "%s\\libvorbisfile-3.dll", g_dll_dir);
    HMODULE hvf = LoadLibraryA(vfpath);
    if (!hvf) hvf = LoadLibraryA("libvorbisfile-3.dll");
    if (hvf) {
        p_ov_fopen      = (fn_ov_fopen)GetProcAddress(hvf, "ov_fopen");
        p_ov_clear      = (fn_ov_clear)GetProcAddress(hvf, "ov_clear");
        p_ov_info       = (fn_ov_info)GetProcAddress(hvf, "ov_info");
        p_ov_time_total = (fn_ov_time_total)GetProcAddress(hvf, "ov_time_total");
        p_ov_read       = (fn_ov_read)GetProcAddress(hvf, "ov_read");
        if (p_ov_fopen && p_ov_clear && p_ov_info && p_ov_time_total && p_ov_read) {
            g_vorbis_ok = 1;
        }
    }

    memset(g_tracks, 0, sizeof(g_tracks));
    unsigned int pos_ms = 0;
    g_first_track = -1;
    g_last_track = 0;
    g_num_tracks = 1;

    if (g_vorbis_ok) {
        char vf_buf[2048];
        for (int i = 1; i < MAX_TRACKS; i++) {
            char p[MAX_PATH];
            snprintf(p, sizeof(p), "%s\\Music\\Track%02d.ogg", g_dll_dir, i);
            memset(vf_buf, 0, sizeof(vf_buf));
            if (p_ov_fopen(p, vf_buf) == 0) {
                double dur = p_ov_time_total(vf_buf, -1);
                p_ov_clear(vf_buf);
                if (dur > 0.0) {
                    unsigned int ms = (unsigned int)(dur * 1000.0 + 0.5);
                    if (ms < 100) ms = 100;
                    strncpy(g_tracks[i].path, p, MAX_PATH - 1);
                    g_tracks[i].length_ms = ms;
                    g_tracks[i].pos_ms = pos_ms;
                    if (g_first_track < 0) g_first_track = i;
                    if (i == 1) g_num_tracks = 0;
                    g_num_tracks++;
                    g_last_track = i;
                    pos_ms += ms;
                    continue;
                }
            }
            g_tracks[i].pos_ms = pos_ms;
            pos_ms += 4000;
        }
    }

    if (!g_stop_ev) {
        g_stop_ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    }
    LeaveCriticalSection(&g_cs);
}

static void play_single_ogg(const char *path) {
    if (!g_vorbis_ok || !path || !path[0]) return;

    char vf_buf[2048];
    memset(vf_buf, 0, sizeof(vf_buf));
    if (p_ov_fopen(path, vf_buf) != 0) return;

    vorbis_info *vi = p_ov_info(vf_buf, -1);
    if (!vi || vi->channels <= 0 || vi->rate <= 0) {
        p_ov_clear(vf_buf);
        return;
    }

    WAVEFORMATEX fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.wFormatTag      = WAVE_FORMAT_PCM;
    fmt.nChannels       = (WORD)vi->channels;
    fmt.nSamplesPerSec  = (DWORD)vi->rate;
    fmt.wBitsPerSample  = 16;
    fmt.nBlockAlign     = fmt.nChannels * 2;
    fmt.nAvgBytesPerSec = fmt.nBlockAlign * fmt.nSamplesPerSec;

    HANDLE wave_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    HWAVEOUT hwo = NULL;
    if (fake_waveOutOpen(&hwo, WAVE_MAPPER, &fmt, (DWORD)(DWORD_PTR)wave_ev, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
        CloseHandle(wave_ev);
        p_ov_clear(vf_buf);
        return;
    }

    int chunk_bytes = (int)(fmt.nAvgBytesPerSec / 5); /* 200 ms chunks x 6 = 1.2s smooth buffer */
    chunk_bytes = (chunk_bytes + fmt.nBlockAlign - 1) & ~(fmt.nBlockAlign - 1);
    if (chunk_bytes < 8192) chunk_bytes = 8192;

    WAVEHDR hdrs[NUM_BUFS];
    char *bufs[NUM_BUFS];
    int in_use[NUM_BUFS];
    memset(hdrs, 0, sizeof(hdrs));
    for (int i = 0; i < NUM_BUFS; i++) {
        bufs[i] = (char *)malloc((size_t)chunk_bytes);
        in_use[i] = 0;
    }

    HANDLE waits[2] = { g_stop_ev, wave_ev };
    int eof = 0;

    while (!g_stop_req) {
        int active = 0;
        for (int i = 0; i < NUM_BUFS; i++) {
            if (in_use[i] && (hdrs[i].dwFlags & WHDR_DONE)) {
                fake_waveOutUnprepareHeader(hwo, &hdrs[i], sizeof(WAVEHDR));
                in_use[i] = 0;
            }
            if (!in_use[i] && !eof && !g_stop_req) {
                int pos = 0;
                int section = 0;
                while (pos < chunk_bytes && !g_stop_req) {
                    long r = p_ov_read(vf_buf, bufs[i] + pos, chunk_bytes - pos, 0, 2, 1, &section);
                    if (r == 0) {
                        eof = 1;
                        break;
                    }
                    if (r < 0) {
                        if (r == -131 /* OV_HOLE */) continue;
                        eof = 1;
                        break;
                    }
                    pos += (int)r;
                }
                if (pos > 0) {
                    LONG vol = g_volume;
                    if (vol < 100) {
                        short *s = (short *)bufs[i];
                        int n = pos / 2;
                        for (int k = 0; k < n; k++) {
                            s[k] = (short)((s[k] * vol) / 100);
                        }
                    }
                    memset(&hdrs[i], 0, sizeof(WAVEHDR));
                    hdrs[i].lpData = bufs[i];
                    hdrs[i].dwBufferLength = (DWORD)pos;
                    fake_waveOutPrepareHeader(hwo, &hdrs[i], sizeof(WAVEHDR));
                    fake_waveOutWrite(hwo, &hdrs[i], sizeof(WAVEHDR));
                    in_use[i] = 1;
                }
            }
            if (in_use[i]) active++;
        }

        if (eof && active == 0) break;
        DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 50);
        if (wr == WAIT_OBJECT_0) break;
    }

    fake_waveOutReset(hwo);
    for (int i = 0; i < NUM_BUFS; i++) {
        if (in_use[i]) {
            fake_waveOutUnprepareHeader(hwo, &hdrs[i], sizeof(WAVEHDR));
        }
        free(bufs[i]);
    }
    fake_waveOutClose(hwo);
    CloseHandle(wave_ev);
    p_ov_clear(vf_buf);
}

static DWORD WINAPI player_thread(LPVOID param) {
    int first = (int)((DWORD_PTR)param & 0xFFFF);
    int last  = (int)(((DWORD_PTR)param >> 16) & 0xFFFF);
    if (last < first) last = first;

    for (int t = first; t <= last && !g_stop_req; t++) {
        g_cur_track = t;
        if (t >= 1 && t < MAX_TRACKS && g_tracks[t].path[0]) {
            play_single_ogg(g_tracks[t].path);
        }
    }

    int stopped_early = (g_stop_req != 0);
    g_playing = 0;
    if (!stopped_early && g_notify && !g_paused) {
        HWND hwnd = g_notify_hwnd ? g_notify_hwnd : (HWND)0xFFFF;
        g_notify = 0;
        PostMessageA(hwnd, MM_MCINOTIFY, MCI_NOTIFY_SUCCESSFUL, MAGIC_DEVICEID);
    }
    return 0;
}

static void stop_player_locked(void) {
    HANDLE th = g_thread;
    g_thread = NULL;
    g_stop_req = 1;
    g_playing = 0;
    if (g_stop_ev) SetEvent(g_stop_ev);
    if (th) {
        LeaveCriticalSection(&g_cs);
        WaitForSingleObject(th, 2000);
        CloseHandle(th);
        EnterCriticalSection(&g_cs);
    }
}

static MCIERROR forward_mciSendCommandA(MCIDEVICEID id, UINT msg, DWORD_PTR fdw, DWORD_PTR param) {
    static MCIERROR (WINAPI *real_fn)(MCIDEVICEID, UINT, DWORD_PTR, DWORD_PTR) = NULL;
    if (!real_fn) {
        real_fn = (MCIERROR (WINAPI *)(MCIDEVICEID, UINT, DWORD_PTR, DWORD_PTR))
                  GetProcAddress(loadRealDLL(), "mciSendCommandA");
    }
    if (!real_fn) return MCIERR_UNRECOGNIZED_COMMAND;
    return real_fn(id, msg, fdw, param);
}

static MCIERROR forward_mciSendStringA(LPCSTR cmd, LPSTR ret, UINT cch, HWND cb) {
    static MCIERROR (WINAPI *real_fn)(LPCSTR, LPSTR, UINT, HWND) = NULL;
    if (!real_fn) {
        real_fn = (MCIERROR (WINAPI *)(LPCSTR, LPSTR, UINT, HWND))
                  GetProcAddress(loadRealDLL(), "mciSendStringA");
    }
    if (!real_fn) return MCIERR_UNRECOGNIZED_COMMAND;
    return real_fn(cmd, ret, cch, cb);
}

/*
 * Enable instant single-tap reload in Virtua Cop 1 PC (PPJDD.EXE).
 * By default PPJDD.EXE requires double-tapping Reload within 10 frames:
 *   80 7e 2b 00  cmp byte ptr [esi+2Bh], 0
 *   7f 06        jg  +6  (only reload on 2nd tap!)
 *   c6 46 2b 0a  mov byte ptr [esi+2Bh], 10
 *   eb 04        jmp +4
 *   c6 46 2c 01  mov byte ptr [esi+2Ch], 1
 * Changing 7f 06 -> eb 06 makes a single press of Reload trigger immediately
 * while keeping PPJDD.EXE unmodified on disk.
 */
static void patch_vcop_instant_reload(void) {
    static const unsigned char sig[16] = {
        0x80, 0x7e, 0x2b, 0x00, 0x7f, 0x06,
        0xc6, 0x46, 0x2b, 0x0a, 0xeb, 0x04,
        0xc6, 0x46, 0x2c, 0x01
    };
    unsigned char *base = (unsigned char *)GetModuleHandleA(NULL);
    if (!base) return;

    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;

    IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    int patched = 0;
    for (WORD s = 0; s < nt->FileHeader.NumberOfSections; s++, sec++) {
        if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        DWORD sz = sec->Misc.VirtualSize ? sec->Misc.VirtualSize : sec->SizeOfRawData;
        if (sz < sizeof(sig)) continue;
        unsigned char *start = base + sec->VirtualAddress;
        for (DWORD off = 0; off <= sz - sizeof(sig); off++) {
            unsigned char *p = start + off;
            if (p[0] == 0x80 && memcmp(p, sig, sizeof(sig)) == 0) {
                DWORD oldProt = 0;
                if (VirtualProtect(p, sizeof(sig), PAGE_EXECUTE_READWRITE, &oldProt)) {
                    p[4] = 0xeb; /* jg +6 -> jmp +6: instant 1-tap reload */
                    VirtualProtect(p, sizeof(sig), oldProt, &oldProt);
                    FlushInstructionCache(GetCurrentProcess(), p, sizeof(sig));
                    patched++;
                    fprintf(stderr, "[winmm] instant single-tap reload patched at %p\n", (void *)p);
                }
            }
        }
    }
    if (patched > 0) fflush(stderr);
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    (void)lpvReserved;
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_hinst = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
        InitializeCriticalSection(&g_cs);
        patch_vcop_instant_reload();
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        if (g_stop_ev) SetEvent(g_stop_ev);
        g_stop_req = 1;
    }
    return TRUE;
}

MCIERROR WINAPI fake_mciSendCommandA(MCIDEVICEID IDDevice, UINT uMsg, DWORD_PTR fdwCommand, DWORD_PTR dwParam) {
    if (uMsg == MCI_OPEN) {
        LPMCI_OPEN_PARMSA parms = (LPMCI_OPEN_PARMSA)dwParam;
        int is_cd = 0;
        if (parms) {
            if ((fdwCommand & MCI_OPEN_TYPE_ID) && LOWORD((DWORD_PTR)parms->lpstrDeviceType) == MCI_DEVTYPE_CD_AUDIO) {
                is_cd = 1;
            } else if ((fdwCommand & MCI_OPEN_TYPE) && !(fdwCommand & MCI_OPEN_TYPE_ID) &&
                       parms->lpstrDeviceType && _stricmp(parms->lpstrDeviceType, "cdaudio") == 0) {
                is_cd = 1;
            }
        }
        if (is_cd) {
            init_once();
            parms->wDeviceID = MAGIC_DEVICEID;
            return 0;
        }
        /* Non-cdaudio open (e.g., open320.avi / movie): forward to real winmm.dll */
        return forward_mciSendCommandA(IDDevice, uMsg, fdwCommand, dwParam);
    }

    if (uMsg == MCI_SYSINFO && dwParam) {
        LPMCI_SYSINFO_PARMSA parms = (LPMCI_SYSINFO_PARMSA)dwParam;
        if (IDDevice == MAGIC_DEVICEID || parms->wDeviceType == MCI_DEVTYPE_CD_AUDIO) {
            init_once();
            if (fdwCommand & MCI_SYSINFO_QUANTITY) {
                if (parms->lpstrReturn && parms->dwRetSize >= 2) strcpy(parms->lpstrReturn, "1");
                parms->dwNumber = 1;
                return 0;
            }
            if (fdwCommand & MCI_SYSINFO_NAME) {
                if (parms->lpstrReturn && parms->dwRetSize >= 8) strcpy(parms->lpstrReturn, "cdaudio");
                parms->dwNumber = MAGIC_DEVICEID;
                return 0;
            }
        }
        return forward_mciSendCommandA(IDDevice, uMsg, fdwCommand, dwParam);
    }

    /* Forward ALL non-cdaudio devices directly to real system winmm.dll */
    if (IDDevice != MAGIC_DEVICEID) {
        return forward_mciSendCommandA(IDDevice, uMsg, fdwCommand, dwParam);
    }

    init_once();
    EnterCriticalSection(&g_cs);

    if (uMsg == MCI_SET) {
        LPMCI_SET_PARMS parms = (LPMCI_SET_PARMS)dwParam;
        if (parms && (fdwCommand & MCI_SET_TIME_FORMAT)) {
            g_time_format = (int)parms->dwTimeFormat;
        }
        LeaveCriticalSection(&g_cs);
        return 0;
    }

    if (uMsg == MCI_CLOSE) {
        /* Original Win9x behavior: MCI_CLOSE closes handle without stopping music */
        LeaveCriticalSection(&g_cs);
        return 0;
    }

    if (uMsg == MCI_STOP) {
        stop_player_locked();
        g_paused = 0;
        g_cur_track = (g_first_track > 0) ? g_first_track : 1;
        LeaveCriticalSection(&g_cs);
        return 0;
    }

    if (uMsg == MCI_PAUSE) {
        stop_player_locked();
        g_paused = 1;
        LeaveCriticalSection(&g_cs);
        return 0;
    }

    if (uMsg == MCI_PLAY) {
        LPMCI_PLAY_PARMS parms = (LPMCI_PLAY_PARMS)dwParam;
        if (g_first_track < 0) {
            LeaveCriticalSection(&g_cs);
            return 0;
        }

        int first = g_play_first;
        int last  = g_play_last;

        if (parms && (fdwCommand & MCI_FROM)) {
            if (g_time_format == MCI_FORMAT_TMSF) {
                first = (int)MCI_TMSF_TRACK(parms->dwFrom);
            } else if (g_time_format == MCI_FORMAT_MILLISECONDS) {
                first = g_first_track;
                for (int i = g_first_track; i <= g_last_track; i++) {
                    if (g_tracks[i].path[0] && parms->dwFrom >= g_tracks[i].pos_ms &&
                        parms->dwFrom < g_tracks[i].pos_ms + g_tracks[i].length_ms) {
                        first = i;
                        break;
                    }
                }
            } else {
                first = (int)parms->dwFrom;
            }
            if (first < g_first_track) first = g_first_track;
            if (first > g_last_track)  first = g_last_track;
            last = g_last_track;
        }

        if (parms && (fdwCommand & MCI_TO)) {
            int to_tr = last;
            if (g_time_format == MCI_FORMAT_TMSF) {
                to_tr = (int)MCI_TMSF_TRACK(parms->dwTo);
                /* TMSF dwTo = start of next track -> play up to to_tr - 1 */
                if (MCI_TMSF_MINUTE(parms->dwTo) == 0 && MCI_TMSF_SECOND(parms->dwTo) == 0 &&
                    MCI_TMSF_FRAME(parms->dwTo) == 0 && to_tr > first) {
                    to_tr--;
                }
            } else if (g_time_format == MCI_FORMAT_MILLISECONDS) {
                to_tr = first;
                for (int i = first; i <= g_last_track; i++) {
                    if (g_tracks[i].pos_ms + g_tracks[i].length_ms >= parms->dwTo) {
                        to_tr = i;
                        break;
                    }
                }
            } else {
                to_tr = (int)parms->dwTo;
                if (to_tr > first) to_tr--;
            }
            if (to_tr < first) to_tr = first;
            if (to_tr > g_last_track) to_tr = g_last_track;
            last = to_tr;
        }

        g_play_first = first;
        g_play_last  = last;

        stop_player_locked();
        ResetEvent(g_stop_ev);
        g_stop_req = 0;
        g_paused = 0;
        g_playing = 1;
        g_notify = (fdwCommand & MCI_NOTIFY) ? 1 : 0;
        g_notify_hwnd = (parms && (fdwCommand & MCI_NOTIFY)) ? (HWND)(DWORD_PTR)parms->dwCallback : NULL;

        DWORD_PTR arg = ((DWORD_PTR)(unsigned short)first) | (((DWORD_PTR)(unsigned short)last) << 16);
        g_thread = CreateThread(NULL, 0, player_thread, (LPVOID)arg, 0, NULL);
        if (g_thread) SetThreadPriority(g_thread, THREAD_PRIORITY_ABOVE_NORMAL);
        LeaveCriticalSection(&g_cs);
        return 0;
    }

    if (uMsg == MCI_STATUS && dwParam) {
        LPMCI_STATUS_PARMS parms = (LPMCI_STATUS_PARMS)dwParam;
        parms->dwReturn = 0;

        if (fdwCommand & MCI_STATUS_ITEM) {
            switch (parms->dwItem) {
                case MCI_STATUS_LENGTH:
                    if (fdwCommand & MCI_TRACK) {
                        int t = (int)parms->dwTrack;
                        unsigned int ms = (t >= 1 && t < MAX_TRACKS) ? g_tracks[t].length_ms : 0;
                        if (g_time_format == MCI_FORMAT_MILLISECONDS) {
                            parms->dwReturn = ms;
                        } else {
                            unsigned int sec = (ms + 500) / 1000;
                            parms->dwReturn = MCI_MAKE_MSF(sec / 60, sec % 60, 0);
                        }
                    } else {
                        unsigned int total_ms = (g_last_track > 0)
                            ? (g_tracks[g_last_track].pos_ms + g_tracks[g_last_track].length_ms) : 0;
                        if (g_time_format == MCI_FORMAT_MILLISECONDS) {
                            parms->dwReturn = total_ms;
                        } else {
                            parms->dwReturn = MCI_MAKE_TMSF(g_last_track, 0, 0, 0);
                        }
                    }
                    break;
                case MCI_CDA_STATUS_TYPE_TRACK:
                    if (parms->dwTrack >= 1 && parms->dwTrack < MAX_TRACKS && g_tracks[parms->dwTrack].length_ms > 0) {
                        parms->dwReturn = MCI_CDA_TRACK_AUDIO;
                    } else {
                        parms->dwReturn = MCI_CDA_TRACK_OTHER;
                    }
                    break;
                case MCI_STATUS_MEDIA_PRESENT:
                case MCI_STATUS_READY:
                    parms->dwReturn = TRUE;
                    break;
                case MCI_STATUS_NUMBER_OF_TRACKS:
                    parms->dwReturn = (DWORD)g_num_tracks;
                    break;
                case MCI_STATUS_CURRENT_TRACK:
                    parms->dwReturn = (DWORD)g_cur_track;
                    break;
                case MCI_STATUS_POSITION:
                    if (fdwCommand & MCI_TRACK) {
                        int t = (int)parms->dwTrack;
                        unsigned int pms = (t >= 1 && t < MAX_TRACKS) ? g_tracks[t].pos_ms : 0;
                        parms->dwReturn = (g_time_format == MCI_FORMAT_MILLISECONDS)
                            ? pms : MCI_MAKE_TMSF(t, 0, 0, 0);
                    } else {
                        int t = g_cur_track;
                        unsigned int pms = (t >= 1 && t < MAX_TRACKS) ? g_tracks[t].pos_ms : 0;
                        parms->dwReturn = (g_time_format == MCI_FORMAT_MILLISECONDS)
                            ? pms : MCI_MAKE_TMSF(t, 0, 0, 0);
                    }
                    break;
                case MCI_STATUS_MODE:
                    parms->dwReturn = g_playing ? MCI_MODE_PLAY : MCI_MODE_STOP;
                    break;
                case MCI_STATUS_TIME_FORMAT:
                    parms->dwReturn = (DWORD)g_time_format;
                    break;
                default:
                    break;
            }
        }
        LeaveCriticalSection(&g_cs);
        return 0;
    }

    LeaveCriticalSection(&g_cs);
    return 0;
}

MCIERROR WINAPI fake_mciSendStringA(LPCSTR cmd, LPSTR ret, UINT cchReturn, HWND hwndCallback) {
    if (!cmd) return forward_mciSendStringA(cmd, ret, cchReturn, hwndCallback);

    char low[512];
    size_t i = 0;
    for (; cmd[i] && i < sizeof(low) - 1; i++) {
        low[i] = (char)tolower((unsigned char)cmd[i]);
    }
    low[i] = '\0';

    if (!strstr(low, "cdaudio")) {
        return forward_mciSendStringA(cmd, ret, cchReturn, hwndCallback);
    }

    init_once();
    if (strstr(low, "open ")) return 0;
    if (strstr(low, "close ")) return 0;
    if (strstr(low, "stop ")) {
        fake_mciSendCommandA(MAGIC_DEVICEID, MCI_STOP, 0, 0);
        return 0;
    }
    if (strstr(low, "pause ")) {
        fake_mciSendCommandA(MAGIC_DEVICEID, MCI_PAUSE, 0, 0);
        return 0;
    }
    if (strstr(low, "status ") && strstr(low, "number of tracks")) {
        if (ret && cchReturn > 0) snprintf(ret, cchReturn, "%d", g_num_tracks);
        return 0;
    }
    if (strstr(low, "status ") && strstr(low, "mode")) {
        if (ret && cchReturn > 0) snprintf(ret, cchReturn, "%s", g_playing ? "playing" : "stopped");
        return 0;
    }
    if (strstr(low, "play ")) {
        int from = -1, to = -1;
        MCI_PLAY_PARMS parms;
        memset(&parms, 0, sizeof(parms));
        if (sscanf(low, "play %*s from %d to %d", &from, &to) == 2) {
            parms.dwFrom = (DWORD)from;
            parms.dwTo = (DWORD)to;
            fake_mciSendCommandA(MAGIC_DEVICEID, MCI_PLAY, MCI_FROM | MCI_TO, (DWORD_PTR)&parms);
            return 0;
        }
        if (sscanf(low, "play %*s from %d", &from) == 1) {
            parms.dwFrom = (DWORD)from;
            fake_mciSendCommandA(MAGIC_DEVICEID, MCI_PLAY, MCI_FROM, (DWORD_PTR)&parms);
            return 0;
        }
    }
    return 0;
}

UINT WINAPI fake_auxGetNumDevs(void) {
    init_once();
    return 1;
}

MMRESULT WINAPI fake_auxGetDevCapsA(UINT_PTR uDeviceID, LPAUXCAPSA lpCaps, UINT cbCaps) {
    (void)uDeviceID;
    init_once();
    if (!lpCaps || cbCaps < sizeof(AUXCAPSA)) return MMSYSERR_INVALPARAM;
    memset(lpCaps, 0, sizeof(AUXCAPSA));
    lpCaps->wMid = 2;
    lpCaps->wPid = 401;
    lpCaps->vDriverVersion = 1;
    strcpy(lpCaps->szPname, "ogg-winmm virtual CD");
    lpCaps->wTechnology = AUXCAPS_CDAUDIO;
    lpCaps->dwSupport = AUXCAPS_VOLUME;
    return MMSYSERR_NOERROR;
}

MMRESULT WINAPI fake_auxGetVolume(UINT uDeviceID, LPDWORD lpdwVolume) {
    (void)uDeviceID;
    if (lpdwVolume) {
        WORD v = (WORD)((g_volume * 65535) / 100);
        *lpdwVolume = MAKELONG(v, v);
    }
    return MMSYSERR_NOERROR;
}

MMRESULT WINAPI fake_auxSetVolume(UINT uDeviceID, DWORD dwVolume) {
    (void)uDeviceID;
    WORD left = LOWORD(dwVolume);
    LONG v = (LONG)(((unsigned int)left * 100u + 32767u) / 65535u);
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    g_volume = v;
    return MMSYSERR_NOERROR;
}
