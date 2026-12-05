/* Vulkan structure conversion between the Win32 x86 and the host i386 layout: the engine behind the x86
 * thunks of vulkan_thunks.c (descriptors generated from vk.xml; see vulkan_conv.h).  x86 only. */
#include "aw.h"
#include "vulkan_conv.h"

#if !AW_X86
#error vulkan_conv32.c is the x86 runtime only
#endif

/* ------------------------------------------------------------------ scratch memory */
void vkc_init(struct vkc_arena *a)
{
    a->cur = (char *)a->buf;
    a->end = (char *)(a->buf + 512);
    a->blocks = NULL;
    a->writeback = NULL;
    a->collect = 0;
}

/* a converted array behind a writable pointer of a read-only argument */
struct wb {
    struct wb *next;
    unsigned di;
    const char *host;
    char *win;
    size_t n;
};

static void back_arr(const struct vkc_desc *d, const char *h, char *w, size_t n);

void vkc_done(struct vkc_arena *a)
{
    for (struct wb *r = a->writeback; r; r = r->next)
        back_arr(&vkc_descs[r->di], r->host, r->win, r->n);
    a->writeback = NULL;
    while (a->blocks) {
        void *next = *(void **)a->blocks;
        free(a->blocks);
        a->blocks = next;
    }
}

static void *ar_alloc(struct vkc_arena *a, size_t n)
{
    n = (n + 7) & ~(size_t)7;
    if ((size_t)(a->end - a->cur) < n) {
        size_t sz = n > 65536 ? n : 65536;
        char *b = malloc(8 + sz);
        if (!b)
            aw_fatal("vulkan: out of memory converting arguments");
        *(void **)b = a->blocks;
        a->blocks = b;
        a->cur = b + 8;
        a->end = b + 8 + sz;
    }
    void *p = a->cur;
    a->cur += n;
    return memset(p, 0, n);
}

/* ------------------------------------------------------------------ descriptors */
const struct vkc_desc *vkc_find(uint32_t stype)
{
    int lo = 0, hi = vkc_nstypes - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (vkc_stypes[mid] == stype)
            return &vkc_descs[mid];
        if (stype < vkc_stypes[mid])
            hi = mid - 1;
        else
            lo = mid + 1;
    }
    return NULL;
}

static inline const struct vkc_field *fields(const struct vkc_desc *d) { return vkc_fields + d->first; }
static inline unsigned src_size(const struct vkc_desc *d, int dir) { return dir ? d->hsize : d->wsize; }
static inline unsigned dst_size(const struct vkc_desc *d, int dir) { return dir ? d->wsize : d->hsize; }
static inline unsigned src_off(const struct vkc_field *f, int dir) { return dir ? f->hoff : f->woff; }
static inline unsigned dst_off(const struct vkc_field *f, int dir) { return dir ? f->woff : f->hoff; }
/* the pNext pointer of a chain node: second member in both layouts */
#define NEXT(p) (*(const char *const *)((p) + 4))

static int cond_ok(const struct vkc_field *f, const char *s, int dir)
{
    if (!f->cond)
        return 1;
    const struct vkc_cond *c = &vkc_conds[f->cond - 1];
    int32_t v = *(const int32_t *)(s + (dir ? c->hoff : c->woff));
    for (unsigned i = 0; i < c->n; i++)
        if (c->vals[i] == v)
            return 1;
    return 0;
}

static size_t ptr_count(const struct vkc_field *f, const char *s, int dir)
{
    unsigned off = dir ? f->lenh : f->lenw;
    return off == VKC_NOLEN ? 1 : *(const uint32_t *)(s + off);
}

/* ------------------------------------------------------------------ does anything need converting? */
static int needs_arr(const struct vkc_desc *d, const char *p, size_t n, int dir);
static int chain_needs(const char *p, int dir);

/* one structure; skip_chain: the caller walks the pNext chain (it is a node of one) */
static int needs_one(const struct vkc_desc *d, const char *s, int dir, int skip_chain)
{
    if (d->flags & VKC_D)
        return 1;
    if (!(d->flags & VKC_W))
        return 0;
    const struct vkc_field *f = fields(d);
    for (unsigned i = 0; i < d->nfields; i++, f++) {
        switch (f->kind) {
        case VKC_STRUCT:
            if (needs_arr(&vkc_descs[f->sub], s + src_off(f, dir), f->n, dir))
                return 1;
            break;
        case VKC_PTR: {
            const char *p = *(const char *const *)(s + src_off(f, dir));
            if (p && cond_ok(f, s, dir) && needs_arr(&vkc_descs[f->sub], p, ptr_count(f, s, dir), dir))
                return 1;
            break;
        }
        case VKC_CHAIN:
            if (!skip_chain && chain_needs(*(const char *const *)(s + src_off(f, dir)), dir))
                return 1;
            break;
        }
    }
    return 0;
}

static int needs_arr(const struct vkc_desc *d, const char *p, size_t n, int dir)
{
    if (!p || !n)
        return 0;
    if (d->flags & VKC_D)
        return 1;
    if (!(d->flags & VKC_W))
        return 0;
    for (size_t i = 0; i < n; i++)
        if (needs_one(d, p + i * src_size(d, dir), dir, 0))
            return 1;
    return 0;
}

/* a pNext chain needs a copy when a node needs conversion or is not known (it is dropped) */
static int chain_needs(const char *p, int dir)
{
    for (; p; p = NEXT(p)) {
        const struct vkc_desc *d = vkc_find(*(const uint32_t *)p);
        if (!d || (d->flags & VKC_BAD))
            return 1;
        if (needs_one(d, p, dir, 1))
            return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ conversion */
static void conv_one(struct vkc_arena *a, const struct vkc_desc *d, const char *s, char *t, int dir);

static const void *conv_arr(struct vkc_arena *a, const struct vkc_desc *d, const char *p, size_t n, int dir)
{
    if (!p || !n || !needs_arr(d, p, n, dir))
        return p;
    unsigned ss = src_size(d, dir), ds = dst_size(d, dir);
    char *out = ar_alloc(a, n * ds);
    for (size_t i = 0; i < n; i++)
        conv_one(a, d, p + i * ss, out + i * ds, dir);
    return out;
}

/* the chain starting at p in the other layout: p itself when nothing in it needs conversion */
static const void *conv_chain(struct vkc_arena *a, const char *p, int dir)
{
    if (!p || !chain_needs(p, dir))
        return p;
    const struct vkc_desc *d = NULL;
    while (p && (!(d = vkc_find(*(const uint32_t *)p)) || (d->flags & VKC_BAD)))
        p = NEXT(p); /* unknown structure: dropped */
    if (!p)
        return NULL;
    char *out = ar_alloc(a, dst_size(d, dir));
    conv_one(a, d, p, out, dir); /* its pNext member converts the rest of the chain */
    return out;
}

static void conv_one(struct vkc_arena *a, const struct vkc_desc *d, const char *s, char *t, int dir)
{
    if (!(d->flags & VKC_D))
        memcpy(t, s, d->wsize); /* same layout in both: only the walk members change */
    const struct vkc_field *f = fields(d);
    for (unsigned i = 0; i < d->nfields; i++, f++) {
        unsigned so = src_off(f, dir), to = dst_off(f, dir);
        switch (f->kind) {
        case VKC_COPY:
            memcpy(t + to, s + so, f->n);
            break;
        case VKC_STRUCT: {
            const struct vkc_desc *sd = &vkc_descs[f->sub];
            for (unsigned k = 0; k < f->n; k++)
                conv_one(a, sd, s + so + k * src_size(sd, dir), t + to + k * dst_size(sd, dir), dir);
            break;
        }
        case VKC_PTR: {
            const char *p = *(const char *const *)(s + so), *q = p;
            if (p && cond_ok(f, s, dir)) {
                size_t n = ptr_count(f, s, dir);
                q = conv_arr(a, &vkc_descs[f->sub], p, n, dir);
                if (q != p && a->collect && !dir && !(f->flags & VKC_F_CONST)) {
                    struct wb *r = ar_alloc(a, sizeof *r);
                    r->di = f->sub;
                    r->host = q;
                    r->win = (char *)p;
                    r->n = n;
                    r->next = a->writeback;
                    a->writeback = r;
                }
            }
            *(const char **)(t + to) = q;
            break;
        }
        case VKC_CHAIN:
            *(const void **)(t + to) = conv_chain(a, *(const char *const *)(s + so), dir);
            break;
        }
    }
    if ((d->flags & VKC_CB) && !dir)
        vkc_cb_fixup(*(const uint32_t *)t, t);
}

const void *vkc_in(struct vkc_arena *a, unsigned di, const void *win, size_t n)
{
    a->collect = 1;
    const void *r = conv_arr(a, &vkc_descs[di], win, n, 0);
    a->collect = 0;
    return r;
}

const void *vkc_to_win(struct vkc_arena *a, unsigned di, const void *host, size_t n)
{
    return conv_arr(a, &vkc_descs[di], host, n, 1);
}

void *vkc_out_pre(struct vkc_arena *a, unsigned di, void *win, size_t n)
{
    return (void *)conv_arr(a, &vkc_descs[di], win, n, 0);
}

/* ------------------------------------------------------------------ results back to the program */
static void back_one(const struct vkc_desc *d, const char *h, char *w);

static void back_arr(const struct vkc_desc *d, const char *h, char *w, size_t n)
{
    for (size_t i = 0; i < n; i++)
        back_one(d, h + i * d->hsize, w + i * d->wsize);
}

/* host chain h is the conversion of the program's chain w (unknown structures dropped) */
static void back_chain(const char *h, char *w)
{
    const struct vkc_desc *d = NULL;
    while (w && (!(d = vkc_find(*(const uint32_t *)w)) || (d->flags & VKC_BAD)))
        w = (char *)NEXT(w);
    if (w && h)
        back_one(d, h, w);
}

/* host structure h -> the program's structure w.  Pointers and pNext chains of the program stay as they
 * are; the data they lead to is copied back (unless read-only) */
static void back_one(const struct vkc_desc *d, const char *h, char *w)
{
    unsigned pos = 0; /* a walk-only structure: bytes before this offset are copied */
    const struct vkc_field *f = fields(d);
    for (unsigned i = 0; i < d->nfields; i++, f++) {
        if (!(d->flags & VKC_D)) {
            if (f->woff > pos)
                memcpy(w + pos, h + pos, f->woff - pos);
            pos = f->woff + (f->kind == VKC_STRUCT ? f->n * vkc_descs[f->sub].wsize : 4);
        }
        switch (f->kind) {
        case VKC_COPY:
            memcpy(w + f->woff, h + f->hoff, f->n);
            break;
        case VKC_STRUCT: {
            const struct vkc_desc *sd = &vkc_descs[f->sub];
            for (unsigned k = 0; k < f->n; k++)
                back_one(sd, h + f->hoff + k * sd->hsize, w + f->woff + k * sd->wsize);
            break;
        }
        case VKC_PTR: {
            const char *hp = *(const char *const *)(h + f->hoff), *wp = *(const char *const *)(w + f->woff);
            if (!(f->flags & VKC_F_CONST) && hp && wp && hp != wp)
                back_arr(&vkc_descs[f->sub], hp, (char *)wp, ptr_count(f, h, 1));
            break;
        }
        case VKC_CHAIN: {
            const char *hp = *(const char *const *)(h + f->hoff), *wp = *(const char *const *)(w + f->woff);
            if (hp && wp && hp != wp)
                back_chain(hp, (char *)wp);
            break;
        }
        }
    }
    if (!(d->flags & VKC_D) && d->wsize > pos)
        memcpy(w + pos, h + pos, d->wsize - pos);
}

void vkc_out_post(unsigned di, void *host, void *win, size_t n)
{
    if (host != win && host && win)
        back_arr(&vkc_descs[di], host, win, n);
}
