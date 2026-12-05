/* anywin runtime - shell32 launching, file operations and known folders.
 *
 * ShellExecute opens URLs and documents with xdg-open and runs executables directly; the child is
 * detached (double fork) and its exec failure is reported back through a close-on-exec pipe.
 * SHFileOperationA/W copy, move, rename and delete lists of files and directory trees; a delete
 * with FOF_ALLOWUNDO goes to the freedesktop trash (gio trash, else a plain move into
 * ~/.local/share/Trash/files). No confirmation or progress UI is shown. Known folders map to the environment folders
 * the runtime already defines (APPDATA, LOCALAPPDATA, USERPROFILE) and to the C: drive tree. */
#include "aw.h"
#include "k32.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define SE_ERR_FNF 2
#define SE_ERR_ACCESSDENIED 5
#define SE_ERR_NOASSOC 31
#define SE_SUCCESS 42
#define KF_FLAG_CREATE 0x00008000u
#define FO_MOVE 1
#define FO_COPY 2
#define FO_DELETE 3
#define FO_RENAME 4
#define E_FAIL ((HRESULT)0x80004005)

/* fork, exec and report: 0 when the program was started, else the errno from the exec attempt */
static int spawn_detached(char *const argv[], const char *cwd)
{
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0)
        return errno;
    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        close(pfd[0]);
        close(pfd[1]);
        return e;
    }
    if (pid == 0) {
        close(pfd[0]);
        pid_t gc = fork();
        if (gc == 0) {
            setsid();
            if (cwd && chdir(cwd) != 0) {
                int e = errno;
                (void)!write(pfd[1], &e, sizeof e);
                _exit(127);
            }
            execvp(argv[0], argv);
            int e = errno;
            (void)!write(pfd[1], &e, sizeof e);
            _exit(127);
        }
        _exit(0);
    }
    close(pfd[1]);
    waitpid(pid, NULL, 0);
    int err = 0;
    ssize_t r;
    do
        r = read(pfd[0], &err, sizeof err);
    while (r < 0 && errno == EINTR);
    close(pfd[0]);
    return r == (ssize_t)sizeof err ? err : 0;
}

static int shell_errno(int e)
{
    if (e == ENOENT || e == ENOTDIR)
        return SE_ERR_FNF;
    if (e == EACCES || e == EPERM)
        return SE_ERR_ACCESSDENIED;
    return SE_ERR_NOASSOC;
}

/* Runs a verb on a file, URL or directory. Returns SE_SUCCESS or an SE_ERR_* code. */
static int run_shell(const char *file, const char *params, const char *dir)
{
    if (!file || !*file)
        return SE_ERR_FNF;
    char *cwd = dir && *dir ? aw_unix_path(dir) : NULL;
    int url = strstr(file, "://") != NULL || !strncasecmp(file, "mailto:", 7);
    char *target = url ? strdup(file) : aw_unix_path(file);
    int result = SE_SUCCESS;
    struct stat st;
    if (!url && stat(target, &st) != 0) {
        result = SE_ERR_FNF;
    } else {
        size_t l = strlen(file);
        int is_exe = !url && !(S_ISDIR(st.st_mode)) && l > 4 && !strcasecmp(file + l - 4, ".exe");
        if (is_exe || (!url && S_ISREG(st.st_mode) && (st.st_mode & S_IXUSR) && !strchr(file, '.'))) {
            /* executable: its arguments are split on blanks */
            char *pp = params ? strdup(params) : strdup("");
            int argc = 1;
            char **argv = calloc(64, sizeof *argv);
            argv[0] = target;
            for (char *tok = strtok(pp, " \t"); tok && argc < 62; tok = strtok(NULL, " \t"))
                argv[argc++] = tok;
            argv[argc] = NULL;
            int e = spawn_detached(argv, cwd);
            result = e ? shell_errno(e) : SE_SUCCESS;
            free(argv);
            free(pp);
        } else {
            char *argv[] = {"xdg-open", target, NULL};
            int e = spawn_detached(argv, NULL);
            result = e ? shell_errno(e) : SE_SUCCESS;
        }
    }
    free(target);
    free(cwd);
    return result;
}

API(shell32, HINSTANCE, ShellExecuteW, (HWND hwnd, const WCHAR *verb, const WCHAR *file, const WCHAR *params,
                                        const WCHAR *dir, INT show))
{
    (void)hwnd;
    (void)verb;
    (void)show;
    char *f = aw_w2u(file, -1), *p = aw_w2u(params, -1), *d = aw_w2u(dir, -1);
    int r = run_shell(f, p, d);
    free(f);
    free(p);
    free(d);
    return (HINSTANCE)(intptr_t)r;
}

API(shell32, HINSTANCE, ShellExecuteA, (HWND hwnd, const char *verb, const char *file, const char *params,
                                        const char *dir, INT show))
{
    (void)hwnd;
    (void)verb;
    (void)show;
    int r = run_shell(file, params, dir);
    return (HINSTANCE)(intptr_t)r;
}

/* SHELLEXECUTEINFOW (shellapi.h packs it to 1 byte on x86, which changes nothing there: every
 * member is 4 bytes) */
typedef struct {
    DWORD cbSize, fMask;
    HWND hwnd;
    const WCHAR *lpVerb, *lpFile, *lpParameters, *lpDirectory;
    INT nShow;
    HINSTANCE hInstApp;
    void *lpIDList;
    const WCHAR *lpClass;
    HKEY hkeyClass;
    DWORD dwHotKey;
    HANDLE hIcon;
    HANDLE hProcess;
} SHELLEXECUTEINFOW_L;
_Static_assert(sizeof(SHELLEXECUTEINFOW_L) == (AW_X86 ? 60 : 112), "SHELLEXECUTEINFO layout");

/* the same with ANSI strings */
typedef struct {
    DWORD cbSize, fMask;
    HWND hwnd;
    const char *lpVerb, *lpFile, *lpParameters, *lpDirectory;
    INT nShow;
    HINSTANCE hInstApp;
    void *lpIDList;
    const char *lpClass;
    HKEY hkeyClass;
    DWORD dwHotKey;
    HANDLE hIcon;
    HANDLE hProcess;
} SHELLEXECUTEINFOA_L;

/* file, parameters and directory in UTF-8; the result goes to hInstApp, as on Windows */
static BOOL shell_execute_ex(const char *f, const char *p, const char *d, HINSTANCE *inst, HANDLE *process)
{
    int r = run_shell(f, p, d);
    *inst = (HINSTANCE)(intptr_t)r;
    *process = NULL;
    if (r == SE_SUCCESS)
        return TRUE;
    aw_set_last_error(r == SE_ERR_FNF ? 2 : r == SE_ERR_ACCESSDENIED ? 5 : 31);
    return FALSE;
}

API(shell32, BOOL, ShellExecuteExW, (SHELLEXECUTEINFOW_L * info))
{
    if (!info || info->cbSize < sizeof *info) {
        aw_set_last_error(87);
        return FALSE;
    }
    char *f = aw_w2u(info->lpFile, -1), *p = aw_w2u(info->lpParameters, -1), *d = aw_w2u(info->lpDirectory, -1);
    BOOL ok = shell_execute_ex(f, p, d, &info->hInstApp, &info->hProcess);
    free(f);
    free(p);
    free(d);
    return ok;
}

API(shell32, BOOL, ShellExecuteExA, (SHELLEXECUTEINFOA_L * info))
{
    if (!info || info->cbSize < sizeof *info) {
        aw_set_last_error(87);
        return FALSE;
    }
    return shell_execute_ex(info->lpFile, info->lpParameters, info->lpDirectory, &info->hInstApp, &info->hProcess);
}

/* ---- SHFileOperation ------------------------------------------------------- */
/* shellapi.h packs SHFILEOPSTRUCT to 1 byte on x86 (30 bytes: fFlags is a WORD followed directly
 * by the BOOL and the pointers); x64 uses the natural layout (56 bytes) */
#if AW_X86
#pragma pack(push, 1)
#endif
typedef struct {
    HWND hwnd;
    UINT wFunc;
    const WCHAR *pFrom, *pTo;
    WORD fFlags;
    BOOL fAnyOperationsAborted;
    void *hNameMappings;
    const WCHAR *lpszProgressTitle;
} SHFILEOPSTRUCTW_L;
typedef struct {
    HWND hwnd;
    UINT wFunc;
    const char *pFrom, *pTo;
    WORD fFlags;
    BOOL fAnyOperationsAborted;
    void *hNameMappings;
    const char *lpszProgressTitle;
} SHFILEOPSTRUCTA_L;
#if AW_X86
#pragma pack(pop)
#endif
_Static_assert(sizeof(SHFILEOPSTRUCTW_L) == (AW_X86 ? 30 : 56), "SHFILEOPSTRUCT layout");

#define FOF_MULTIDESTFILES 0x0001
#define FOF_ALLOWUNDO 0x0040
#define FOF_FILESONLY 0x0080
#define FO_ERR_NOTFOUND 2
#define FO_ERR_FAIL 5

static int run_wait(char *const argv[])
{
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        execvp(argv[0], argv);
        _exit(127);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int mkdir_p(const char *path)
{
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *p = buf + 1; *p; p++)
        if (*p == '/') {
            *p = 0;
            mkdir(buf, 0755);
            *p = '/';
        }
    return mkdir(buf, 0755) == 0 || errno == EEXIST ? 0 : -1;
}

/* moves a path into the trash: gio when it is there, else a plain move into Trash/files */
static int trash_path(const char *u)
{
    char *gio[] = {"gio", "trash", "--", (char *)u, NULL};
    if (run_wait(gio) == 0)
        return 0;
    const char *home = getenv("HOME");
    if (!home || !*home || strlen(home) > 3000)
        return -1;
    char dir[4096];
    snprintf(dir, sizeof dir, "%s/.local/share/Trash/files", home);
    mkdir_p(dir);
    const char *base = strrchr(u, '/');
    base = base ? base + 1 : u;
    char *target = NULL;
    if (asprintf(&target, "%s/%s", dir, base) < 0)
        return -1;
    for (int i = 1; access(target, F_OK) == 0 && i < 1000; i++) {
        free(target);
        if (asprintf(&target, "%s/%s.%d", dir, base, i) < 0)
            return -1;
    }
    int rc = rename(u, target);
    free(target);
    return rc;
}

/* deletes a file or a directory tree (symbolic links themselves, never their targets) */
static int remove_tree(const char *u, int depth)
{
    struct stat st;
    if (lstat(u, &st) != 0)
        return -1;
    if (!S_ISDIR(st.st_mode))
        return unlink(u);
    if (depth > 64)
        return -1;
    DIR *d = opendir(u);
    if (!d)
        return -1;
    int rc = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        char *c = NULL;
        if (asprintf(&c, "%s/%s", u, e->d_name) < 0) {
            rc = -1;
            break;
        }
        if (remove_tree(c, depth + 1) != 0)
            rc = -1;
        free(c);
    }
    closedir(d);
    return rc == 0 ? rmdir(u) : rc;
}

static int copy_file(const char *src, const char *dst, mode_t mode)
{
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0)
        return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode & 0777);
    if (out < 0) {
        close(in);
        return -1;
    }
    char buf[65536];
    ssize_t n;
    int rc = 0;
    while ((n = read(in, buf, sizeof buf)) != 0) {
        if (n < 0) {
            if (errno == EINTR)
                continue;
            rc = -1;
            break;
        }
        for (ssize_t off = 0; off < n;) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                rc = -1;
                break;
            }
            off += w;
        }
        if (rc)
            break;
    }
    close(in);
    if (close(out) != 0)
        rc = -1;
    return rc;
}

/* copies a file, or a directory with everything under it */
static int copy_tree(const char *src, const char *dst, int depth)
{
    struct stat st;
    if (stat(src, &st) != 0)
        return -1;
    if (!S_ISDIR(st.st_mode))
        return copy_file(src, dst, st.st_mode);
    if (depth > 64 || (mkdir(dst, st.st_mode & 0777) != 0 && errno != EEXIST))
        return -1;
    DIR *d = opendir(src);
    if (!d)
        return -1;
    int rc = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        char *s = NULL, *t = NULL;
        if (asprintf(&s, "%s/%s", src, e->d_name) < 0 || asprintf(&t, "%s/%s", dst, e->d_name) < 0) {
            free(s);
            rc = -1;
            break;
        }
        if (copy_tree(s, t, depth + 1) != 0)
            rc = -1;
        free(s);
        free(t);
    }
    closedir(d);
    return rc;
}

static int is_dir(const char *u)
{
    struct stat st;
    return stat(u, &st) == 0 && S_ISDIR(st.st_mode);
}

/* a Windows wildcard (* and ?, no case) against a name; "*.*" also matches names without a dot */
static int wild_match(const char *pat, const char *name)
{
    if (!strcmp(pat, "*.*"))
        return 1;
    const char *star = NULL, *resume = NULL;
    while (*name) {
        if (*pat == '*') {
            star = pat++;
            resume = name;
        } else if (*pat == '?' || (*pat && tolower((unsigned char)*pat) == tolower((unsigned char)*name))) {
            pat++;
            name++;
        } else if (star) {
            pat = star + 1;
            name = ++resume;
        } else {
            return 0;
        }
    }
    while (*pat == '*')
        pat++;
    return !*pat;
}

typedef struct {
    char **v;
    int n, cap;
} str_list;

static void list_add(str_list *l, char *s)
{
    if (!s)
        return;
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 8;
        char **nv = realloc(l->v, (size_t)cap * sizeof *nv);
        if (!nv) {
            free(s);
            return;
        }
        l->v = nv;
        l->cap = cap;
    }
    l->v[l->n++] = s;
}

/* a NUL-separated list ended by an empty entry, as Unix paths. A wildcard in the last component
 * of a source expands to the matching names (only files with FOF_FILESONLY, which, as on
 * Windows, applies to wildcards only); a wildcard that matches nothing adds nothing. */
static char **path_list(const WCHAR *p, int *count, int expand, WORD flags)
{
    str_list l = {0};
    for (const WCHAR *q = p; q && *q; q += aw_wcslen(q) + 1) {
        const WCHAR *base = q;
        for (const WCHAR *c = q; *c; c++)
            if (*c == '\\' || *c == '/' || *c == ':')
                base = c + 1;
        int wild = 0;
        for (const WCHAR *c = base; *c; c++)
            if (*c == '*' || *c == '?')
                wild = 1;
        if (!expand || !wild) {
            list_add(&l, aw_unix_pathW(q));
            continue;
        }
        size_t dlen = (size_t)(base - q);
        WCHAR *wdir = calloc(dlen + 2, sizeof(WCHAR));
        if (!wdir)
            continue;
        memcpy(wdir, q, dlen * sizeof(WCHAR));
        if (!dlen)
            wdir[0] = '.';
        char *dir = aw_unix_pathW(wdir), *pat = aw_w2u(base, -1);
        free(wdir);
        DIR *d = dir && pat ? opendir(dir) : NULL;
        struct dirent *e;
        while (d && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !wild_match(pat, e->d_name))
                continue;
            char *full = NULL;
            if (asprintf(&full, "%s/%s", dir, e->d_name) < 0)
                continue;
            struct stat st;
            if ((flags & FOF_FILESONLY) && stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
                free(full);
                continue;
            }
            list_add(&l, full);
        }
        if (d)
            closedir(d);
        free(dir);
        free(pat);
    }
    *count = l.n;
    if (!l.v)
        l.v = calloc(1, sizeof *l.v);
    return l.v;
}

static void free_list(char **v, int n)
{
    for (int i = 0; i < n; i++)
        free(v[i]);
    free(v);
}

/* FO_COPY / FO_MOVE / FO_RENAME of one source: into the destination when it is a directory (or
 * when several sources go to one new directory), else to the destination name itself */
static int transfer(UINT func, const char *src, const char *dst, int into)
{
    struct stat st;
    if (lstat(src, &st) != 0)
        return FO_ERR_NOTFOUND;
    char *target = NULL;
    if (into) {
        const char *base = strrchr(src, '/');
        if (asprintf(&target, "%s/%s", dst, base ? base + 1 : src) < 0)
            return FO_ERR_FAIL;
    } else {
        target = strdup(dst);
        if (!target)
            return FO_ERR_FAIL;
        /* a missing parent directory is created, as Windows does */
        char *slash = strrchr(target, '/');
        if (slash && slash != target) {
            *slash = 0;
            mkdir_p(target);
            *slash = '/';
        }
    }
    int rc;
    if (func == FO_COPY) {
        rc = copy_tree(src, target, 0) == 0 ? 0 : FO_ERR_FAIL;
    } else if (rename(src, target) == 0) {
        rc = 0;
    } else if (errno == EXDEV && func == FO_MOVE) { /* another file system: copy, then delete */
        rc = copy_tree(src, target, 0) == 0 && remove_tree(src, 0) == 0 ? 0 : FO_ERR_FAIL;
    } else {
        rc = FO_ERR_FAIL;
    }
    free(target);
    return rc;
}

/* FO_DELETE goes to the trash with FOF_ALLOWUNDO and deletes for good without it; FO_COPY and
 * FO_MOVE take several sources (and with FOF_MULTIDESTFILES as many destinations). Confirmation
 * and progress dialogs are never shown. Returns 0 or an error code (the last failure). */
static int file_operation(UINT func, const WCHAR *from, const WCHAR *to, WORD flags)
{
    int nfrom = 0, nto = 0, rc = 0;
    char **src = path_list(from, &nfrom, 1, flags);
    char **dst = func == FO_DELETE ? NULL : path_list(to, &nto, 0, 0);
    if (!nfrom) {
        rc = 0; /* nothing to do */
    } else if (func == FO_DELETE) {
        for (int i = 0; i < nfrom; i++) {
            struct stat st;
            if (lstat(src[i], &st) != 0)
                rc = FO_ERR_NOTFOUND;
            else if ((flags & FOF_ALLOWUNDO) ? trash_path(src[i]) != 0 : remove_tree(src[i], 0) != 0)
                rc = FO_ERR_FAIL;
        }
    } else if (func == FO_COPY || func == FO_MOVE || func == FO_RENAME) {
        if (!nto) {
            rc = FO_ERR_FAIL;
        } else if ((flags & FOF_MULTIDESTFILES) && nto > 1 && func != FO_RENAME) {
            for (int i = 0; i < nfrom; i++) {
                int r = transfer(func, src[i], dst[i < nto ? i : nto - 1], is_dir(dst[i < nto ? i : nto - 1]));
                if (r)
                    rc = r;
            }
        } else {
            int into = func != FO_RENAME && is_dir(dst[0]);
            if (!into && nfrom > 1 && func != FO_RENAME) { /* several sources: a new directory */
                mkdir_p(dst[0]);
                into = 1;
            }
            for (int i = 0; i < (func == FO_RENAME ? 1 : nfrom); i++) {
                int r = transfer(func, src[i], dst[0], into);
                if (r)
                    rc = r;
            }
        }
    } else {
        rc = 87; /* ERROR_INVALID_PARAMETER: unknown wFunc */
    }
    free_list(src, nfrom);
    if (dst)
        free_list(dst, nto);
    return rc;
}

API(shell32, int, SHFileOperationW, (SHFILEOPSTRUCTW_L * op))
{
    if (!op)
        return 0x10000 | 0x7C; /* DE_INVALIDFILES */
    op->fAnyOperationsAborted = FALSE;
    return file_operation(op->wFunc, op->pFrom, op->pTo, op->fFlags);
}

/* a double-NUL-terminated ANSI (UTF-8) list as UTF-16 */
static WCHAR *list_a2w(const char *a)
{
    if (!a)
        return NULL;
    size_t n = 0;
    while (a[n])
        n += strlen(a + n) + 1;
    WCHAR *w = calloc(n * 2 + 2, sizeof(WCHAR)), *o = w;
    if (!w)
        return NULL;
    for (const char *p = a; *p; p += strlen(p) + 1) {
        WCHAR *s = aw_u2w(p, -1);
        if (s) {
            size_t l = aw_wcslen(s);
            memcpy(o, s, l * sizeof(WCHAR));
            o += l + 1;
            free(s);
        }
    }
    return w;
}

API(shell32, int, SHFileOperationA, (SHFILEOPSTRUCTA_L * op))
{
    if (!op)
        return 0x10000 | 0x7C;
    op->fAnyOperationsAborted = FALSE;
    WCHAR *from = list_a2w(op->pFrom), *to = list_a2w(op->pTo);
    int rc = file_operation(op->wFunc, from, to, op->fFlags);
    free(from);
    free(to);
    return rc;
}

/* ---- known folders ------------------------------------------------------- */
typedef struct {
    uint32_t d1;
    uint16_t d2, d3;
    uint8_t d4[8];
} GUID_L;

static const struct {
    GUID_L id;
    const char *name;   /* folder under the base */
    const char *base;   /* "APPDATA", "LOCALAPPDATA", "USERPROFILE", "C:" or NULL */
    const char *sub;    /* path under the base, may be NULL */
    int always_create;  /* created even without KF_FLAG_CREATE */
} folders[] = {
    {{0x3EB685DB, 0x65F9, 0x4CF6, {0xA0, 0x3A, 0xE3, 0xEF, 0x65, 0x72, 0x9F, 0x3D}}, "RoamingAppData", "APPDATA", NULL, 0},
    {{0xF1B32785, 0x6FBA, 0x4FCF, {0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70, 0x91}}, "LocalAppData", "LOCALAPPDATA", NULL, 0},
    {{0x5E6C858F, 0x0E22, 0x4760, {0x9A, 0xFE, 0xEA, 0x33, 0x17, 0xB6, 0x71, 0x73}}, "Profile", "USERPROFILE", NULL, 0},
    {{0xB4BFCC3A, 0xDB2C, 0x424C, {0xB0, 0x29, 0x7F, 0xE9, 0x9A, 0x87, 0xC6, 0x41}}, "Desktop", "USERPROFILE", "Desktop", 0},
    {{0xFDD39AD0, 0x238F, 0x46AF, {0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7}}, "Documents", "USERPROFILE", "Documents", 0},
    {{0x374DE290, 0x123F, 0x4565, {0x91, 0x64, 0x39, 0xC4, 0x92, 0x5E, 0x46, 0x7B}}, "Downloads", "USERPROFILE", "Downloads", 0},
    {{0xA77F5D77, 0x2E2B, 0x44C3, {0xA6, 0xA2, 0xAB, 0xA6, 0x01, 0x05, 0x4A, 0x51}}, "Programs", "APPDATA",
     "Microsoft\\Windows\\Start Menu\\Programs", 1},
    {{0x625B53C3, 0xAB48, 0x4EC1, {0xBA, 0x1F, 0xA1, 0xEF, 0x41, 0x46, 0xFC, 0x19}}, "StartMenu", "APPDATA",
     "Microsoft\\Windows\\Start Menu", 1},
    {{0xB97D20BB, 0xF46A, 0x4C97, {0xBA, 0x10, 0x5E, 0x36, 0x08, 0x43, 0x08, 0x54}}, "Startup", "APPDATA",
     "Microsoft\\Windows\\Start Menu\\Programs\\Startup", 1},
    {{0xF38BF404, 0x1D43, 0x42F2, {0x93, 0x05, 0x67, 0xDE, 0x0B, 0x28, 0xFC, 0x23}}, "Windows", "C:", "Windows", 0},
    {{0x1AC14E77, 0x02E7, 0x4E5D, {0xB7, 0x44, 0x2E, 0xB1, 0xAE, 0x51, 0x98, 0xB7}}, "System", "C:", "Windows\\System32", 0},
    {{0x905E63B6, 0xC1BF, 0x494E, {0xB2, 0x9C, 0x65, 0xB7, 0x32, 0xD3, 0xD2, 0x1A}}, "ProgramFiles", "C:",
     "Program Files", 0},
    {{0x7C5A40EF, 0xA0FB, 0x4BFC, {0x87, 0x4A, 0xC0, 0xF2, 0xE0, 0xB9, 0xFA, 0x8E}}, "ProgramFilesX86", "C:",
     "Program Files (x86)", 0},
    {{0x62AB5D82, 0xFDC1, 0x4DC3, {0xA9, 0xDD, 0x07, 0x0D, 0x1D, 0x49, 0x5D, 0x97}}, "ProgramData", "C:",
     "ProgramData", 0},
};

/* Windows path of a known folder into buf; 0 when it is not known */
static int folder_path(const GUID_L *id, char *buf, size_t cap, int *always)
{
    for (size_t i = 0; i < sizeof folders / sizeof *folders; i++) {
        if (memcmp(id, &folders[i].id, sizeof *id))
            continue;
        const char *base = NULL;
        if (!strcmp(folders[i].base, "C:"))
            base = "C:";
        else
            base = getenv(folders[i].base);
        if (!base || !*base)
            return 0;
        size_t bl = strlen(base);
        if (folders[i].sub)
            snprintf(buf, cap, "%s%s%s", base, bl && base[bl - 1] == '\\' ? "" : "\\", folders[i].sub);
        else
            snprintf(buf, cap, "%s", base);
        *always = folders[i].always_create;
        return 1;
    }
    return 0;
}

API(shell32, HRESULT, SHGetKnownFolderPath, (const GUID_L *id, DWORD flags, HANDLE token, WCHAR **out))
{
    (void)token;
    if (!out)
        return (HRESULT)0x80070057; /* E_INVALIDARG */
    *out = NULL;
    char win[4096];
    int always = 0;
    if (!folder_path(id, win, sizeof win, &always))
        return E_FAIL;
    if ((flags & KF_FLAG_CREATE) || always) {
        char *u = aw_unix_path(win);
        mkdir_p(u);
        free(u);
    }
    WCHAR *w = aw_u2w(win, -1);
    *out = w; /* CoTaskMemFree releases it */
    return 0;
}
