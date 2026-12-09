// SPDX-License-Identifier: GPL-2.0
/*
 * ntk.c - anywin runtime kernel shim: the ntoskrnl subset a translated
 * driver may use, provided as a Linux module.
 *
 * A translated driver is a copy of its Windows image with ELF relocations;
 * its imports bind to the symbols below. The wrappers carry the Microsoft
 * x64 calling convention (ms_abi), because the translated code calls with
 * it; on the inside they are ordinary kernel code.
 *
 * General Win32 mechanisms only: nothing here knows which driver is being
 * translated.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/kernel.h>
#include <asm/types.h>
#include <asm/fpu/api.h>
#include <linux/timekeeping.h>
#include <linux/atomic.h>
#include <linux/percpu.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/io.h>
#include <linux/memremap.h>

/* The stubs hold a kernel FPU section for the whole translated call: the
 * image executes SSE instructions there. Everything the shim does inside
 * that section must therefore not sleep, so every shim call that can sleep
 * (mutexes, GFP_KERNEL allocation, mapping, the PCI bus) closes and reopens
 * the section around itself with this wrapper. The stubs guarantee the
 * section is held on every path that reaches the shim from the image.
 *
 * The lifecycle hooks the stub itself calls (awnt_driver_release and the
 * drain helpers it runs) are NOT in that section: the stub opens the section
 * around the image call and the driver's unload only. Those helpers must use
 * plain kernel calls, never this wrapper, or the section is closed without
 * having been opened. */
#define AWNT_MAY_SLEEP(expr_) \
	do { \
		kernel_fpu_end(); \
		expr_; \
		kernel_fpu_begin(); \
	} while (0)

#include <linux/pci.h>

#include "ntk_abi.h"

/* the shim's exports keep the Microsoft x64 convention: the translated
 * code calls them through the IAT in the Microsoft convention */
#ifndef NTCALL
#define NTCALL __attribute__((ms_abi))
#endif

/* the kernel-visible surface; prototypes keep the module build honest */
NTCALL void *awnt_driver_object(void);
NTCALL void *awnt_regpath(void);
NTCALL void awnt_driver_unload(void);
NTCALL void awnt_fpu_enter(void);
NTCALL void awnt_fpu_leave(void);
NTCALL long awnt_driver_claim(void);
static void awnt_dev_drain(void);
static void awnt_map_drain(void);
NTCALL void awnt_driver_release(void);
NTCALL NTSTATUS ntk_dbg_impl(const char *fmt, const void *desc);
NTCALL NTSTATUS ntk_dbg_impl_ex(const char *fmt, const void *desc);

/* the translated drivers are x86-64 only at this point */
#ifdef CONFIG_X86_64
#define NTCALL __attribute__((ms_abi))
#else
#error "the translated drivers are x86-64 only right now"
#endif

/* ---------- initialization/cleanup hooks the generated stub calls ---------- */

static DRIVER_OBJECT awnt_drvobj;
static bool awnt_driver_live;
static atomic_t awnt_driver_claimed = ATOMIC_INIT(0);

/* A map the driver asked for, with the kind recorded so the unmap calls the
 * matching kernel teardown (memremap pairs with memunmap, ioremap with
 * iounmap). The shim never lets a mapped window outlive the record of it. */
struct awnt_map {
	void *base;
	unsigned long long size;
	int cached;
	struct awnt_map *next;
};
static struct awnt_map *awnt_maps;
static DEFINE_MUTEX(awnt_mapmux);

/* the shim keeps a single emulated DRIVER_OBJECT and reports a single
 * registry path, so a second translated driver loading concurrently would
 * race its DriverEntry on shared shim state. The generated stub claims
 * before DriverEntry and releases on exit or on a failed DriverEntry; a
 * second concurrent driver then fails its init_module with -EBUSY instead
 * of running against the first one's object. */
NTCALL long awnt_driver_claim(void)
{
	return atomic_xchg(&awnt_driver_claimed, 1) ? -EBUSY : 0;
}

static void awnt_pool_drain(void);

NTCALL void awnt_driver_release(void)
{
	/* the claim is over: what the failed driver left behind (devices,
	 * symbolic links, mapped windows) cannot outlive it */
	awnt_dev_drain();
	awnt_map_drain();
	awnt_pool_drain();
	atomic_set(&awnt_driver_claimed, 0);
}

static void awnt_map_drain(void)
{
	struct awnt_map *m, *nx;

	mutex_lock(&awnt_mapmux);
	m = awnt_maps;
	awnt_maps = NULL;
	mutex_unlock(&awnt_mapmux);
	while (m) {
		nx = m->next;
		pr_warn("anywin: unmapping a window a driver left open (%px)\n", m->base);
		if (m->cached)
			memunmap(m->base);
		else
			iounmap(m->base);
		kfree(m);
		m = nx;
	}
}

NTCALL void *awnt_driver_object(void)
{
	memset(&awnt_drvobj, 0, sizeof awnt_drvobj);
	awnt_drvobj.Type = 4; /* IO_TYPE_DRIVER on Windows */
	awnt_drvobj.Size = sizeof awnt_drvobj;
	static const WCHAR_ drvname[] = L"\\Driver\\anywin";
	awnt_drvobj.DriverName.Buffer = (WCHAR_ *)drvname;
	awnt_drvobj.DriverName.Length = (sizeof drvname / sizeof(WCHAR_) - 1) * sizeof(WCHAR_);
	awnt_drvobj.DriverName.MaximumLength = sizeof drvname;
	awnt_driver_live = true;
	return &awnt_drvobj;
}

NTCALL void *awnt_regpath(void)
{
	/* the registry path the shim reports for the driver; a translated
	 * driver may read it, the shim does not implement a registry */
	static WCHAR_ path[] = L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\anywin";
	static UNICODE_STRING us = { 0, 0, NULL };
	if (!us.Buffer) {
		us.Buffer = path;
		us.Length = (sizeof path) - sizeof(WCHAR_);
		us.MaximumLength = sizeof path;
	}
	return &us;
}

NTCALL void awnt_driver_unload(void)
{
	if (awnt_driver_live && awnt_drvobj.DriverUnload) {
		pr_info("anywin: calling the driver's unload\n");
		awnt_drvobj.DriverUnload(&awnt_drvobj);
	} else
		pr_info("anywin: the driver registered no unload routine (obj %px, MJ0 %px, field 0x68 = %px)\n",
		        &awnt_drvobj, *(void **)((char *)&awnt_drvobj + 0x70),
		        *(void **)((char *)&awnt_drvobj + 0x68));
	awnt_driver_live = false;
}

NTCALL void awnt_fpu_enter(void)
{
	kernel_fpu_begin();
}

NTCALL void awnt_fpu_leave(void)
{
	kernel_fpu_end();
}

/* ---------- DbgPrint: narrow formatting with the NT extensions ---------- */

/* Convert UTF-16LE to an ASCII-safe narrow buffer. Code points above 127
 * print as '?': the shim does not carry a full UTF conversion kernel-side.
 *
 * Every caller supplies its own storage. A per-CPU scratch buffer looked
 * cheaper, but DbgPrint is reachable from DriverUnload with preemption
 * enabled: after the conversion returns and before the caller copies it out,
 * a preemption followed by another conversion on the same CPU would overwrite
 * the text. Storage owned by the call cannot be taken away from it. */
#define NTK_WBUF_SZ 512

static const char *ntk_widen(const WCHAR_ *w, unsigned long long maxch,
			     char *out, size_t cap)
{
	size_t k = 0;
	for (unsigned long long i = 0; i < maxch && w && w[i]; i++) {
		WCHAR_ c = w[i];
		out[k++] = c < 128 ? (char)c : '?';
		if (k + 1 >= cap)
			break;
	}
	if (!w)
		k = 0;
	out[k] = 0;
	return out;
}

/* a UNICODE_STRING argument (Length/MaximumLength are bytes) */
static const char *ntk_wstring(const UNICODE_STRING *us, char *out, size_t cap)
{
	if (!us)
		return "(null)";
	if (us->Length > us->MaximumLength || !us->Buffer)
		return "<bad UNICODE_STRING>";
	return ntk_widen(us->Buffer, us->Length / sizeof(WCHAR_), out, cap);
}

/* the narrow %Z: the ANSI_STRING's bytes (Buffer, Length bytes), copied
 * because the caller's string may not outlive the printk call */
static const char *ntk_ansichar(const ANSI_STRING *as, char *out, size_t cap)
{
	size_t k = 0;
	if (!as || !as->Buffer || as->Length == 0)
		return "";
	for (size_t i = 0; i < (size_t)as->Length; i++) {
		out[k++] = as->Buffer[i];
		if (k + 1 >= cap)
			break;
	}
	out[k] = 0;
	return out;
}

#define NTFMT_MAXOUT 1024
/* the descriptor the assembly fills: DbgPrint writes 11 variadic slots
 * (rdx, r8, r9 and eight stack arguments) and DbgPrintEx 12 (compid, level,
 * r9 and eight stack arguments). The struct is sized for the larger one so
 * no argument the wrapper saved is dropped on the floor. */
#define NTARG_SLOTS 12

enum { NTFMT_V_OK = 0, NTFMT_V_TRUN = 1 };

/* the variadic entry points are assembly (ntk_ms.S): clang refuses va_start
 * in ms_abi functions and some kernels build with clang. The assembly hands
 * the formatter a Microsoft argument descriptor: 8-byte units, integers
 * already in them (32-bit integer arguments sit in the low half), pointers
 * whole. The formatter walks it by the format string and never touches a
 * slot the format does not ask for. */
typedef struct {
    u64 slot[NTARG_SLOTS];
} ntargs;

static u64 ntarg_take(ntargs *a, int *pos)
{
	/* a format cannot reach past the slots the assembly recorded without
	 * containing more conversions than arguments: the tool refuses such a
	 * driver at translation time; walking past yields zeros, not faults */
	if (*pos >= NTARG_SLOTS)
		return 0;
	return a->slot[(*pos)++];
}

/* one narrow-format conversion, rendered into out[o:] with at most cap bytes.
 * Returns the index of the first format byte after the conversion. */
static int ntfmt_put(char *out, size_t cap, size_t *o, const char *s, size_t n)
{
    if (*o + n + 1 > cap) {
        out[*o] = 0;
        return NTFMT_V_TRUN;
    }
    memcpy(out + *o, s, n);
    *o += n;
    out[*o] = 0;
    return NTFMT_V_OK;
}

#define TAKE(a_) ntarg_take(&a_->arg, &a_->pos)

typedef struct {
	ntargs arg;
	int pos;
} ntwalk;

static size_t ntfmt_one(const char *fmt, size_t i, size_t flen, ntwalk *w,
			char *out, size_t cap, size_t *o)
{
	size_t s0 = i;
	/* the '%' was consumed by the caller */
	int left = 0, plus = 0, space = 0, alt = 0, zero = 0;
	for (;;) {
		if (i >= flen)
			return i; /* dangling '%': print nothing, advance past it */
		char f = fmt[i];
		if (f == '-') { left = 1; i++; }
		else if (f == '+') { plus = 1; i++; }
		else if (f == ' ') { space = 1; i++; }
		else if (f == '#') { alt = 1; i++; }
		else if (f == '0') { zero = 1; i++; }
		else break;
	}
	long width = 0;
	if (i < flen && fmt[i] == '*') {
		width = (long)(int)TAKE(w);
		i++;
	} else
		while (i < flen && fmt[i] >= '0' && fmt[i] <= '9')
			width = width * 10 + fmt[i++] - '0';
	long prec = -1;
	if (i < flen && fmt[i] == '.') {
		i++;
		if (i < flen && fmt[i] == '*') {
			i++;
			prec = (long)(int)TAKE(w); /* the '*' takes an int argument */
		} else {
			prec = 0;
			while (i < flen && fmt[i] >= '0' && fmt[i] <= '9')
				prec = prec * 10 + fmt[i++] - '0';
			if (prec > 40)
				prec = 40; /* num[] has room for this and the digits */
		}
	}
	if (i >= flen)
		return i;
	/* length modifiers: Microsoft long is 32 bits */
	int l32 = 0, l64 = 0, wide = 0;
	for (;;) {
		if (i >= flen)
			return i;
		char f = fmt[i];
		if (f == 'I') { /* I64 sizes the argument 64 bits, I32 is 32 */
			if (i + 2 < flen && fmt[i + 1] == '6' && fmt[i + 2] == '4') {
				l64 = 1;
				i += 3;
			} else {
				l32 = 1;
				i++;
			}
			continue;
		}
		if (f == 'w') { wide = 1; i++; continue; } /* %ws, %wZ: wide, sizes like %S/%Z */
		if (f == 'l') {
			if (i + 1 < flen && fmt[i + 1] == 'l') { l64 = 1; i += 2; }
			else { l32 = 1; i++; }
			continue;
		}
		if (f == 'h' || f == 'j' || f == 'z' || f == 't' || f == 'L') {
			l32 = 1;
			i++;
			continue;
		}
		break;
	}
	if (i >= flen)
		return i;
	char cv = fmt[i];
	/* digits into a local buffer, then padded below */
	char num[96];
	/* %S/%W/%wZ conversions land here: storage owned by this call */
	char widebuf[NTK_WBUF_SZ];
	const char *s = NULL;
	char sign = 0;
	unsigned long long uv = 0;
	int base = 10;
	switch (cv) {
	case 'Z': case 'z':
		/* plain %Z is an ANSI_STRING (narrow); %wZ a UNICODE_STRING */
		if (wide)
			s = ntk_wstring((UNICODE_STRING *)(uintptr_t)TAKE(w), widebuf, sizeof widebuf);
		else
			s = ntk_ansichar((ANSI_STRING *)(uintptr_t)TAKE(w), widebuf, sizeof widebuf);
		i++;
		break;
	case 'S': case 'W':
		s = ntk_widen((WCHAR_ *)(uintptr_t)TAKE(w), 1ull << 40, widebuf, sizeof widebuf);
		i++;
		break;
	case 's': {
		if (wide) {
			s = ntk_widen((WCHAR_ *)(uintptr_t)TAKE(w),
				      prec >= 0 ? (unsigned long long)prec : 1ull << 40,
				      widebuf, sizeof widebuf);
		} else {
			s = (const char *)(uintptr_t)TAKE(w);
			if (s && prec >= 0) {
				/* %.Ns: read at most prec bytes */
				size_t n = strnlen(s, (size_t)prec);
				if (n > sizeof num - 1)
					n = sizeof num - 1;
				memcpy(num, s, n);
				num[n] = 0;
				s = num;
			}
		}
		if (!s)
			s = "(null)";
		i++;
		break;
	}
	case 'p':
		uv = TAKE(w);
		base = 16;
		alt = 1;
		i++;
		break;
	case 'c':
		num[0] = (char)TAKE(w);
		num[1] = 0;
		s = num;
		i++;
		break;
	case 'd': case 'i': {
		long long sv = l64 ? (long long)TAKE(w)
				   : (long long)(int)TAKE(w);
		if (sv < 0) {
			sign = '-';
			uv = (unsigned long long)(-sv);
		} else
			uv = (unsigned long long)sv;
		if (plus && sv >= 0)
			sign = '+';
		else if (space && sv >= 0)
			sign = ' ';
		i++;
		break;
	}
	case 'u':
		uv = l64 ? TAKE(w) : (unsigned int)TAKE(w);
		i++;
		break;
	case 'o':
		uv = l64 ? TAKE(w) : (unsigned int)TAKE(w);
		base = 8;
		if (alt)
			zero = 1; /* %#o prints a leading 0 */
		i++;
		break;
	case 'x': case 'X':
		uv = l64 ? TAKE(w) : (unsigned int)TAKE(w);
		base = 16;
		i++;
		break;
	default:
		/* an unknown conversion: consume one argument to stay aligned and
		 * print an explicit marker */
		(void)TAKE(w);
		char mark[8] = "<%?>";
		mark[2] = cv;
		s = mark;
		i++;
		break;
	}
	/* render: digits only, reversed in body; sign and base prefix join in
	 * the assembly step together with the precision zero padding */
	char body[80];
	size_t bl = 0;
	char pre[2] = {0, 0};
	if (!s && base != 10) {
		const char *dig = cv == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
		if (alt) {
			if (base == 8)
				pre[0] = '0';
			else {
				pre[0] = '0';
				pre[1] = cv == 'X' ? 'X' : 'x'; /* %p also gets 0x */
			}
		}
		do {
			body[bl++] = dig[uv & (unsigned)(base == 16 ? 15 : 7)];
			uv >>= base == 16 ? 4 : 3;
		} while (uv);
	} else if (!s) {
		const char dig[] = "0123456789";
		do {
			body[bl++] = dig[uv % 10];
			uv /= 10;
		} while (uv);
	}
	if (!s) {
		for (size_t p = 0, b = bl - 1; p < b; p++, b--) {
			char t = body[p];
			body[p] = body[b];
			body[b] = t;
		}
		num[0] = 0;
		size_t tl = 0;
		if (sign)
			num[tl++] = sign;
		if (pre[0]) {
			num[tl++] = pre[0];
			if (pre[1])
				num[tl++] = pre[1];
		}
		while (prec >= 0 && (size_t)prec > bl)
			num[tl++] = '0', prec--;
		memcpy(num + tl, body, bl);
		tl += bl;
		num[tl] = 0;
		s = num;
		sign = 0; /* already in the body */
	}
	size_t room = cap - *o;
	size_t sl = s ? strnlen(s, room) : 0;
	/* precision for strings truncates */
	if (s && prec >= 0 && (cv == 's' || cv == 'S' || cv == 'W' || cv == 'Z' || cv == 'z') &&
	    sl > (size_t)prec)
		sl = (size_t)prec;
	/* an alternate base prefix never sits after zero padding */
	char pad = zero && base == 10 && !left && prec < 0 && !alt ? '0' : ' ';
	size_t total = sl + (sign ? 1 : 0);
	if (total < (size_t)(width < 0 ? 0 : width) && !left) {
		char p = pad;
		if (p == '0' && sign) {
			/* the sign goes before the zero padding */
			if (ntfmt_put(out, cap, o, &sign, 1))
				return i;
			sign = 0;
		}
		for (size_t w = total; w < (size_t)width; w++)
			if (ntfmt_put(out, cap, o, &p, 1))
				return i;
	}
	if (sign && ntfmt_put(out, cap, o, &sign, 1))
		return i;
	if (s && ntfmt_put(out, cap, o, s, sl))
		return i;
	if (left && total < (size_t)(width < 0 ? 0 : width))
		for (size_t w = total; w < (size_t)width; w++)
			if (ntfmt_put(out, cap, o, " ", 1))
				return i;
	(void)s0;
	return i;
}

/* convert one whole NT format into a narrow kernel buffer; the descriptor is
 * walked in step with the format and every slot it uses is consumed once */
static size_t ntfmt_convert(const char *fmt, const ntargs *a, char *out, size_t cap)
{
	size_t i = 0, o = 0, flen = strlen(fmt);
	ntwalk w;
	memcpy(&w.arg, a, sizeof w.arg);
	w.pos = 0;
	out[0] = 0;
	while (i < flen) {
		char c = fmt[i];
		if (c != '%') {
			if (ntfmt_put(out, cap, &o, &c, 1))
				break;
			i++;
			continue;
		}
		i++;
		if (i < flen && fmt[i] == '%') {
			if (ntfmt_put(out, cap, &o, "%", 1))
				break;
			i++;
			continue;
		}
		i = ntfmt_one(fmt, i, flen, &w, out, cap, &o);
	}
	return o;
}

static void ntk_dbg_impl_common(const char *prefix, const char *fmt, const ntargs *a)
{
	char conv[NTFMT_MAXOUT];
	ntfmt_convert(fmt, a, conv, sizeof conv);
	printk(KERN_DEBUG "%s%s\n", prefix, conv);
}

/* called by ntk_ms.S: rdi = fmt, rsi = descriptor (slots after the first).
 * DbgPrint's wrapper saves rdx, r8, r9 and eight stack arguments: 11 slots.
 * Every slot the formatter may walk is initialized; the rest stay zero, so a
 * format with more conversions than arguments prints zeros instead of
 * reading uninitialized stack. */
#define NTDESC_SLOTS_DBGPRINT 11

NTCALL NTSTATUS ntk_dbg_impl(const char *fmt, const void *desc)
{
	ntargs a;

	memset(&a, 0, sizeof a);
	memcpy(&a, desc, NTDESC_SLOTS_DBGPRINT * sizeof(u64));
	ntk_dbg_impl_common("", fmt, &a);
	return STATUS_SUCCESS;
}

/* the descriptor of DbgPrintEx carries compid (slot 1) and level (slot 2), so
 * 9 slots of variadic arguments follow them: r9 and the eight stack slots. */
#define NTDESC_SLOTS_DBGPRINTEX 9

NTCALL NTSTATUS ntk_dbg_impl_ex(const char *fmt, const void *desc)
{
	const u64 *d = desc;
	char prefix[32];
	ntargs a;

	snprintf(prefix, sizeof prefix, "[%llx,%llx] ",
		 (unsigned long long)d[0], (unsigned long long)d[1]);
	memset(&a, 0, sizeof a);
	memcpy(&a, d + 2, NTDESC_SLOTS_DBGPRINTEX * sizeof(u64));
	ntk_dbg_impl_common(prefix, fmt, &a);
	return STATUS_SUCCESS;
}

/* DbgPrint and DbgPrintEx return STATUS_SUCCESS on Windows; the wrappers in
 * ntk_ms.S put that in eax explicitly, so a driver testing the result takes
 * the success branch. */
/* ---------- pool ---------- */

/* Windows pool allocations carry a tag the driver may free with; a small
 * header keeps the tag so ExFreePoolWithTag can verify it. */
struct poolhdr {
	u64 magic;
	u64 tag;
	u64 size;
	struct poolhdr *next;
};

#define POOL_MAGIC 0x616E7977696E706full /* "anywinpo" */

/* outstanding allocations: a failed DriverEntry must not leak what it
 * allocated; the release drains what the driver never freed */
static struct poolhdr *awnt_pool;
static DEFINE_MUTEX(awnt_poolmux);

static void awnt_pool_drain(void)
{
	struct poolhdr *h;

	mutex_lock(&awnt_poolmux);
	h = awnt_pool;
	awnt_pool = NULL;
	mutex_unlock(&awnt_poolmux);
	while (h) {
		struct poolhdr *nx = h->next;
		pr_warn("anywin: ntk: draining a %llu-byte pool block the driver never freed\n",
		        (unsigned long long)h->size);
		kfree(h);
		h = nx;
	}
}

NTCALL void *ExAllocatePoolWithTag(int pooltype, unsigned long long nbytes, unsigned long tag)
{
	switch (pooltype) {
	case NonPagedPool:
	case PagedPool:
	case NonPagedPoolNx:
		break;
	default:
		pr_err("anywin: ntk: ExAllocatePoolWithTag with pool type %d is not provided; "
		       "asked for by a translated driver\n", pooltype);
		return NULL;
	}
	if (nbytes == 0 || nbytes > KMALLOC_MAX_SIZE) {
		pr_err("anywin: ntk: ExAllocatePoolWithTag size %llu rejected\n", nbytes);
		return NULL;
	}
	struct poolhdr *h;
	AWNT_MAY_SLEEP(h = kmalloc(sizeof *h + nbytes, GFP_KERNEL));
	if (!h)
		return NULL;
	h->magic = POOL_MAGIC;
	h->tag = tag;
	h->size = nbytes;
	AWNT_MAY_SLEEP(mutex_lock(&awnt_poolmux));
	h->next = awnt_pool;
	awnt_pool = h;
	mutex_unlock(&awnt_poolmux);
	return h + 1;
}

NTCALL void ExFreePoolWithTag(void *p, unsigned long tag)
{
	if (!p)
		return;
	struct poolhdr *h = (struct poolhdr *)p - 1;
	if (h->magic != POOL_MAGIC || h->tag != tag) {
		pr_err("anywin: ntk: ExFreePoolWithTag with a wrong tag %.4s (expected %.4s): "
		       "the driver freed a pointer it does not own\n",
		       (const char *)&tag, (const char *)&h->tag);
		return;
	}
	AWNT_MAY_SLEEP(mutex_lock(&awnt_poolmux));
	{
		struct poolhdr **pp;
		for (pp = &awnt_pool; *pp && *pp != h; pp = &(*pp)->next)
			;
		if (*pp)
			*pp = h->next;
	}
	mutex_unlock(&awnt_poolmux);
	kfree(h);
}

/* ---------- runtime library ---------- */

NTCALL void RtlInitUnicodeString(PUNICODE_STRING s, PCWSTR src)
{
	s->Buffer = (WCHAR_ *)src;
	if (src) {
		size_t n = 0;
		while (src[n])
			n++;
		s->Length = (USHORT)(n * sizeof(WCHAR_));
		s->MaximumLength = (USHORT)(s->Length + sizeof(WCHAR_));
	} else {
		s->Length = 0;
		s->MaximumLength = 0;
	}
}

NTCALL void RtlInitAnsiString(PANSI_STRING s, const char *src)
{
	s->Buffer = (char *)src;
	if (src) {
		size_t n = strlen(src);
		s->Length = (USHORT)n;
		s->MaximumLength = (USHORT)(n + 1);
	} else {
		s->Length = 0;
		s->MaximumLength = 0;
	}
}

/* ---------- time ---------- */

NTCALL void KeQuerySystemTime(LARGE_INTEGER *out)
{
	/* Windows SYSTEMTIME counts 100 ns ticks from 1601-01-01; Linux real
	 * time counts nanoseconds from 1970-01-01 */
	u64 ns = ktime_get_real_ns();
	out->QuadPart = (long long)(ns / 100 + 116444736000000000ull);
}

/* ---------- device objects and names ---------- */

/* The device objects a translated driver creates: real WDM-shaped DEVICE_OBJECT
 * headers, a kernel allocation for the extension, and the name the driver
 * asked for. They live while the driver's claim is held; the unload path of
 * a well-behaved driver deletes them, and the release path of every driver
 * drains what is left so a failed driver cannot leak kernel memory. */
struct awnt_dev {
	DEVICE_OBJECT dobj;            /* the header the driver sees */
	UNICODE_STRING own_name;       /* our copy of \Device\<name> */
	struct awnt_dev *next;
};
static struct awnt_dev *awnt_devs;

static DEFINE_MUTEX(awnt_domux);

struct awnt_link {
	struct list_head node;
	char *link;                     /* the symbolic link name, as UTF-16 bytes */
	unsigned len;                   /* bytes, without a terminator */
};
static LIST_HEAD(awnt_links);

static void awnt_dev_relink(PDRIVER_OBJECT drv)
{
	/* the Windows driver chain: the driver object points at the newest
	 * device and each device links the one created after it, so the chain
	 * is rebuilt from our newest-first list every time it changes. The
	 * owning driver object is explicit: an empty list must publish NULL,
	 * not leave the last deleted device's address dangling in it. */
	void *prev = NULL;
	struct awnt_dev *d;

	for (d = awnt_devs; d; d = d->next) {
		d->dobj.NextDevice = prev;
		prev = &d->dobj;
		drv = d->dobj.DriverObject;
	}
	drv->DeviceObject = prev;
}

static void awnt_dev_drain(void)
{
	/* release path: drop everything a misbehaving driver left behind */
	struct awnt_link *l, *lt;
	struct awnt_dev *d;

	mutex_lock(&awnt_domux);
	d = awnt_devs;
	awnt_devs = NULL;
	mutex_unlock(&awnt_domux);
	while (d) {
		struct awnt_dev *nx = d->next;
		if (d->dobj.DriverObject)
			((PDRIVER_OBJECT)d->dobj.DriverObject)->DeviceObject = NULL;
		kfree(d);
		d = nx;
	}
	list_for_each_entry_safe(l, lt, &awnt_links, node) {
		list_del(&l->node);
		kfree(l);
	}
}

NTCALL NTSTATUS IoCreateDevice(void *driver, ULONG extsize,
                               PUNICODE_STRING name, int devtype,
                               ULONG devchars, int exclusive, void **out)
{
	struct awnt_dev *d, *q;
	NTSTATUS st = STATUS_SUCCESS;
	unsigned long alloc;

	if (!out)
		return STATUS_UNSUCCESSFUL;
	*out = NULL;
	if (extsize > 16u * 1024 * 1024) {
		/* a device extension larger than 16 MiB has no business crossing
		 * the shim; refuse rather than trust the driver's arithmetic */
		pr_warn("anywin: IoCreateDevice extension size %u refused\n", extsize);
		return STATUS_INSUFFICIENT_RES;
	}
	AWNT_MAY_SLEEP(mutex_lock(&awnt_domux));
	/* only named devices collide: WDM allows any number of unnamed ones */
	if (name && name->Length)
		for (q = awnt_devs; q; q = q->next) {
			if (q->own_name.Length == name->Length &&
			    memcmp(name->Buffer, q->own_name.Buffer, name->Length) == 0) {
				st = STATUS_OBJECT_NAME_COLLISION;
				goto done;
			}
		}
	alloc = sizeof *d + extsize + (name ? name->Length : 0);
	AWNT_MAY_SLEEP(d = kzalloc(alloc, GFP_KERNEL));
	if (!d) {
		st = STATUS_INSUFFICIENT_RES;
		goto done;
	}
	if (name && name->Length) {
		char *nm = (char *)d + sizeof *d + extsize;
		memcpy(nm, name->Buffer, name->Length);
		d->own_name.Buffer = (WCHAR_ *)nm;
		d->own_name.Length = name->Length;
		/* the stored copy is not NUL-terminated: MaximumLength mirrors the
		 * driver's only where it fits inside the allocation */
		d->own_name.MaximumLength = name->Length;
	}
	d->dobj.Type = IO_TYPE_DEVICE;
	d->dobj.Size = (unsigned short)sizeof(DEVICE_OBJECT);
	d->dobj.DriverObject = driver;
	d->dobj.DeviceType = devtype;
	d->dobj.Characteristics = devchars;
	d->dobj.Flags = DO_DEVICE_INITIALIZING;
	if (extsize)
		d->dobj.DeviceExtension = (char *)d + sizeof *d;
	d->next = awnt_devs;
	awnt_devs = d;
	awnt_dev_relink((PDRIVER_OBJECT)driver);
	*out = &d->dobj;
	char wbuf[NTK_WBUF_SZ];
	pr_info("anywin: device %s created\n", ntk_wstring(name, wbuf, sizeof wbuf));
done:
	mutex_unlock(&awnt_domux);
	return st;
}

NTCALL void IoDeleteDevice(void *device)
{
	struct awnt_dev **pp, *d = device
	                          ? container_of(device, struct awnt_dev, dobj)
	                          : NULL;

	if (!d)
		return;
	AWNT_MAY_SLEEP(mutex_lock(&awnt_domux));
	for (pp = &awnt_devs; *pp && *pp != d; pp = &(*pp)->next)
		;
	if (*pp) {
		char wbuf[NTK_WBUF_SZ];
		pr_info("anywin: device %s deleted\n",
			ntk_wstring(&d->own_name, wbuf, sizeof wbuf));
		*pp = d->next;
		awnt_dev_relink((PDRIVER_OBJECT)d->dobj.DriverObject);
		kfree(d);
	} else {
		pr_warn_ratelimited("anywin: IoDeleteDevice on an unknown object\n");
	}
	mutex_unlock(&awnt_domux);
}

NTCALL NTSTATUS IoCreateSymbolicLink(PUNICODE_STRING link, PUNICODE_STRING target)
{
	struct awnt_link *l, *q;

	if (!link || !link->Length || link->Length > 1024)
		return STATUS_UNSUCCESSFUL;
	AWNT_MAY_SLEEP(mutex_lock(&awnt_domux));
	list_for_each_entry(q, &awnt_links, node) {
		if (q->len == (unsigned)link->Length &&
		    memcmp(q->link, link->Buffer, link->Length) == 0) {
			mutex_unlock(&awnt_domux);
			return STATUS_OBJECT_NAME_COLLISION;
		}
	}
	AWNT_MAY_SLEEP(l = kzalloc(sizeof *l + link->Length, GFP_KERNEL));
	if (!l) {
		mutex_unlock(&awnt_domux);
		return STATUS_INSUFFICIENT_RES;
	}
	l->link = (char *)(l + 1);
	l->len = link->Length;
	memcpy(l->link, link->Buffer, link->Length);
	list_add(&l->node, &awnt_links);
	char wbuf[NTK_WBUF_SZ];
	pr_info("anywin: symlink %s created\n", ntk_wstring(link, wbuf, sizeof wbuf));
	mutex_unlock(&awnt_domux);
	return STATUS_SUCCESS;
}

NTCALL NTSTATUS IoDeleteSymbolicLink(PUNICODE_STRING link)
{
	struct awnt_link *l, *tmp;
	NTSTATUS st = STATUS_OBJECT_NAME_NOT_FOUND;

	if (!link || !link->Length)
		return st;
	AWNT_MAY_SLEEP(mutex_lock(&awnt_domux));
	list_for_each_entry_safe(l, tmp, &awnt_links, node) {
		if (l->len == (unsigned)link->Length &&
		    memcmp(l->link, link->Buffer, link->Length) == 0) {
			char wbuf[NTK_WBUF_SZ];
			pr_info("anywin: symlink %s deleted\n",
				ntk_wstring(link, wbuf, sizeof wbuf));
			list_del(&l->node);
			kfree(l);
			st = STATUS_SUCCESS;
			break;
		}
	}
	mutex_unlock(&awnt_domux);
	return st;
}

/* ---------- physical memory ---------- */

NTCALL void *MmMapIoSpace(LARGE_INTEGER phys, ULONG64 nbytes, ULONG cache)
{
	struct awnt_map *m;
	void *base = NULL;

	if (!nbytes)
		return NULL;
	if (nbytes > 256ull * 1024 * 1024) {
		pr_warn("anywin: MmMapIoSpace of %llu bytes refused (cap 256 MiB)\n",
		        (unsigned long long)nbytes);
		return NULL;
	}
	if (cache == MmCached)
		AWNT_MAY_SLEEP(base = memremap((phys_addr_t)phys.QuadPart, (size_t)nbytes, MEMREMAP_WB));
	else
		AWNT_MAY_SLEEP(base = ioremap((phys_addr_t)phys.QuadPart, (size_t)nbytes));
	if (!base)
		return NULL;
	AWNT_MAY_SLEEP(m = kzalloc(sizeof *m, GFP_KERNEL));
	if (!m) {
		if (cache == MmCached)
			AWNT_MAY_SLEEP(memunmap(base));
		else
			AWNT_MAY_SLEEP(iounmap(base));
		return NULL;
	}
	m->base = base;
	m->size = nbytes;
	m->cached = (cache == MmCached);
	AWNT_MAY_SLEEP(mutex_lock(&awnt_mapmux));
	m->next = awnt_maps;
	awnt_maps = m;
	mutex_unlock(&awnt_mapmux);
	return base;
}

NTCALL void MmUnmapIoSpace(void *base, ULONG64 nbytes)
{
	struct awnt_map **pp, *hit = NULL;

	if (!base)
		return;
	AWNT_MAY_SLEEP(mutex_lock(&awnt_mapmux));
	for (pp = &awnt_maps; *pp; pp = &(*pp)->next) {
		if ((*pp)->base == base && (*pp)->size == nbytes) {
			hit = *pp;
			*pp = hit->next;
			break;
		}
	}
	mutex_unlock(&awnt_mapmux);
	if (!hit) {
		pr_warn_ratelimited("anywin: MmUnmapIoSpace of an untracked window\n");
		return;
	}
	if (hit->cached)
		AWNT_MAY_SLEEP(memunmap(base));
	else
		AWNT_MAY_SLEEP(iounmap(base));
	kfree(hit);
}

/* ---------- the bets a driver cannot win in kernel mode ---------- */

NTCALL void IofCompleteRequest(void *irp, int boost)
{
	/* IRPs are not emulated: an IRQL/MJ-function driver that reaches a
	 * real completion would have needed the whole I/O manager. Every call
	 * through here is loud so a silent no-op can never hide a bug. */
	pr_warn("anywin: a translated driver completed IRP %px (unimplemented)\n", irp);
}

static bool awnt_bugcheck_fatal;
module_param_named(bugcheck_fatal, awnt_bugcheck_fatal, bool, 0444);
MODULE_PARM_DESC(bugcheck_fatal,
	"escalate KeBugCheckEx to a real kernel panic (off: log only)");

NTCALL void KeBugCheckEx(ULONG code, ULONG64 a1, ULONG64 a2,
                         ULONG64 a3, ULONG64 a4)
{
	/* Windows stops the machine here. The shim cannot honestly deliver
	 * that without taking the whole host down with the driver: it logs
	 * the bugcheck loudly by default; bugcheck_fatal=1 reproduces the
	 * Windows behavior for whoever explicitly asks for it. */
	pr_emerg("anywin: KeBugCheckEx(%x, %llx, %llx, %llx, %llx) from a translated driver%s\n",
	         code, (unsigned long long)a1, (unsigned long long)a2,
	         (unsigned long long)a3, (unsigned long long)a4,
	         awnt_bugcheck_fatal ? "" : " (logged; bugcheck_fatal=1 panics)");
	if (awnt_bugcheck_fatal)
		panic("anywin: translated driver bugcheck");
}

NTCALL long __C_specific_handler(void *rec, void *frame, void *ctx,
                                 __C_SEH_DISPATCH dispatcher)
{
	/* personality stub: the kernel does not dispatch SEH exceptions through
	 * a translated image (Linux kernel faults are not caught by user
	 * handlers). An image that relies on __try at run time to catch real
	 * faults is not protected here; DriverEntry paths that never fault
	 * (the common case) work unchanged. The stub is loud if anything ever
	 * reaches it. */
	pr_warn_ratelimited("anywin: __C_specific_handler invoked (kernel mode does not dispatch SEH)\n");
	return 1; /* ExceptionContinueExecution */
}

/* ---------- HAL: legacy PCI configuration access ---------- */

/* the WDK packs PCI_SLOT_NUMBER as Device in the low five bits and
 * Function in the next three */
static struct pci_dev *awnt_pci_lookup(ULONG bus, ULONG slot)
{
	struct pci_dev *pdev;
	unsigned dev = slot & 0x1f;
	unsigned fn = (slot >> 5) & 7;

	AWNT_MAY_SLEEP(pdev = pci_get_domain_bus_and_slot(0, bus, PCI_DEVFN(dev, fn)));
	return pdev;
}

NTCALL ULONG HalGetBusDataByOffset(int bustype, ULONG bus, ULONG slot,
                                   void *buf, ULONG off, ULONG len)
{
	struct pci_dev *pdev;
	ULONG got = 0;

	if (!buf || !len)
		return 0;
	if (bustype != PCIConfiguration)
		return 0; /* the legacy bus types the shim does not carry */
	pdev = awnt_pci_lookup(bus, slot);
	if (!pdev)
		return 0;
	while (got < len) {
		unsigned cur = off + got;
		if (len - got >= 4 && !(cur & 3)) {
			u32 v;
			bool bad;
			AWNT_MAY_SLEEP(bad = pci_read_config_dword(pdev, cur, &v));
			if (bad)
				break; /* a failed access ends the transfer */
			memcpy((char *)buf + got, &v, 4);
			got += 4;
		} else if (len - got >= 2 && !(cur & 1)) {
			u16 v;
			bool bad;
			AWNT_MAY_SLEEP(bad = pci_read_config_word(pdev, cur, &v));
			if (bad)
				break;
			memcpy((char *)buf + got, &v, 2);
			got += 2;
		} else {
			u8 v;
			AWNT_MAY_SLEEP(pci_read_config_byte(pdev, cur, &v));
			((char *)buf)[got] = v;
			got += 1;
		}
	}
	pci_dev_put(pdev);
	return got;
}

NTCALL ULONG HalSetBusDataByOffset(int bustype, ULONG bus, ULONG slot,
                                   void *buf, ULONG off, ULONG len)
{
	struct pci_dev *pdev;
	ULONG put = 0;

	if (!buf || !len)
		return 0;
	if (bustype != PCIConfiguration)
		return 0;
	pdev = awnt_pci_lookup(bus, slot);
	if (!pdev)
		return 0;
	while (put < len) {
		unsigned cur = off + put;
		if (len - put >= 4 && !(cur & 3)) {
			u32 v;
			bool bad;
			memcpy(&v, (char *)buf + put, 4);
			AWNT_MAY_SLEEP(bad = pci_write_config_dword(pdev, cur, v));
			if (bad)
				break; /* a failed access ends the transfer */
			put += 4;
		} else if (len - put >= 2 && !(cur & 1)) {
			u16 v;
			bool bad;
			memcpy(&v, (char *)buf + put, 2);
			AWNT_MAY_SLEEP(bad = pci_write_config_word(pdev, cur, v));
			if (bad)
				break;
			put += 2;
		} else {
			bool bad;
			AWNT_MAY_SLEEP(bad = pci_write_config_byte(pdev, cur, ((char *)buf)[put]));
			if (bad)
				break;
			put += 1;
		}
	}
	pci_dev_put(pdev);
	return put;
}

/* ---------- the Windows kernel-mode shared data page ---------- */

/* KUSER_SHARED_DATA lives at a fixed kernel address (0xfffff78000000000 on
 * x86-64) and compilers inline its reads as a movabs of the page address
 * followed by a load through the same register. The Linux kernel has no
 * such page, so the translator rewrites the movabs immediate to this
 * shadow, and the shim provides the fields translated drivers read, in
 * Windows units: 100 ns counters since boot for the interrupt time and a
 * FILETIME (100 ns since 1601) for the wall clock. The snapshot is taken
 * when the shim loads; the translator only accepts reads directly after
 * the literal, the single-load idiom, so a frozen counter is what such a
 * driver sees. */
u8 awnt_ksd_shadow[0x1000] __aligned(0x1000);

static void awnt_ksd_fill(void)
{
	u64 boot = ktime_get_boottime_ns();
	/* convert to the Windows 100 ns unit FIRST: the epoch offset below is
	 * already counted in 100 ns units, scaling the sum would scale it twice */
	u64 real = ktime_get_real_ns() / 100 + 11644473600ull * 10000000ull;

	*(u64 *)(void *)(awnt_ksd_shadow + 0x008) = boot / 100;    /* InterruptTime */
	*(u64 *)(void *)(awnt_ksd_shadow + 0x014) = real;          /* SystemTime */
	*(u64 *)(void *)(awnt_ksd_shadow + 0x320) = boot / 100000; /* TickCountQuad */
}

static int __init awnt_init(void)
{
	awnt_ksd_fill();
	printk(KERN_INFO "anywin: ntk shim loaded\n");
	return 0;
}

static void __exit awnt_exit(void)
{
	printk(KERN_INFO "anywin: ntk shim unloaded\n");
}

module_init(awnt_init);
module_exit(awnt_exit);

/* the one data export: the shadow of the Windows kernel shared data page,
 * whose address the rewritten movabs immediates carry */
EXPORT_SYMBOL(awnt_ksd_shadow);
/* the shim ships functions only: a translated driver importing data
 * (anything the tool refused) binds here and fails the insmod */
/* hooks the generated stub of every translated driver calls */
EXPORT_SYMBOL(awnt_fpu_enter);
EXPORT_SYMBOL(awnt_fpu_leave);
EXPORT_SYMBOL(awnt_driver_claim);
EXPORT_SYMBOL(awnt_driver_release);
EXPORT_SYMBOL(awnt_driver_object);
EXPORT_SYMBOL(awnt_regpath);
EXPORT_SYMBOL(awnt_driver_unload);

EXPORT_SYMBOL(DbgPrint);
EXPORT_SYMBOL(DbgPrintEx);
EXPORT_SYMBOL(ExAllocatePoolWithTag);
EXPORT_SYMBOL(ExFreePoolWithTag);
EXPORT_SYMBOL(RtlInitUnicodeString);
EXPORT_SYMBOL(RtlInitAnsiString);
EXPORT_SYMBOL(KeQuerySystemTime);
EXPORT_SYMBOL(MmMapIoSpace);
EXPORT_SYMBOL(MmUnmapIoSpace);
EXPORT_SYMBOL(IoCreateDevice);
EXPORT_SYMBOL(IoDeleteDevice);
EXPORT_SYMBOL(IoCreateSymbolicLink);
EXPORT_SYMBOL(IoDeleteSymbolicLink);
EXPORT_SYMBOL(IofCompleteRequest);
EXPORT_SYMBOL(KeBugCheckEx);
EXPORT_SYMBOL(__C_specific_handler);
EXPORT_SYMBOL(HalGetBusDataByOffset);
EXPORT_SYMBOL(HalSetBusDataByOffset);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("anywin runtime kernel shim (ntoskrnl subset)");
