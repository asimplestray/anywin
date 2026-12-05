/* kernel32: console input records, flushing the input buffer and console control events.
 *
 * Console input is a terminal on stdin. ReadConsoleInputA turns the bytes the terminal delivers into
 * KEY_EVENT records (a key-down and a key-up per key, escape sequences for the cursor and editing
 * keys); handles that are not a terminal fail with ERROR_INVALID_HANDLE as a redirected stdin does on
 * Windows. Other event types (mouse, window size) are never produced.
 *
 * SetConsoleCtrlHandler routes SIGINT (CTRL_C_EVENT), SIGQUIT (CTRL_BREAK_EVENT), SIGHUP
 * (CTRL_CLOSE_EVENT) and SIGTERM (CTRL_SHUTDOWN_EVENT) to the registered handlers on a dedicated
 * thread, newest handler first, until one returns TRUE. An event no handler takes goes to the
 * disposition that was in place before the first handler was added (for example a CRT signal()
 * handler), and otherwise ends the process with STATUS_CONTROL_C_EXIT. Registering a handler after
 * the CRT's signal() replaces the CRT's disposition for the signals above; a later signal() call
 * replaces it again. */
#include "aw.h"
#include "k32.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#define ERR_INVALID_HANDLE 6
#define ERR_INVALID_PARAMETER 87
#define ERR_NOT_ENOUGH_MEMORY 8

#define STATUS_CONTROL_C_EXIT 0xC000013Au

BOOL WINAPI __aw_kernel32_CloseHandle(HANDLE h);
HANDLE WINAPI __aw_kernel32_CreateThread(void *sa, SIZE_T stack, THREADPROC proc, void *arg, DWORD flags, DWORD *tid);
void WINAPI __aw_kernel32_ExitProcess(UINT code);

static DWORD fail(DWORD e)
{
    aw_set_last_error(e);
    return 0;
}

/* the console input buffer: stdin when it is a terminal (or any terminal opened for reading) */
static int console_in_fd(HANDLE h)
{
    aw_object *o = aw_handle_get(h, H_FILE);
    if (!o) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return -1;
    }
    int fd = aw_obj_fd(o), kind = *aw_obj_console(o);
    if (fd < 0 || kind == 1 || (kind != 2 && !isatty(fd))) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return -1;
    }
    return fd;
}

/* ---- INPUT_RECORD / KEY_EVENT_RECORD (20 bytes): type at 0, bKeyDown 4, repeat 8, vk 10, scan 12,
 * char 14, control keys 16 ---- */
typedef struct {
    WORD type;
    WORD pad;
    LONG down;
    WORD repeat, vk, scan, ch;
    DWORD ctrl;
} KEY_REC;

#define KEY_EVENT 1
#define SHIFT_PRESSED 0x10
#define LEFT_CTRL_PRESSED 0x08
#define ENHANCED_KEY 0x100

static pthread_mutex_t in_lock = PTHREAD_MUTEX_INITIALIZER;
static KEY_REC pending_up;
static int have_up;

/* records written by WriteConsoleInputW: they are returned before any terminal input */
struct synth_rec {
    struct synth_rec *next;
    KEY_REC rec;
};
static struct synth_rec *synth_head, *synth_tail;
static DWORD synth_count;

/* records PeekConsoleInputA has seen but nobody consumed yet, in the order a read returns them:
 * ReadConsoleInputA takes them first, so a peeked event is neither lost nor reordered */
static struct synth_rec *peek_head, *peek_tail;
static DWORD peek_count;

DWORD aw_console_input_events(void)
{
    pthread_mutex_lock(&in_lock);
    DWORD n = peek_count + synth_count + (have_up ? 1 : 0);
    pthread_mutex_unlock(&in_lock);
    return n;
}

static int next_byte(int fd, int block)
{
    for (;;) {
        if (!block) {
            int n = 0;
            if (ioctl(fd, FIONREAD, &n) != 0 || n <= 0)
                return -1;
        }
        unsigned char c;
        ssize_t r = read(fd, &c, 1);
        if (r < 0 && errno == EINTR)
            continue;
        return r == 1 ? c : -1;
    }
}

static WORD oem_vk(int c)
{
    switch (c) {
    case ',': return 0xBC;
    case '-': return 0xBD;
    case '.': return 0xBE;
    case '/': return 0xBF;
    case ';': return 0xBA;
    case '=': return 0xBB;
    case '`': return 0xC0;
    case '[': return 0xDB;
    case '\\': return 0xDC;
    case ']': return 0xDD;
    case '\'': return 0xDE;
    }
    return 0;
}

/* Fills one key-down record for the byte c (reading the rest of an escape sequence from fd when c
 * is ESC and more input is already waiting). */
static void key_from_byte(int fd, int c, KEY_REC *k)
{
    memset(k, 0, sizeof *k);
    k->type = KEY_EVENT;
    k->down = 1;
    k->repeat = 1;
    k->ch = (WORD)c;
    if (c == 0x1B) {
        int b = next_byte(fd, 0);
        if (b == '[' || b == 'O') {
            int f = next_byte(fd, 0), num = 0;
            while (f >= '0' && f <= '9') {
                num = num * 10 + (f - '0');
                f = next_byte(fd, 0);
            }
            WORD vk = 0, scan = 0;
            switch (f) {
            case 'A': vk = 0x26; scan = 0x48; break;
            case 'B': vk = 0x28; scan = 0x50; break;
            case 'C': vk = 0x27; scan = 0x4D; break;
            case 'D': vk = 0x25; scan = 0x4B; break;
            case 'H': vk = 0x24; scan = 0x47; break;
            case 'F': vk = 0x23; scan = 0x4F; break;
            case '~':
                switch (num) {
                case 1: case 7: vk = 0x24; scan = 0x47; break;
                case 2: vk = 0x2D; scan = 0x52; break;
                case 3: vk = 0x2E; scan = 0x53; break;
                case 4: case 8: vk = 0x23; scan = 0x4F; break;
                case 5: vk = 0x21; scan = 0x49; break;
                case 6: vk = 0x22; scan = 0x51; break;
                }
                break;
            }
            k->ch = 0;
            k->vk = vk;
            k->scan = scan;
            k->ctrl = ENHANCED_KEY;
            return;
        }
        k->vk = 0x1B;
        k->scan = 0x01;
        if (b >= 0) /* Alt+key: ESC followed by the key (not modelled): report the key itself */
            key_from_byte(fd, b, k);
        return;
    }
    if (c == '\n' || c == '\r') {
        k->ch = '\r';
        k->vk = 0x0D;
        k->scan = 0x1C;
    } else if (c == 0x7F || c == 0x08) {
        k->ch = 0x08;
        k->vk = 0x08;
        k->scan = 0x0E;
    } else if (c == '\t') {
        k->vk = 0x09;
        k->scan = 0x0F;
    } else if (c == ' ') {
        k->vk = 0x20;
        k->scan = 0x39;
    } else if (c >= 1 && c <= 26) { /* Ctrl+letter */
        k->vk = (WORD)('A' + c - 1);
        k->ctrl = LEFT_CTRL_PRESSED;
    } else if (c >= 'a' && c <= 'z') {
        k->vk = (WORD)(c - 32);
    } else if (c >= 'A' && c <= 'Z') {
        k->vk = (WORD)c;
        k->ctrl = SHIFT_PRESSED;
    } else if (c >= '0' && c <= '9') {
        k->vk = (WORD)c;
    } else {
        k->vk = oem_vk(c);
    }
}

API(kernel32, BOOL, ReadConsoleInputA, (HANDLE h, KEY_REC *buf, DWORD len, DWORD *nread))
{
    if (nread)
        *nread = 0;
    int fd = console_in_fd(h);
    if (fd < 0)
        return FALSE;
    if (!buf || !nread || !len)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    DWORD n = 0;
    pthread_mutex_lock(&in_lock);
    while (n < len && peek_head) { /* what a peek read but the caller did not consume */
        struct synth_rec *s = peek_head;
        peek_head = s->next;
        if (!peek_head)
            peek_tail = NULL;
        peek_count--;
        buf[n++] = s->rec;
        free(s);
    }
    while (n < len && synth_head) {
        struct synth_rec *s = synth_head;
        synth_head = s->next;
        if (!synth_head)
            synth_tail = NULL;
        synth_count--;
        buf[n++] = s->rec;
        free(s);
    }
    while (n < len) {
        if (have_up) {
            buf[n++] = pending_up;
            have_up = 0;
            continue;
        }
        int c = next_byte(fd, n == 0); /* block only until the first event */
        if (c < 0) {
            if (n == 0) { /* end of input or a read error */
                pthread_mutex_unlock(&in_lock);
                return fail(ERR_INVALID_HANDLE), FALSE;
            }
            break;
        }
        key_from_byte(fd, c, &buf[n]);
        pending_up = buf[n++];
        pending_up.down = 0;
        have_up = 1;
    }
    pthread_mutex_unlock(&in_lock);
    *nread = n;
    return TRUE;
}

/* append a record to the peek queue; in_lock held */
static int peek_push(const KEY_REC *r)
{
    struct synth_rec *s = malloc(sizeof *s);
    if (!s)
        return 0;
    s->rec = *r;
    s->next = NULL;
    if (peek_tail)
        peek_tail->next = s;
    else
        peek_head = s;
    peek_tail = s;
    peek_count++;
    return 1;
}

/* Like ReadConsoleInputA without consuming. Everything a read would return before new terminal
 * input (the WriteConsoleInput records, the release of the last key) moves to the peek queue, in
 * that order; the terminal is then read only while bytes are waiting (FIONREAD), each byte giving
 * its press and release records. The peek queue thus holds the events in read order, and the call
 * never blocks: with nothing waiting it returns TRUE with no record. */
API(kernel32, BOOL, PeekConsoleInputA, (HANDLE h, KEY_REC *buf, DWORD len, DWORD *nread))
{
    if (nread)
        *nread = 0;
    int fd = console_in_fd(h);
    if (fd < 0)
        return FALSE;
    if (!buf || !nread)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    pthread_mutex_lock(&in_lock);
    while (synth_head) {
        struct synth_rec *s = synth_head;
        synth_head = s->next;
        synth_count--;
        s->next = NULL;
        if (peek_tail)
            peek_tail->next = s;
        else
            peek_head = s;
        peek_tail = s;
        peek_count++;
    }
    synth_tail = NULL;
    if (have_up && peek_push(&pending_up))
        have_up = 0;
    while (peek_count < len) {
        int c = next_byte(fd, 0);
        if (c < 0)
            break;
        KEY_REC r;
        key_from_byte(fd, c, &r);
        KEY_REC up = r;
        up.down = 0;
        if (!peek_push(&r))
            break; /* out of memory: this key is dropped, as a failed read would drop it */
        if (!peek_push(&up)) {
            pending_up = up; /* the release still follows the press */
            have_up = 1;
            break;
        }
    }
    DWORD n = 0;
    for (const struct synth_rec *s = peek_head; s && n < len; s = s->next)
        buf[n++] = s->rec;
    pthread_mutex_unlock(&in_lock);
    *nread = n;
    return TRUE;
}

API(kernel32, BOOL, PeekConsoleInputW, (HANDLE h, KEY_REC *buf, DWORD len, DWORD *nread))
{
    return __aw_kernel32_PeekConsoleInputA(h, buf, len, nread);
}

API(kernel32, BOOL, FlushConsoleInputBuffer, (HANDLE h))
{
    int fd = console_in_fd(h);
    if (fd < 0)
        return FALSE;
    pthread_mutex_lock(&in_lock);
    have_up = 0;
    while (peek_head) { /* peeked input is input still in the buffer */
        struct synth_rec *s = peek_head;
        peek_head = s->next;
        free(s);
    }
    peek_tail = NULL;
    peek_count = 0;
    while (synth_head) { /* and so are the WriteConsoleInput records */
        struct synth_rec *s = synth_head;
        synth_head = s->next;
        free(s);
    }
    synth_tail = NULL;
    synth_count = 0;
    pthread_mutex_unlock(&in_lock);
    tcflush(fd, TCIFLUSH);
    return TRUE;
}

/* ---- control events ---- */
typedef BOOL(WINAPI *CTRL_HANDLER)(DWORD);

#define MAX_CTRL_HANDLERS 64
static pthread_mutex_t ctrl_lock = PTHREAD_MUTEX_INITIALIZER;
static CTRL_HANDLER handlers[MAX_CTRL_HANDLERS];
static int nhandlers;
static int ignore_ctrl_c;
static int installed;
static int ctrl_pipe[2] = {-1, -1};
static int ctrl_thread_started;

static const struct { int sig; DWORD event; } sigmap[] = {
    {SIGINT, 0}, {SIGQUIT, 1}, {SIGHUP, 2}, {SIGTERM, 6}};
static struct sigaction prev[4];

static void on_signal(int sig)
{
    int saved = errno;
    unsigned char c = (unsigned char)sig;
    ssize_t r = write(ctrl_pipe[1], &c, 1);
    (void)r;
    errno = saved;
}

static void dispatch(int sig)
{
    DWORD event = 0;
    int idx = -1;
    for (int i = 0; i < 4; i++)
        if (sigmap[i].sig == sig) {
            event = sigmap[i].event;
            idx = i;
        }
    if (idx < 0)
        return;
    CTRL_HANDLER list[MAX_CTRL_HANDLERS];
    pthread_mutex_lock(&ctrl_lock);
    int n = nhandlers, ign = ignore_ctrl_c;
    memcpy(list, handlers, sizeof list);
    struct sigaction old = prev[idx];
    int was = installed;
    pthread_mutex_unlock(&ctrl_lock);
    if (event == 0 && ign)
        return;
    for (int i = n - 1; i >= 0; i--)
        if (list[i](event))
            return;
    /* nobody handled it: the disposition from before the first handler, else terminate */
    if (was && (old.sa_flags & SA_SIGINFO) == 0 && old.sa_handler != SIG_DFL && old.sa_handler != SIG_IGN) {
        old.sa_handler(sig);
        return;
    }
    if (was && old.sa_handler == SIG_IGN)
        return;
    __aw_kernel32_ExitProcess(STATUS_CONTROL_C_EXIT);
}

static DWORD WINAPI ctrl_thread(void *arg)
{
    (void)arg;
    for (;;) {
        unsigned char c;
        ssize_t r = read(ctrl_pipe[0], &c, 1);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return 0;
        dispatch(c);
    }
}

/* called with ctrl_lock held */
static int start_dispatcher(void)
{
    if (ctrl_thread_started)
        return 0;
    if (pipe2(ctrl_pipe, O_CLOEXEC) != 0)
        return -1;
    HANDLE t = __aw_kernel32_CreateThread(NULL, 0, ctrl_thread, NULL, 0, NULL);
    if (!t) {
        close(ctrl_pipe[0]);
        close(ctrl_pipe[1]);
        ctrl_pipe[0] = ctrl_pipe[1] = -1;
        return -1;
    }
    __aw_kernel32_CloseHandle(t);
    ctrl_thread_started = 1;
    return 0;
}

static void install_signals(void)
{
    if (installed)
        return;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    for (int i = 0; i < 4; i++)
        sigaction(sigmap[i].sig, &sa, &prev[i]);
    installed = 1;
}

static void restore_signals(void)
{
    if (!installed)
        return;
    for (int i = 0; i < 4; i++)
        sigaction(sigmap[i].sig, &prev[i], NULL);
    installed = 0;
}

/* handler == NULL: Add makes the process ignore CTRL_C_EVENT, !Add makes it handle it again.
 * Otherwise Add registers the routine and !Add removes the most recent registration of it. */
API(kernel32, BOOL, SetConsoleCtrlHandler, (CTRL_HANDLER handler, BOOL add))
{
    BOOL ok = TRUE;
    pthread_mutex_lock(&ctrl_lock);
    if (!handler) {
        if (add && start_dispatcher() != 0) {
            ok = FALSE;
            aw_set_last_error(ERR_NOT_ENOUGH_MEMORY);
        } else {
            ignore_ctrl_c = add ? 1 : 0;
            if (add)
                install_signals();
            else if (!nhandlers)
                restore_signals();
        }
    } else if (add) {
        if (nhandlers >= MAX_CTRL_HANDLERS) {
            ok = FALSE;
            aw_set_last_error(ERR_NOT_ENOUGH_MEMORY);
        } else if (start_dispatcher() != 0) {
            ok = FALSE;
            aw_set_last_error(ERR_NOT_ENOUGH_MEMORY);
        } else {
            handlers[nhandlers++] = handler;
            install_signals();
        }
    } else {
        int found = -1;
        for (int i = nhandlers - 1; i >= 0; i--)
            if (handlers[i] == handler) {
                found = i;
                break;
            }
        if (found < 0) {
            ok = FALSE;
            aw_set_last_error(ERR_INVALID_PARAMETER);
        } else {
            memmove(&handlers[found], &handlers[found + 1], (size_t)(nhandlers - found - 1) * sizeof handlers[0]);
            nhandlers--;
            if (!nhandlers && !ignore_ctrl_c)
                restore_signals();
        }
    }
    pthread_mutex_unlock(&ctrl_lock);
    return ok;
}

/* ---- console output: title, cursor, fills ------------------------------------------------
 * There is one screen buffer, the terminal. The title and cursor are kept here and written to the
 * terminal with the standard ANSI sequences; the console handle's descriptor is used when it is a
 * terminal and /dev/tty otherwise, so a program whose stdio is redirected still controls the
 * console it was started from, as on Windows. */
static WCHAR console_title[1024];
static int console_title_set;
static DWORD cursor_size = 25;
static BOOL cursor_visible = TRUE;
int aw_console_cursor_x, aw_console_cursor_y;

static int console_out_fd(HANDLE h)
{
    aw_object *o = aw_handle_get(h, H_FILE);
    if (!o) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return -1;
    }
    int fd = aw_obj_fd(o);
    if (fd >= 0 && isatty(fd) && *aw_obj_console(o) != 2)
        return fd;
    int tty = open("/dev/tty", O_WRONLY | O_NOCTTY | O_CLOEXEC);
    if (tty < 0)
        aw_set_last_error(ERR_INVALID_HANDLE);
    return tty; /* caller closes it */
}

static int console_tty(void)
{
    for (int i = 0; i < 3; i++) {
        HANDLE h = aw_std_handle(i);
        aw_object *o = aw_handle_get(h, H_FILE);
        int fd = o ? aw_obj_fd(o) : -1;
        if (fd >= 0 && isatty(fd) && (i != 0 || *aw_obj_console(o) == 2))
            if (i != 0)
                return fd;
    }
    return open("/dev/tty", O_WRONLY | O_NOCTTY | O_CLOEXEC);
}

static int write_all(int fd, const char *s, size_t n)
{
    size_t done = 0;
    while (done < n) {
        ssize_t w = write(fd, s + done, n - done);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return 0;
        }
        done += (size_t)w;
    }
    return 1;
}

static int emit_ansi(HANDLE h, const char *s, size_t n)
{
    int fd = console_out_fd(h);
    if (fd < 0)
        return 0;
    int ok = write_all(fd, s, n);
    int e = errno;
    if (fd != aw_handle_fd(h))
        close(fd);
    if (!ok)
        aw_set_last_error(aw_errno_to_win(e));
    return ok;
}

static const char *exe_title(void)
{
    static char name[4096];
    if (!name[0]) {
        const char *base = aw_exe_win;
        for (const char *p = aw_exe_win; *p; p++)
            if (*p == '\\' || *p == '/')
                base = p + 1;
        snprintf(name, sizeof name, "%s", base);
        char *dot = strrchr(name, '.');
        if (dot && !strcasecmp(dot, ".exe"))
            *dot = 0;
    }
    return name;
}

API(kernel32, BOOL, SetConsoleTitleW, (const WCHAR *title))
{
    if (!title) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    int fd = console_tty();
    if (fd < 0) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    char *u = aw_w2u(title, -1);
    if (!u) {
        close(fd);
        aw_set_last_error(8);
        return FALSE;
    }
    size_t n = aw_wcslen(title);
    if (n > 1023)
        n = 1023;
    memcpy(console_title, title, n * sizeof(WCHAR));
    console_title[n] = 0;
    console_title_set = 1;
    char seq[8192];
    int len = snprintf(seq, sizeof seq, "\x1b]0;%s\x07", u);
    int ok = write_all(fd, seq, (size_t)len);
    free(u);
    if (fd != 1 && fd != 2)
        close(fd);
    if (!ok) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    return TRUE;
}

API(kernel32, DWORD, GetConsoleTitleW, (WCHAR *buf, DWORD n))
{
    if (!buf || !n) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return 0;
    }
    int tty = console_tty();
    if (tty < 0) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return 0;
    }
    if (tty > 2)
        close(tty);
    if (!console_title_set) {
        WCHAR *w = aw_u2w(exe_title(), -1);
        size_t k = w ? aw_wcslen(w) : 0;
        if (k > 1023)
            k = 1023;
        if (w)
            memcpy(console_title, w, k * sizeof(WCHAR));
        console_title[k] = 0;
        free(w);
        console_title_set = 1;
    }
    size_t len = aw_wcslen(console_title);
    if (len >= n) {
        memcpy(buf, console_title, (size_t)(n - 1) * sizeof(WCHAR));
        buf[n - 1] = 0;
        aw_set_last_error(122);
        return n;
    }
    memcpy(buf, console_title, (len + 1) * sizeof(WCHAR));
    return (DWORD)len;
}

/* CONSOLE_CURSOR_INFO: DWORD dwSize, BOOL bVisible */
API(kernel32, BOOL, GetConsoleCursorInfo, (HANDLE h, void *info))
{
    if (!aw_handle_get(h, H_FILE)) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    if (!info) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    *(DWORD *)info = cursor_size;
    *(BOOL *)((char *)info + 4) = cursor_visible;
    return TRUE;
}

API(kernel32, BOOL, SetConsoleCursorInfo, (HANDLE h, const void *info))
{
    if (!aw_handle_get(h, H_FILE)) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    if (!info) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    DWORD size = *(const DWORD *)info;
    BOOL vis = *(const BOOL *)((const char *)info + 4);
    if (!size || size > 100) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    cursor_size = size;
    cursor_visible = vis;
    return emit_ansi(h, vis ? "\x1b[?25h" : "\x1b[?25l", vis ? 6 : 6);
}

API(kernel32, BOOL, SetConsoleCursorPosition, (HANDLE h, DWORD pos))
{
    int x = (int)(pos & 0xFFFF), y = (int)(pos >> 16);
    if (x > 0x7FFF || y > 0x7FFF) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    char seq[32];
    int n = snprintf(seq, sizeof seq, "\x1b[%d;%dH", y + 1, x + 1);
    if (!emit_ansi(h, seq, (size_t)n))
        return FALSE;
    aw_console_cursor_x = x;
    aw_console_cursor_y = y;
    return TRUE;
}

/* The terminal cannot repaint the cells a buffer fill would colour; the call succeeds and reports
 * the whole run as written, as the parts of Windows that use a fill to clear the screen expect. */
API(kernel32, BOOL, FillConsoleOutputAttribute, (HANDLE h, WORD attr, DWORD len, DWORD pos, DWORD *written))
{
    (void)attr;
    if (!aw_handle_get(h, H_FILE)) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    if (written)
        *written = len;
    (void)pos;
    return TRUE;
}

API(kernel32, BOOL, FillConsoleOutputCharacterW, (HANDLE h, WCHAR ch, DWORD len, DWORD pos, DWORD *written))
{
    if (written)
        *written = 0;
    if (!aw_handle_get(h, H_FILE)) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    int x = (int)(pos & 0xFFFF), y = (int)(pos >> 16);
    char seq[32];
    int hs = snprintf(seq, sizeof seq, "\0337\033[%d;%dH", y + 1, x + 1);
    if (!emit_ansi(h, seq, (size_t)hs))
        return FALSE;
    WCHAR text[2] = {ch ? ch : L' ', 0};
    char *u = aw_w2u(text, -1);
    char cell[8];
    size_t clen = 1;
    cell[0] = ' ';
    if (u && strlen(u) < sizeof cell) {
        clen = strlen(u);
        memcpy(cell, u, clen);
    }
    free(u);
    char buf[512];
    size_t used = 0;
    DWORD left = len;
    while (left) {
        size_t take = left < sizeof buf / sizeof cell ? left : sizeof buf / sizeof cell;
        for (size_t i = 0; i < take; i++) {
            memcpy(buf + used, cell, clen);
            used += clen;
        }
        if (!emit_ansi(h, buf, used))
            return FALSE;
        used = 0;
        left -= (DWORD)take;
    }
    if (!emit_ansi(h, "\0338", 2))
        return FALSE;
    if (written)
        *written = len;
    return TRUE;
}

/* The INPUT_RECORD layout is the same for ReadConsoleInputA and W; the wide entry point reports
 * the same key events (the character of a terminal byte is placed in the wide field). */
API(kernel32, BOOL, ReadConsoleInputW, (HANDLE h, KEY_REC *buf, DWORD len, DWORD *nread))
{
    return __aw_kernel32_ReadConsoleInputA(h, buf, len, nread);
}

API(kernel32, BOOL, WriteConsoleInputW, (HANDLE h, const KEY_REC *buf, DWORD len, DWORD *written))
{
    if (written)
        *written = 0;
    int fd = console_in_fd(h);
    if (fd < 0)
        return FALSE;
    if ((!buf && len) || !written) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    pthread_mutex_lock(&in_lock);
    for (DWORD i = 0; i < len; i++) {
        struct synth_rec *s = calloc(1, sizeof *s);
        if (!s)
            break;
        s->rec = buf[i];
        if (synth_tail)
            synth_tail->next = s;
        else
            synth_head = s;
        synth_tail = s;
        synth_count++;
    }
    *written = len;
    pthread_mutex_unlock(&in_lock);
    return TRUE;
}
