#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <string.h>

typedef MCIERROR (WINAPI *fn_mciSendCommandA)(MCIDEVICEID, UINT, DWORD_PTR, DWORD_PTR);
typedef BOOL (WINAPI *fn_mciGetErrorStringA)(MCIERROR, LPSTR, UINT);

/* Put the exact 16-byte PPJDD.EXE double-tap sequence inside .text so we prove winmm.dll patches it live! */
__attribute__((section(".text"), used))
static unsigned char fake_vcop_reload_site[16] = {
    0x80, 0x7e, 0x2b, 0x00, 0x7f, 0x06,
    0xc6, 0x46, 0x2b, 0x0a, 0xeb, 0x04,
    0xc6, 0x46, 0x2c, 0x01
};

int main(void) {
    printf("Before LoadLibrary: site[4]=0x%02x (expect 0x7f)\n", fake_vcop_reload_site[4]);
    const char *dll = "C:\\Users\\lpriy\\.gemini\\antigravity\\scratch\\virtuacop-portmaster\\dist\\virtuacop\\gamedata\\winmm.dll";
    HMODULE h = LoadLibraryExA(dll, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!h) { printf("FAIL LoadLibrary winmm.dll err=%lu\n", GetLastError()); return 1; }
    printf("After  LoadLibrary: site[4]=0x%02x (expect 0xeb)\n", fake_vcop_reload_site[4]);
    if (fake_vcop_reload_site[4] != 0xeb) { printf("FAIL reload patch did not fire!\n"); return 9; }
    char mp[MAX_PATH] = {0};
    GetModuleFileNameA(h, mp, sizeof(mp));
    printf("Loaded winmm.dll = %s\n", mp);

    fn_mciSendCommandA mciCmd = (fn_mciSendCommandA)GetProcAddress(h, "mciSendCommandA");
    fn_mciGetErrorStringA mciErr = (fn_mciGetErrorStringA)GetProcAddress(h, "mciGetErrorStringA");

    /* 1. CD Audio */
    MCI_OPEN_PARMSA op;
    memset(&op, 0, sizeof(op));
    op.lpstrDeviceType = "cdaudio";
    MCIERROR e = mciCmd(0, MCI_OPEN, MCI_OPEN_TYPE, (DWORD_PTR)&op);
    printf("CD MCI_OPEN err=%lu dev=0x%x\n", (unsigned long)e, op.wDeviceID);

    MCI_SET_PARMS sp = {0};
    sp.dwTimeFormat = MCI_FORMAT_MILLISECONDS;
    mciCmd(op.wDeviceID, MCI_SET, MCI_SET_TIME_FORMAT, (DWORD_PTR)&sp);

    MCI_STATUS_PARMS st = {0};
    st.dwItem = MCI_STATUS_NUMBER_OF_TRACKS;
    mciCmd(op.wDeviceID, MCI_STATUS, MCI_STATUS_ITEM, (DWORD_PTR)&st);
    printf("CD numTracks=%lu\n", (unsigned long)st.dwReturn);

    int ok_tracks = 0;
    for (int t = 2; t <= 19; t++) {
        memset(&st, 0, sizeof(st));
        st.dwItem = MCI_STATUS_LENGTH;
        st.dwTrack = (DWORD)t;
        mciCmd(op.wDeviceID, MCI_STATUS, MCI_STATUS_ITEM | MCI_TRACK, (DWORD_PTR)&st);
        printf("  Track%02d: %lu ms\n", t, (unsigned long)st.dwReturn);
        if (st.dwReturn > 0) ok_tracks++;
    }
    printf("CD tracks OK: %d/18\n", ok_tracks);

    /* 2. AVI open without SHAREABLE */
    MCI_OPEN_PARMSA aop;
    memset(&aop, 0, sizeof(aop));
    aop.lpstrElementName = "OPEN320.AVI";
    aop.lpstrAlias = "movie";
    e = mciCmd(0, MCI_OPEN, MCI_OPEN_ELEMENT | MCI_OPEN_ALIAS, (DWORD_PTR)&aop);
    char eb[256] = {0};
    if (e) mciErr(e, eb, sizeof(eb));
    printf("AVI MCI_OPEN (no shareable) err=%lu dev=0x%x (%s)\n", (unsigned long)e, aop.wDeviceID, eb);
    if (e == 0 && aop.wDeviceID) {
        MCI_GENERIC_PARMS gp = {0};
        mciCmd(aop.wDeviceID, MCI_CLOSE, 0, (DWORD_PTR)&gp);
    }

    /* 3. AVI open with explicit avivideo type */
    memset(&aop, 0, sizeof(aop));
    aop.lpstrDeviceType = "avivideo";
    aop.lpstrElementName = "OPEN320.AVI";
    aop.lpstrAlias = "movie2";
    e = mciCmd(0, MCI_OPEN, MCI_OPEN_TYPE | MCI_OPEN_ELEMENT | MCI_OPEN_ALIAS, (DWORD_PTR)&aop);
    memset(eb, 0, sizeof(eb));
    if (e) mciErr(e, eb, sizeof(eb));
    printf("AVI MCI_OPEN (avivideo) err=%lu dev=0x%x (%s)\n", (unsigned long)e, aop.wDeviceID, eb);
    if (e == 0 && aop.wDeviceID) {
        MCI_GENERIC_PARMS gp = {0};
        mciCmd(aop.wDeviceID, MCI_CLOSE, 0, (DWORD_PTR)&gp);
    }

    MCI_GENERIC_PARMS gp = {0};
    mciCmd(op.wDeviceID, MCI_CLOSE, 0, (DWORD_PTR)&gp);
    return (ok_tracks == 18 && e == 0) ? 0 : 1;
}
