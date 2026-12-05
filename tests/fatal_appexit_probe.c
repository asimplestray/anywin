/* FatalAppExitA / FatalAppExitW: the message goes to stderr and the process exits with code 255.
 * Usage: fatal_appexit_probe [w]   ("w" calls the wide form). Not a pass/fail probe by itself: the
 * test script checks the exit code and the stderr text. */
#include <windows.h>
#include <string.h>

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "w") == 0) {
        FatalAppExitW(0, L"anywin fatal wide message");
        return 0;
    }
    FatalAppExitA(0, "anywin fatal ansi message");
    return 0;
}
