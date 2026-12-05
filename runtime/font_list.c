/* anywin runtime - the installed fonts, as Windows lists them.
 *
 * Windows registers every installed font under
 *   HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Fonts
 * as  "<Family> <Style> (TrueType)" = "<file>"  ((OpenType) for CFF .otf files, the style left
 * out when it is Regular). Programs and toolkits enumerate that key to find fonts by family
 * (e.g. pygame's SysFont / match_font), so the registry (advapi32.c) presents the fonts of the
 * usual Linux font directories there, read-only, with full Z:\ paths. The names come from each
 * file's OpenType 'name' table (legacy family and subfamily, IDs 1 and 2, like Windows' list). */
#include "aw.h"

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define FONT_LIST_MAX 8192

static char **fl_names, **fl_paths;
static aw_font_face *fl_faces; /* the same index as fl_names: family, style and metrics */
static int fl_n, fl_cap;
static pthread_once_t fl_once = PTHREAD_ONCE_INIT;

static uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static uint32_t be32(const uint8_t *p) { return be16(p) << 16 | be16(p + 2); }

static int read_at(int fd, uint64_t off, void *buf, size_t n)
{
    return pread(fd, buf, n, (off_t)off) == (ssize_t)n;
}

/* name record -> UTF-8 (Windows UTF-16BE, or Mac Roman read as Latin-1) */
static char *decode_name(const uint8_t *s, uint32_t len, int utf16)
{
    char *o = malloc(len * 3 + 1);
    size_t k = 0;
    if (utf16) {
        for (uint32_t i = 0; i + 1 < len; i += 2) {
            uint32_t c = be16(s + i);
            if (c >= 0xd800 && c < 0xe000)
                c = '?';
            if (c < 0x80)
                o[k++] = (char)c;
            else if (c < 0x800) {
                o[k++] = (char)(0xc0 | c >> 6);
                o[k++] = (char)(0x80 | (c & 63));
            } else {
                o[k++] = (char)(0xe0 | c >> 12);
                o[k++] = (char)(0x80 | ((c >> 6) & 63));
                o[k++] = (char)(0x80 | (c & 63));
            }
        }
    } else {
        for (uint32_t i = 0; i < len; i++) {
            uint32_t c = s[i];
            if (c < 0x80)
                o[k++] = (char)c;
            else {
                o[k++] = (char)(0xc0 | c >> 6);
                o[k++] = (char)(0x80 | (c & 63));
            }
        }
    }
    o[k] = 0;
    return o;
}

/* the metrics GDI reports for a face (EnumFontFamilies): 'head', 'hhea', 'OS/2' and 'post' */
static void font_metrics_of(int fd, const uint8_t *dir, uint32_t ntab, aw_font_face *ff)
{
    ff->upem = 2048;
    ff->weight = 400;
    for (uint32_t i = 0; i < ntab; i++) {
        const uint8_t *e = dir + 16 * i;
        uint32_t off = be32(e + 8), len = be32(e + 12);
        uint8_t b[96];
        if (len > sizeof b)
            len = sizeof b;
        if (!len || !read_at(fd, off, b, len))
            continue;
        if (!memcmp(e, "head", 4) && len >= 20) {
            ff->upem = (int)be16(b + 18);
        } else if (!memcmp(e, "hhea", 4) && len >= 12) {
            if (!ff->ascent) {
                ff->ascent = (int16_t)be16(b + 4);
                ff->descent = -(int16_t)be16(b + 6);
            }
            ff->max_width = (int)be16(b + 10);
        } else if (!memcmp(e, "OS/2", 4) && len >= 78) {
            ff->avg_width = (int16_t)be16(b + 2);
            if (be16(b + 4))
                ff->weight = (int)be16(b + 4);
            ff->panose_family = b[32];
            ff->panose_serif = b[33];
            if (b[35] == 9) /* bProportion: monospaced */
                ff->fixed = 1;
            ff->italic = (be16(b + 62) & 1) != 0;
            ff->ascent = (int)be16(b + 74);  /* usWinAscent / usWinDescent: the GDI cell */
            ff->descent = (int)be16(b + 76);
            if (be16(b + 0) >= 1 && len >= 82)
                ff->codepages = be32(b + 78);
        } else if (!memcmp(e, "post", 4) && len >= 16) {
            if (be32(b + 12))
                ff->fixed = 1;
        }
    }
    if (ff->upem <= 0)
        ff->upem = 2048;
}

/* family and subfamily of the first face of an sfnt/ttc file; *cff when it has CFF outlines */
static int font_names(const char *path, char **family, char **sub, int *cff, aw_font_face *ff)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    int ok = 0;
    uint8_t h[12];
    uint64_t off = 0;
    *family = *sub = NULL;
    if (!read_at(fd, 0, h, 12))
        goto out;
    if (!memcmp(h, "ttcf", 4)) {
        uint8_t o[4];
        if (!read_at(fd, 12, o, 4))
            goto out;
        off = be32(o);
        if (!read_at(fd, off, h, 12))
            goto out;
    }
    uint32_t ver = be32(h);
    if (ver != 0x00010000 && ver != 0x4f54544f /* OTTO */ && ver != 0x74727565 /* true */)
        goto out;
    *cff = ver == 0x4f54544f;
    uint32_t ntab = be16(h + 4);
    if (ntab > 512)
        goto out;
    uint8_t *dir = malloc(ntab * 16);
    if (!read_at(fd, off + 12, dir, ntab * 16)) {
        free(dir);
        goto out;
    }
    uint32_t noff = 0, nlen = 0;
    for (uint32_t i = 0; i < ntab; i++)
        if (!memcmp(dir + 16 * i, "name", 4)) {
            noff = be32(dir + 16 * i + 8);
            nlen = be32(dir + 16 * i + 12);
        }
    memset(ff, 0, sizeof *ff);
    font_metrics_of(fd, dir, ntab, ff);
    free(dir);
    if (!noff || nlen < 6 || nlen > (1u << 20))
        goto out;
    uint8_t *nt = malloc(nlen);
    if (!read_at(fd, noff, nt, nlen)) {
        free(nt);
        goto out;
    }
    uint32_t count = be16(nt + 2), soff = be16(nt + 4);
    /* best record per name ID: Windows Unicode English (US) > other Windows Unicode > Mac Roman */
    int best[3] = {0, 0, 0};
    for (uint32_t i = 0; i < count && 6 + 12 * (i + 1) <= nlen; i++) {
        const uint8_t *r = nt + 6 + 12 * i;
        uint32_t plat = be16(r), enc = be16(r + 2), lang = be16(r + 4), id = be16(r + 6);
        uint32_t len = be16(r + 8), so = be16(r + 10);
        if ((id != 1 && id != 2) || soff + so + len > nlen || !len)
            continue;
        int score = plat == 3 && (enc == 1 || enc == 10) ? (lang == 0x409 ? 3 : 2) : plat == 1 && enc == 0 ? 1 : 0;
        if (score <= best[id])
            continue;
        best[id] = score;
        char *s = decode_name(nt + soff + so, len, plat == 3);
        char **dst = id == 1 ? family : sub;
        free(*dst);
        *dst = s;
    }
    free(nt);
    ok = *family && **family;
out:
    close(fd);
    if (!ok) {
        free(*family);
        free(*sub);
        *family = *sub = NULL;
    }
    return ok;
}

static void add_font(const char *path, const char *ext)
{
    char *fam, *sub;
    int cff = 0;
    aw_font_face ff;
    if (fl_n >= FONT_LIST_MAX || !font_names(path, &fam, &sub, &cff, &ff))
        return;
    int plain = !sub || !*sub || !strcasecmp(sub, "Regular") || !strcasecmp(sub, "Normal") ||
                !strcasecmp(sub, "Book") || !strcasecmp(sub, "Roman");
    char *name = NULL;
    if (asprintf(&name, "%s%s%s (%s)", fam, plain ? "" : " ", plain ? "" : sub,
                 cff && strcasecmp(ext, ".ttc") ? "OpenType" : "TrueType") < 0)
        name = NULL;
    if (!name) {
        free(fam);
        free(sub);
        return;
    }
    for (int i = 0; i < fl_n; i++) /* a value name exists once: the first directory wins */
        if (!strcasecmp(fl_names[i], name)) {
            free(name);
            free(fam);
            free(sub);
            return;
        }
    ff.family = fam;
    ff.style = sub && *sub ? sub : (free(sub), strdup("Regular"));
    if (strcasestr(ff.style, "italic") || strcasestr(ff.style, "oblique"))
        ff.italic = 1;
    if (fl_n == fl_cap) {
        fl_cap = fl_cap ? fl_cap * 2 : 256;
        fl_names = realloc(fl_names, fl_cap * sizeof *fl_names);
        fl_paths = realloc(fl_paths, fl_cap * sizeof *fl_paths);
        fl_faces = realloc(fl_faces, fl_cap * sizeof *fl_faces);
    }
    fl_faces[fl_n] = ff;
    fl_names[fl_n] = name;
    fl_paths[fl_n] = aw_win_path(path);
    fl_n++;
}

static void scan(const char *dir, int depth)
{
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.')
            continue;
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(path, &st))
            continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth < 6)
                scan(path, depth + 1);
            continue;
        }
        size_t n = strlen(e->d_name);
        const char *ext = n > 4 ? e->d_name + n - 4 : "";
        if (S_ISREG(st.st_mode) && (!strcasecmp(ext, ".ttf") || !strcasecmp(ext, ".otf") || !strcasecmp(ext, ".ttc")))
            add_font(path, ext);
    }
    closedir(d);
}

static void build(void)
{
    const char *fd = getenv("ANYWIN_FONT_DIR");
    if (fd && *fd)
        scan(fd, 0);
    const char *home = getenv("HOME");
    char p[600];
    if (home && *home) {
        snprintf(p, sizeof p, "%s/.local/share/fonts", home);
        scan(p, 0);
        snprintf(p, sizeof p, "%s/.fonts", home);
        scan(p, 0);
    }
    scan("/usr/local/share/fonts", 0);
    scan("/usr/share/fonts", 0);
}

int aw_font_faces(const aw_font_face **faces)
{
    pthread_once(&fl_once, build);
    *faces = fl_faces;
    return fl_n;
}

int aw_font_list(const char *const **names, const char *const **paths)
{
    pthread_once(&fl_once, build);
    *names = (const char *const *)fl_names;
    *paths = (const char *const *)fl_paths;
    return fl_n;
}
