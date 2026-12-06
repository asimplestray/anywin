/* Probe for the console output and synthetic-input calls on a real terminal: title, cursor
 * info/position, FillConsoleOutput*, WriteConsoleInputW, PeekConsoleInputA/W, ReadConsoleInputW and
 * the pending event count. It is run on a pseudo-terminal by core_console_io.sh; without a console every call would
 * fail with ERROR_INVALID_HANDLE (which the non-console probes check). */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c, msg)                                                                                      \
    do {                                                                                                   \
        if (c)                                                                                             \
            printf("ok %s\n", msg);                                                                        \
        else {                                                                                             \
            printf("FAIL %s (err %lu)\n", msg, (unsigned long)GetLastError());                             \
            fails++;                                                                                       \
        }                                                                                                  \
    } while (0)

int main(void)
{
    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE), hout = GetStdHandle(STD_OUTPUT_HANDLE);
    WCHAR title[128];
    DWORD n = GetConsoleTitleW(title, 128);
    CHECK(n > 0 && title[0], "GetConsoleTitleW initial");
    CHECK(SetConsoleTitleW(L"anywin console io"), "SetConsoleTitleW");
    n = GetConsoleTitleW(title, 128);
    CHECK(n > 0 && wcscmp(title, L"anywin console io") == 0, "GetConsoleTitleW round trip");

    CONSOLE_CURSOR_INFO ci;
    memset(&ci, 0, sizeof ci);
    CHECK(GetConsoleCursorInfo(hout, &ci), "GetConsoleCursorInfo");
    CHECK(ci.dwSize == 25 && ci.bVisible, "cursor defaults");
    ci.dwSize = 10;
    ci.bVisible = FALSE;
    CHECK(SetConsoleCursorInfo(hout, &ci), "SetConsoleCursorInfo");
    ci.dwSize = 0;
    ci.bVisible = TRUE;
    CHECK(GetConsoleCursorInfo(hout, &ci) && ci.dwSize == 10 && !ci.bVisible, "cursor info reads back");
    ci.dwSize = 25;
    ci.bVisible = TRUE;
    CHECK(SetConsoleCursorInfo(hout, &ci), "restore cursor");

    COORD pos = {5, 3};
    CHECK(SetConsoleCursorPosition(hout, pos), "SetConsoleCursorPosition");
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    memset(&csbi, 0, sizeof csbi);
    CHECK(GetConsoleScreenBufferInfo(hout, &csbi) && csbi.dwCursorPosition.X == 5 && csbi.dwCursorPosition.Y == 3,
          "GetConsoleScreenBufferInfo cursor");

    INPUT_RECORD rec[2];
    memset(rec, 0, sizeof rec);
    rec[0].EventType = KEY_EVENT;
    rec[0].Event.KeyEvent.bKeyDown = TRUE;
    rec[0].Event.KeyEvent.wRepeatCount = 1;
    rec[0].Event.KeyEvent.wVirtualKeyCode = 'Q';
    rec[0].Event.KeyEvent.uChar.UnicodeChar = L'q';
    rec[1] = rec[0];
    rec[1].Event.KeyEvent.bKeyDown = FALSE;
    DWORD written = 0;
    CHECK(WriteConsoleInputW(hin, rec, 2, &written) && written == 2, "WriteConsoleInputW");
    DWORD pending = 0;
    CHECK(GetNumberOfConsoleInputEvents(hin, &pending) && pending >= 2, "GetNumberOfConsoleInputEvents");
    INPUT_RECORD got[4];
    DWORD gotn = 0;
    /* a peek shows the records without consuming them: the count stays, a second peek and the read
     * return the same records */
    memset(got, 0, sizeof got);
    CHECK(PeekConsoleInputW(hin, got, 4, &gotn) && gotn == 2 && got[0].Event.KeyEvent.bKeyDown &&
              got[0].Event.KeyEvent.wVirtualKeyCode == 'Q' && !got[1].Event.KeyEvent.bKeyDown,
          "PeekConsoleInputW");
    gotn = 0;
    CHECK(PeekConsoleInputA(hin, got, 1, &gotn) && gotn == 1 && got[0].Event.KeyEvent.bKeyDown,
          "PeekConsoleInputA one record");
    pending = 0;
    CHECK(GetNumberOfConsoleInputEvents(hin, &pending) && pending >= 2, "peeked records still pending");
    gotn = 0;
    memset(got, 0, sizeof got);
    CHECK(ReadConsoleInputW(hin, got, 4, &gotn) && gotn == 2, "ReadConsoleInputW");
    CHECK(got[0].EventType == KEY_EVENT && got[0].Event.KeyEvent.bKeyDown &&
              got[0].Event.KeyEvent.wVirtualKeyCode == 'Q' && got[0].Event.KeyEvent.uChar.UnicodeChar == L'q',
          "synthetic key down record");
    CHECK(!got[1].Event.KeyEvent.bKeyDown, "synthetic key up record");

    DWORD filled = 0;
    CHECK(FillConsoleOutputCharacterW(hout, L'Z', 3, (COORD){0, 0}, &filled) && filled == 3,
          "FillConsoleOutputCharacterW");
    CHECK(FillConsoleOutputAttribute(hout, FOREGROUND_GREEN, 3, (COORD){0, 0}, &filled) && filled == 3,
          "FillConsoleOutputAttribute");

    printf("console_io_probe: %s (%d failures)\n", fails ? "FAIL" : "ok", fails);
    return fails ? 1 : 0;
}
