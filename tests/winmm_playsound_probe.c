/* winmm: PlaySoundA/W and sndPlaySoundA with files, WAVE resources (by name and number), memory
 * images and aliases; SND_ASYNC, SND_LOOP, SND_NOSTOP, SND_PURGE and PlaySound(NULL). The results
 * depend on whether there is an output device: a synchronous sound is played (TRUE, after its
 * length) with one and fails (FALSE) without one, as on Windows and Wine. Every sound is silent.
 * Built for x86 and x64 (tests/winmm_playsound.sh). */
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHK(c, ...) do { if (c) printf("ok   "); else { printf("FAIL "); fails++; } printf(__VA_ARGS__); printf("\n"); } while (0)

/* a silent 8 kHz 8-bit mono WAVE image of ms milliseconds */
static DWORD make_wave(BYTE *buf, DWORD ms)
{
    DWORD n = 8 * ms;
    memcpy(buf, "RIFF", 4);
    DWORD riff = 36 + n;
    memcpy(buf + 4, &riff, 4);
    memcpy(buf + 8, "WAVEfmt ", 8);
    DWORD fl = 16;
    memcpy(buf + 16, &fl, 4);
    PCMWAVEFORMAT f = {{WAVE_FORMAT_PCM, 1, 8000, 8000, 1}, 8};
    memcpy(buf + 20, &f, 16);
    memcpy(buf + 36, "data", 4);
    memcpy(buf + 40, &n, 4);
    memset(buf + 44, 0x80, n);
    return 44 + n;
}

static BYTE wave[44 + 8 * 400];

int main(void)
{
    int dev = waveOutGetNumDevs() > 0;
    printf("     output devices: %u\n", waveOutGetNumDevs());
    DWORD len = make_wave(wave, 300);
    HANDLE f = CreateFileA("tone.wav", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD wr;
    WriteFile(f, wave, len, &wr, NULL);
    CloseHandle(f);

    CHK(PlaySoundA(NULL, NULL, 0), "PlaySound(NULL) stops nothing: TRUE");
    DWORD t0 = GetTickCount();
    BOOL r = PlaySoundA("tone.wav", NULL, SND_FILENAME | SND_NODEFAULT | SND_SYNC);
    DWORD dt = GetTickCount() - t0;
    CHK(r == dev, "SND_FILENAME sync: %d", r);
    if (dev)
        CHK(dt >= 250, "a synchronous sound returns after it played (%lu ms)", (unsigned long)dt);
    CHK(PlaySoundA("tone", NULL, SND_FILENAME | SND_NODEFAULT) == dev, "a file name without .wav is found");
    CHK(!PlaySoundA("missing.wav", NULL, SND_FILENAME | SND_NODEFAULT), "missing file: FALSE");
    CHK(PlaySoundW(L"tone.wav", NULL, SND_FILENAME | SND_NODEFAULT) == dev, "PlaySoundW SND_FILENAME");
    CHK(PlaySoundA("tone.wav", NULL, SND_NODEFAULT) == dev, "no type flag: an alias, then a file");

    DWORD slen = make_wave(wave, 20);
    CHK(PlaySoundA((LPCSTR)wave, NULL, SND_MEMORY | SND_NODEFAULT) == dev, "SND_MEMORY sync");
    static const char junk[64] = "not a RIFF image";
    CHK(!PlaySoundA(junk, NULL, SND_MEMORY | SND_NODEFAULT), "SND_MEMORY of junk: FALSE");
    (void)slen;

    HMODULE self = GetModuleHandleA(NULL);
    CHK(PlaySoundA("TONE", self, SND_RESOURCE | SND_NODEFAULT) == dev, "SND_RESOURCE by name");
    CHK(PlaySoundW(L"tone", NULL, SND_RESOURCE | SND_NODEFAULT) == dev, "SND_RESOURCE by name, W, no case, NULL module");
    CHK(PlaySoundA(MAKEINTRESOURCEA(7), self, SND_RESOURCE | SND_NODEFAULT) == dev, "SND_RESOURCE by number");
    CHK(!PlaySoundA("NOSUCH", self, SND_RESOURCE | SND_NODEFAULT), "missing resource: FALSE");

    CHK(!PlaySoundA("AnywinNoSuchAlias", NULL, SND_ALIAS | SND_NODEFAULT), "unknown alias: FALSE");
    CHK(sndPlaySoundA("tone.wav", SND_SYNC | SND_NODEFAULT) == dev, "sndPlaySoundA");

    /* asynchronous calls succeed at once */
    CHK(PlaySoundA("missing.wav", NULL, SND_FILENAME | SND_ASYNC | SND_NODEFAULT), "SND_ASYNC of a missing file: TRUE");
    t0 = GetTickCount();
    CHK(PlaySoundA("tone.wav", NULL, SND_FILENAME | SND_ASYNC | SND_LOOP | SND_NODEFAULT), "SND_ASYNC | SND_LOOP");
    CHK(GetTickCount() - t0 < 250, "SND_ASYNC returns at once");
    if (dev) {
        Sleep(700); /* still looping after more than two plays */
        CHK(!PlaySoundA("tone.wav", NULL, SND_FILENAME | SND_ASYNC | SND_NOSTOP | SND_NODEFAULT), "SND_NOSTOP while a sound loops: FALSE");
    }
    CHK(PlaySoundA(NULL, NULL, 0), "PlaySound(NULL) stops it");
    CHK(PlaySoundA("tone.wav", NULL, SND_FILENAME | SND_ASYNC | SND_NOSTOP | SND_NODEFAULT), "SND_NOSTOP once stopped: TRUE");
    CHK(PlaySoundA("tone.wav", NULL, SND_PURGE), "SND_PURGE");
    t0 = GetTickCount();
    CHK(PlaySoundA("tone.wav", NULL, SND_FILENAME | SND_NODEFAULT) == dev, "a sync sound after an async one");
    printf("winmm_playsound: %d failures\n", fails);
    return fails != 0;
}
