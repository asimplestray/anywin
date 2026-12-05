/* MSVC name undecorator: __unDName (msvcrt.dll, used by dbghelp's UnDecorateSymbolName and by
 * type_info::name through __std_type_info_name).
 *
 * It decodes the x64 Visual C++ scheme: functions (members, static, virtual, thunks, constructors,
 * destructors, operators, conversion operators), data, vftables and other special symbols, RTTI
 * records, templates (type, integer and address arguments), class / struct / union / enum types,
 * pointers, references (lvalue and rvalue), pointers to functions and members, arrays, and the
 * two back-reference tables (names, argument types). Output follows undname's conventions:
 *   public: virtual int __cdecl ns::Foo::bar(char const * __ptr64,int) const __ptr64
 * and the UNDNAME_* flags that change the shape (name only, no arguments, no return type, no
 * access specifiers, no member type, no MS keywords, no this-type, no class/struct keyword).
 * Local-scope names, string literals and the exotic template-argument forms are not decoded: the
 * function fails and the caller keeps the decorated name. */
#include "aw.h"
#include <stdarg.h>

#define UD_NO_MS_KEYWORDS 0x0002
#define UD_NO_FUNCTION_RETURNS 0x0004
#define UD_NO_MS_THISTYPE 0x0020
#define UD_NO_CV_THISTYPE 0x0040
#define UD_NO_ACCESS_SPECIFIERS 0x0080
#define UD_NO_MEMBER_TYPE 0x0200
#define UD_NAME_ONLY 0x1000
#define UD_NO_ARGUMENTS 0x2000
#define UD_NO_COMPLEX_TYPE 0x8000

/* a type is printed as pre [name] post: "char const * __ptr64", "int [16]", "void (__cdecl*)(void)" */
enum { K_PLAIN, K_PTR, K_ARRAY, K_FUNC };
typedef struct {
    const char *pre, *post;
    int kind;
} ty;

typedef struct {
    const char *names[10];
    int nn;
    const char *params[10];
    int np;
} bref;

#define MAXFRAG 48
typedef struct {
    const char *frag[MAXFRAG]; /* innermost first */
    int n;
} qn;

typedef struct und {
    const char *p;
    unsigned flags;
    int err;
    bref *br;
    void **mem;
    int nmem, cmem;
    int depth; /* recursion guard: nested types, templates, symbols */
    size_t total; /* bytes produced by fmt(): back-references copy strings, so output can explode */
} und;

#define MAX_OUTPUT (1u << 20)

/* next character; never advances past the terminating NUL */
static char nextc(und *u)
{
    char c = *u->p;
    if (c)
        u->p++;
    return c;
}

static void *track(und *u, void *m)
{
    if (u->nmem == u->cmem) {
        int nc = u->cmem ? u->cmem * 2 : 64;
        void **nm = realloc(u->mem, (size_t)nc * sizeof *nm);
        if (!nm) {
            free(m);
            u->err = 1;
            return NULL;
        }
        u->mem = nm;
        u->cmem = nc;
    }
    u->mem[u->nmem++] = m;
    return m;
}

static const char *fmt(und *u, const char *f, ...)
{
    va_list ap, ap2;
    va_start(ap, f);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, f, ap);
    va_end(ap);
    if (n >= 0 && (u->total += (size_t)n + 1) > MAX_OUTPUT)
        n = -1;
    char *s = n >= 0 ? malloc((size_t)n + 1) : NULL;
    if (!s || !track(u, s)) {
        u->err = 1;
        va_end(ap2);
        return "";
    }
    vsnprintf(s, (size_t)n + 1, f, ap2);
    va_end(ap2);
    return s;
}

static ty mk(const char *pre)
{
    ty t = {pre, "", K_PLAIN};
    return t;
}

/* a type without a declarator name */
static const char *ty_str(und *u, ty t)
{
    if (!*t.post)
        return t.pre;
    return t.kind == K_ARRAY ? fmt(u, "%s %s", t.pre, t.post) : fmt(u, "%s%s", t.pre, t.post);
}

/* a declaration of name with this type: "int x[16]", "void (__cdecl* fp)(void)", "char const * p" */
static const char *ty_decl(und *u, ty t, const char *name)
{
    return fmt(u, "%s %s%s", t.pre, name, t.post);
}

static int no_ms(const und *u)
{
    return (u->flags & UD_NO_MS_KEYWORDS) != 0;
}

/* ---- numbers and names --------------------------------------------------------------------- */

static long long pnum(und *u)
{
    int neg = 0;
    if (*u->p == '?') {
        neg = 1;
        u->p++;
    }
    long long v = 0;
    if (*u->p >= '0' && *u->p <= '9') {
        v = *u->p - '0' + 1;
        u->p++;
    } else {
        int any = 0;
        while (*u->p >= 'A' && *u->p <= 'P') {
            v = v * 16 + (*u->p - 'A');
            u->p++;
            any = 1;
        }
        if (*u->p != '@' || !any) {
            u->err = 1;
            return 0;
        }
        u->p++;
    }
    return neg ? -v : v;
}

static void memo_name(und *u, const char *s)
{
    if (u->br->nn < 10)
        u->br->names[u->br->nn++] = s;
}

static ty ptype(und *u);
static const char *pargs(und *u);
static const char *psym_inner(und *u);
static ty ptype_impl(und *u);
static const char *psym_impl(und *u);

#define MAX_DEPTH 160

/* the recursive entry points carry a depth guard so a hostile name cannot exhaust the stack */
static ty ptype(und *u)
{
    if (u->err) /* parsing stops after the first error */
        return mk("");
    if (u->depth >= MAX_DEPTH) {
        u->err = 1;
        return mk("");
    }
    u->depth++;
    ty t = ptype_impl(u);
    u->depth--;
    return t;
}

static const char *psym_inner(und *u)
{
    if (u->depth >= MAX_DEPTH) {
        u->err = 1;
        return "";
    }
    u->depth++;
    const char *r = psym_impl(u);
    u->depth--;
    return r;
}

/* one name fragment: simple name, back-reference, template instantiation, anonymous namespace */
static const char *pfrag(und *u)
{
    const char *p = u->p;
    if (*p >= '0' && *p <= '9') {
        int i = *p - '0';
        u->p++;
        if (i >= u->br->nn) {
            u->err = 1;
            return "";
        }
        return u->br->names[i];
    }
    if (p[0] == '?' && p[1] == '$') {
        u->p += 2;
        bref nb;
        memset(&nb, 0, sizeof nb);
        bref *outer = u->br;
        u->br = &nb;
        const char *e = strchr(u->p, '@');
        if (!e) {
            u->err = 1;
            u->br = outer;
            return "";
        }
        const char *name = fmt(u, "%.*s", (int)(e - u->p), u->p);
        u->p = e + 1;
        memo_name(u, name);
        const char *args = pargs(u);
        u->br = outer;
        size_t l = strlen(args);
        const char *r = fmt(u, "%s<%s%s>", name, args, l && args[l - 1] == '>' ? " " : "");
        memo_name(u, r);
        return r;
    }
    if (p[0] == '?' && p[1] == 'A') { /* ?A0x1234abcd@ */
        const char *e = strchr(p, '@');
        if (!e) {
            u->err = 1;
            return "";
        }
        u->p = e + 1;
        const char *r = "`anonymous namespace'";
        memo_name(u, r);
        return r;
    }
    if (*p == '?' || !*p) { /* local scopes and the rest are not decoded */
        u->err = 1;
        return "";
    }
    const char *e = strchr(p, '@');
    if (!e) {
        u->err = 1;
        return "";
    }
    const char *r = fmt(u, "%.*s", (int)(e - p), p);
    u->p = e + 1;
    memo_name(u, r);
    return r;
}

/* fragments up to the terminating '@' */
static void pqname(und *u, qn *q)
{
    q->n = 0;
    while (*u->p && *u->p != '@' && !u->err) {
        if (q->n >= MAXFRAG) {
            u->err = 1;
            return;
        }
        q->frag[q->n++] = pfrag(u);
    }
    if (*u->p == '@')
        u->p++;
    else
        u->err = 1;
}

/* scopes outermost first, then op (if any) */
static const char *qfull(und *u, const qn *q, const char *op)
{
    const char *s = "";
    for (int i = q->n - 1; i >= 0; i--)
        s = *s ? fmt(u, "%s::%s", s, q->frag[i]) : q->frag[i];
    if (op)
        s = *s ? fmt(u, "%s::%s", s, op) : op;
    return s;
}

/* ---- functions ------------------------------------------------------------------------------- */

typedef struct {
    const char *cc, *ret, *params;
    const char *ret_pre, *ret_post; /* split form of ret when it is a pointer to function / array */
} fsig;

static const char *pcc(und *u)
{
    switch (nextc(u)) {
    case 'A': case 'B': return "__cdecl";
    case 'C': case 'D': return "__pascal";
    case 'E': case 'F': return "__thiscall";
    case 'G': case 'H': return "__stdcall";
    case 'I': case 'J': return "__fastcall";
    case 'K': case 'L': return "";
    case 'M': case 'N': return "__clrcall";
    case 'O': case 'P': return "__eabi";
    case 'Q': return "__vectorcall";
    default:
        u->err = 1;
        return "";
    }
}

/* the qualifier of a member function's this pointer: undname writes it right after the
 * parameter list, without a separating space ("(void)const __ptr64") */
static const char *cv_this(char c)
{
    switch (c) {
    case 'B': return "const";
    case 'C': return "volatile";
    case 'D': return "const volatile";
    default: return "";
    }
}

static const char *cv_str(char c)
{
    switch (c) {
    case 'B': return " const";
    case 'C': return " volatile";
    case 'D': return " const volatile";
    default: return "";
    }
}

/* the return type; NULL when the function has none (constructors, destructors) */
static const char *pret(und *u, const char **rpre, const char **rpost)
{
    if (*u->p == '@') {
        u->p++;
        return NULL;
    }
    if (*u->p == '?') {
        u->p++;
        char cv = nextc(u);
        if (cv < 'A' || cv > 'D') {
            u->err = 1;
            return "";
        }
        ty t = ptype(u);
        return fmt(u, "%s%s", ty_str(u, t), cv_str(cv));
    }
    ty t = ptype(u);
    if (t.kind == K_PTR && *t.post) { /* int (__cdecl*)(int): the declarator goes inside */
        *rpre = t.pre;
        *rpost = t.post;
    }
    return ty_str(u, t);
}

static const char *pparams(und *u)
{
    if (*u->p == 'X') {
        u->p++;
        if (*u->p == 'Z')
            u->p++;
        return "void";
    }
    const char *list = "";
    while (*u->p && *u->p != '@' && *u->p != 'Z' && !u->err) {
        const char *t;
        if (*u->p >= '0' && *u->p <= '9') {
            int i = nextc(u) - '0';
            if (i >= u->br->np) {
                u->err = 1;
                return "";
            }
            t = u->br->params[i];
        } else {
            const char *start = u->p;
            t = ty_str(u, ptype(u));
            if (u->p - start > 1 && u->br->np < 10)
                u->br->params[u->br->np++] = t;
        }
        list = *list ? fmt(u, "%s,%s", list, t) : t;
    }
    if (*u->p == '@') {
        u->p++;
    } else if (*u->p == 'Z') {
        u->p++;
        list = *list ? fmt(u, "%s,...", list) : "...";
    } else {
        u->err = 1;
    }
    if (*u->p == 'Z')
        u->p++;
    return list;
}

/* calling convention, return type (unless no_ret), parameters */
static fsig pfsig(und *u, int no_ret)
{
    fsig s;
    s.cc = pcc(u);
    s.ret = s.ret_pre = NULL;
    s.ret_post = "";
    if (!no_ret || *u->p != '@')
        s.ret = pret(u, &s.ret_pre, &s.ret_post);
    else
        u->p++;
    s.params = pparams(u);
    return s;
}

/* ---- types ------------------------------------------------------------------------------------ */

static ty builtin(und *u, char c)
{
    switch (c) {
    case 'C': return mk("signed char");
    case 'D': return mk("char");
    case 'E': return mk("unsigned char");
    case 'F': return mk("short");
    case 'G': return mk("unsigned short");
    case 'H': return mk("int");
    case 'I': return mk("unsigned int");
    case 'J': return mk("long");
    case 'K': return mk("unsigned long");
    case 'M': return mk("float");
    case 'N': return mk("double");
    case 'O': return mk("long double");
    case 'X': return mk("void");
    default:
        u->err = 1;
        return mk("");
    }
}

static ty builtin2(und *u, char c)
{
    switch (c) {
    case 'D': return mk("__int8");
    case 'E': return mk("unsigned __int8");
    case 'F': return mk("__int16");
    case 'G': return mk("unsigned __int16");
    case 'H': return mk("__int32");
    case 'I': return mk("unsigned __int32");
    case 'J': return mk("__int64");
    case 'K': return mk("unsigned __int64");
    case 'L': return mk("__int128");
    case 'M': return mk("unsigned __int128");
    case 'N': return mk("bool");
    case 'Q': return mk("char8_t");
    case 'S': return mk("char16_t");
    case 'U': return mk("char32_t");
    case 'W': return mk("wchar_t");
    default:
        u->err = 1;
        return mk("");
    }
}

/* adds a const / volatile qualifier to a type */
static ty qualify(und *u, ty t, char cv)
{
    const char *q = cv_str(cv);
    if (!*q)
        return t;
    if (t.kind == K_PTR) /* the pointer's own qualifier follows its star: already printed there */
        return t;
    t.pre = fmt(u, "%s%s", t.pre, q);
    return t;
}

/* pointer, reference or rvalue reference to what follows; c is P Q R S (pointer, with the
 * pointer's own cv), A B (reference), or 'r' for an rvalue reference */
static ty pptr(und *u, char c, int rvalue)
{
    int ref = c == 'A' || c == 'B' || rvalue;
    const char *own = "";
    if (c == 'Q')
        own = " const";
    else if (c == 'R' || c == 'B')
        own = " volatile";
    else if (c == 'S')
        own = " const volatile";
    int ptr64 = 0;
    const char *extra = "";
    for (;; u->p++) {
        if (*u->p == 'E')
            ptr64 = 1;
        else if (*u->p == 'F')
            ; /* __unaligned */
        else if (*u->p == 'I')
            extra = " __restrict";
        else
            break;
    }
    const char *p64 = ptr64 && !no_ms(u) ? " __ptr64" : "";
    const char *star = rvalue ? " &&" : ref ? " &" : " *";
    ty r;
    if (*u->p == '6') { /* pointer to function */
        u->p++;
        fsig s = pfsig(u, 0);
        r.pre = fmt(u, "%s (%s%s%s%s%s", s.ret ? s.ret : "", s.cc[0] && !no_ms(u) ? s.cc : "",
                    ref ? (rvalue ? "&&" : "&") : "*", p64, own, extra);
        r.post = fmt(u, ")(%s)", s.params);
        r.kind = K_PTR;
        return r;
    }
    if (*u->p == '8') { /* pointer to member function */
        u->p++;
        qn q;
        pqname(u, &q);
        while (*u->p == 'E' || *u->p == 'F' || *u->p == 'I')
            u->p++;
        char cv = nextc(u);
        if (cv < 'A' || cv > 'D') {
            u->err = 1;
            return mk("");
        }
        fsig s = pfsig(u, 0);
        r.pre = fmt(u, "%s (%s %s::*%s%s%s", s.ret ? s.ret : "", s.cc[0] && !no_ms(u) ? s.cc : "",
                    qfull(u, &q, NULL), p64, own, extra);
        r.post = fmt(u, ")(%s)%s", s.params, cv_this(cv));
        r.kind = K_PTR;
        return r;
    }
    char cv = *u->p;
    const char *member = "";
    if (cv >= 'Q' && cv <= 'T') { /* pointer to data member: cv letter, class, member type */
        u->p++;
        qn q;
        pqname(u, &q);
        member = fmt(u, "%s::", qfull(u, &q, NULL));
        cv = (char)('A' + (cv - 'Q'));
    } else if (cv >= 'A' && cv <= 'D') {
        u->p++;
    } else {
        u->err = 1;
        return mk("");
    }
    ty pt = ptype(u);
    const char *pcv = cv_str(cv);
    if (pt.kind == K_ARRAY || pt.kind == K_FUNC || (pt.kind == K_PTR && *pt.post)) {
        r.pre = fmt(u, "%s (%s*%s%s%s", pt.pre, member, p64, own, extra);
        r.post = fmt(u, ")%s", pt.post);
    } else {
        if (pt.kind == K_PTR) /* the pointee pointer's own cv (Q R S) is already part of pt.pre */
            pcv = "";
        r.pre = fmt(u, "%s%s %s%s%s%s%s", pt.pre, pcv, member, star + 1, p64, own, extra);
        r.post = "";
    }
    r.kind = K_PTR;
    return r;
}

static ty pclass(und *u, const char *kw)
{
    qn q;
    pqname(u, &q);
    const char *n = qfull(u, &q, NULL);
    return mk((u->flags & UD_NO_COMPLEX_TYPE) ? n : fmt(u, "%s%s", kw, n));
}

static ty ptype_impl(und *u)
{
    char c = *u->p;
    if (!c) {
        u->err = 1;
        return mk("");
    }
    u->p++;
    switch (c) {
    case 'C': case 'D': case 'E': case 'F': case 'G': case 'H': case 'I': case 'J': case 'K': case 'M':
    case 'N': case 'O': case 'X':
        return builtin(u, c);
    case '_': {
        char d = nextc(u);
        if (d == 0) {
            u->err = 1;
            return mk("");
        }
        return builtin2(u, d);
    }
    case 'T': return pclass(u, "union ");
    case 'U': return pclass(u, "struct ");
    case 'V': return pclass(u, "class ");
    case 'W': { /* enum: underlying type digit, then the name */
        if (*u->p < '0' || *u->p > '7') {
            u->err = 1;
            return mk("");
        }
        u->p++;
        return pclass(u, "enum ");
    }
    case 'Y': { /* array: dimension count, dimensions, element type */
        long long nd = pnum(u);
        if (u->err || nd < 1 || nd > 8) {
            u->err = 1;
            return mk("");
        }
        const char *dims = "";
        for (long long i = 0; i < nd && !u->err; i++)
            dims = fmt(u, "%s[%lld]", dims, pnum(u));
        ty e = ptype(u);
        ty r = {e.pre, fmt(u, "%s%s", dims, e.post), K_ARRAY};
        return r;
    }
    case 'P': case 'Q': case 'R': case 'S': case 'A': case 'B':
        return pptr(u, c, 0);
    case '?': { /* modified type: cv letter, then the type (RTTI names, return types) */
        char cv = nextc(u);
        if (cv < 'A' || cv > 'D') {
            u->err = 1;
            return mk("");
        }
        return qualify(u, ptype(u), cv);
    }
    case '$':
        if (u->p[0] == '$') {
            char d = u->p[1];
            if (d == 'C') { /* $$C + cv + type */
                u->p += 2;
                char cv = nextc(u);
                if (cv < 'A' || cv > 'D') {
                    u->err = 1;
                    return mk("");
                }
                return qualify(u, ptype(u), cv);
            }
            if (d == 'T') {
                u->p += 2;
                return mk("std::nullptr_t");
            }
            if (d == 'Q' || d == 'R') { /* rvalue reference */
                u->p += 2;
                return pptr(u, d == 'R' ? 'B' : 'A', 1);
            }
            if (d == 'A' && u->p[2] == '6') { /* function type */
                u->p += 3;
                fsig s = pfsig(u, 0);
                ty r;
                r.pre = fmt(u, "%s %s", s.ret ? s.ret : "", s.cc[0] && !no_ms(u) ? s.cc : "");
                r.post = fmt(u, "(%s)", s.params);
                r.kind = K_FUNC;
                return r;
            }
        }
        u->err = 1;
        return mk("");
    default:
        u->err = 1;
        return mk("");
    }
}

/* template argument list, up to and including the closing '@'; back-references number the
 * argument types of this list */
static const char *pargs(und *u)
{
    const char *list = "";
    int first = 1;
    while (*u->p && *u->p != '@' && !u->err) {
        const char *a;
        if (u->p[0] == '$' && u->p[1] == '0') {
            u->p += 2;
            a = fmt(u, "%lld", pnum(u));
        } else if (u->p[0] == '$' && u->p[1] == '1') { /* address of a symbol */
            u->p += 2;
            if (*u->p == '?')
                u->p++;
            a = fmt(u, "&%s", psym_inner(u));
        } else if (u->p[0] == '$' && u->p[1] == '$' && u->p[2] == 'V') {
            u->p += 3;
            a = "";
        } else if (*u->p >= '0' && *u->p <= '9') {
            int i = nextc(u) - '0';
            if (i >= u->br->np) {
                u->err = 1;
                return "";
            }
            a = u->br->params[i];
        } else {
            const char *start = u->p;
            a = ty_str(u, ptype(u));
            if (u->p - start > 1 && u->br->np < 10)
                u->br->params[u->br->np++] = a;
        }
        list = first ? a : fmt(u, "%s,%s", list, a);
        first = 0;
    }
    if (*u->p == '@')
        u->p++;
    else
        u->err = 1;
    return list;
}

/* ---- symbols ---------------------------------------------------------------------------------- */

static const char *const op_names[] = {
    /* ?0 .. ?Z (index by character - '0' for digits, + 10 for letters) */
    NULL /* ctor */, NULL /* dtor */, "operator new", "operator delete", "operator=", "operator>>",
    "operator<<", "operator!", "operator==", "operator!=", "operator[]", NULL /* conversion */,
    "operator->", "operator*", "operator++", "operator--", "operator-", "operator+", "operator&",
    "operator->*", "operator/", "operator%", "operator<", "operator<=", "operator>", "operator>=",
    "operator,", "operator()", "operator~", "operator^", "operator|", "operator&&", "operator||",
    "operator*=", "operator+=", "operator-="};

static const char *special_name(und *u, int *is_ctor, int *is_dtor, int *is_conv)
{
    *is_ctor = *is_dtor = *is_conv = 0;
    char c = nextc(u);
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z')) {
        int i = c <= '9' ? c - '0' : c - 'A' + 10;
        if (i == 0)
            *is_ctor = 1;
        else if (i == 1)
            *is_dtor = 1;
        else if (i == 11)
            *is_conv = 1;
        else
            return op_names[i];
        return "";
    }
    if (c != '_') {
        u->err = 1;
        return "";
    }
    c = nextc(u);
    switch (c) {
    case '0': return "operator/=";
    case '1': return "operator%=";
    case '2': return "operator>>=";
    case '3': return "operator<<=";
    case '4': return "operator&=";
    case '5': return "operator|=";
    case '6': return "operator^=";
    case '7': return "`vftable'";
    case '8': return "`vbtable'";
    case '9': return "`vcall'";
    case 'A': return "`typeof'";
    case 'B': return "`local static guard'";
    case 'D': return "`vbase destructor'";
    case 'E': return "`vector deleting destructor'";
    case 'F': return "`default constructor closure'";
    case 'G': return "`scalar deleting destructor'";
    case 'H': return "`vector constructor iterator'";
    case 'I': return "`vector destructor iterator'";
    case 'J': return "`vector vbase constructor iterator'";
    case 'K': return "`virtual displacement map'";
    case 'L': return "`eh vector constructor iterator'";
    case 'M': return "`eh vector destructor iterator'";
    case 'N': return "`eh vector vbase constructor iterator'";
    case 'O': return "`copy constructor closure'";
    case 'S': return "`local vftable'";
    case 'T': return "`local vftable constructor closure'";
    case 'U': return "operator new[]";
    case 'V': return "operator delete[]";
    case 'X': return "`placement delete closure'";
    case 'Y': return "`placement delete[] closure'";
    default:
        u->err = 1;
        return "";
    }
}

static const char *access_str(int group)
{
    return group == 0 ? "private: " : group == 1 ? "protected: " : "public: ";
}

/* A symbol after its leading '?'. Returns the readable text (arena owned). */
static const char *psym_impl(und *u)
{
    /* the symbol has its own back-reference tables */
    bref nb;
    memset(&nb, 0, sizeof nb);
    bref *outer = u->br;
    u->br = &nb;
    const char *res = "";
    qn q;
    q.n = 0;
    const char *op = NULL;
    int is_ctor = 0, is_dtor = 0, is_conv = 0, rtti = 0;
    const char *rtti_pre = NULL;

    if (*u->p == '?' && u->p[1] != '$') {
        u->p++;
        if (u->p[0] == '_' && u->p[1] == 'R' && u->p[2] >= '0' && u->p[2] <= '4') {
            rtti = u->p[2] - '0';
            u->p += 3;
            if (rtti == 0) { /* ?_R0<type>@8 */
                ty t = ptype(u);
                if (u->p[0] == '@' && u->p[1] == '8')
                    u->p += 2;
                else
                    u->err = 1;
                res = fmt(u, "%s `RTTI Type Descriptor'", ty_str(u, t));
                goto done;
            }
            if (rtti == 1) {
                long long a = pnum(u), b = pnum(u), c = pnum(u), d = pnum(u);
                rtti_pre = fmt(u, "`RTTI Base Class Descriptor at (%lld,%lld,%lld,%lld)'", a, b, c, d);
            } else if (rtti == 2) {
                rtti_pre = "`RTTI Base Class Array'";
            } else if (rtti == 3) {
                rtti_pre = "`RTTI Class Hierarchy Descriptor'";
            } else {
                rtti_pre = "`RTTI Complete Object Locator'";
            }
            pqname(u, &q);
            if (rtti == 4) { /* 6B@ : const */
                if (u->p[0] == '6' && u->p[1] == 'B' && u->p[2] == '@')
                    u->p += 3;
                else
                    u->err = 1;
                res = fmt(u, "const %s", qfull(u, &q, rtti_pre));
            } else {
                if (*u->p == '8')
                    u->p++;
                else
                    u->err = 1;
                res = qfull(u, &q, rtti_pre);
            }
            goto done;
        }
        if (u->p[0] == '_' && u->p[1] == '_' && (u->p[2] == 'E' || u->p[2] == 'F')) {
            const char *what = u->p[2] == 'E' ? "dynamic initializer for" : "dynamic atexit destructor for";
            u->p += 3;
            pqname(u, &q);
            op = fmt(u, "`%s '%s''", what, qfull(u, &q, NULL));
            q.n = 0;
        } else {
            op = special_name(u, &is_ctor, &is_dtor, &is_conv);
            pqname(u, &q);
            if (is_ctor || is_dtor) {
                if (!q.n) {
                    u->err = 1;
                    goto done;
                }
                op = fmt(u, "%s%s", is_dtor ? "~" : "", q.frag[0]);
            }
        }
    } else {
        pqname(u, &q);
    }
    if (u->err)
        goto done;

    {
        char e = nextc(u);
        const char *name = qfull(u, &q, op);
        if (u->flags & UD_NAME_ONLY && !is_conv) {
            /* name only: skip the encoding */
            res = name;
            goto done;
        }
        if (e >= '0' && e <= '5') { /* data */
            static const char *const dacc[] = {"private: static ", "protected: static ", "public: static ", "", "", ""};
            if (e == '4' || e == '5') {
                u->err = 1;
                goto done;
            }
            ty t = ptype(u);
            while (*u->p == 'E' || *u->p == 'F' || *u->p == 'I')
                u->p++;
            char cv = nextc(u);
            if (cv < 'A' || cv > 'D') {
                u->err = 1;
                goto done;
            }
            t = qualify(u, t, cv);
            const char *pfx = "";
            if (e <= '2') {
                int g = e - '0';
                pfx = (u->flags & UD_NO_ACCESS_SPECIFIERS) ? ((u->flags & UD_NO_MEMBER_TYPE) ? "" : "static ")
                                                            : ((u->flags & UD_NO_MEMBER_TYPE) ? access_str(g) : dacc[g]);
            }
            res = fmt(u, "%s%s", pfx, ty_decl(u, t, name));
            goto done;
        }
        if (e == '6' || e == '7') { /* vftable / vbtable style records: cv, then the base list */
            char cv = nextc(u);
            if (cv < 'A' || cv > 'D') {
                u->err = 1;
                goto done;
            }
            const char *s = fmt(u, "%s%s", cv == 'B' || cv == 'D' ? "const " : "", name);
            while (*u->p && *u->p != '@' && !u->err) {
                qn b;
                pqname(u, &b);
                s = fmt(u, "%s{for `%s'}", s, qfull(u, &b, NULL));
            }
            if (*u->p == '@')
                u->p++;
            res = s;
            goto done;
        }
        if (e == '8' || e == '9') { /* other special data records */
            res = name;
            goto done;
        }
        if (!((e >= 'A' && e <= 'Z'))) {
            u->err = 1;
            goto done;
        }
        /* function */
        int global = e >= 'Y';
        int group = global ? 3 : (e - 'A') / 8;
        int kind = global ? 0 : ((e - 'A') & 7) / 2; /* 0 member, 1 static, 2 virtual, 3 thunk */
        long long adjustor = 0;
        if (kind == 3)
            adjustor = pnum(u);
        const char *cvthis = "";
        int ptr64 = 0, refq = 0;
        if (!global && kind != 1) {
            for (;; u->p++) {
                if (*u->p == 'E')
                    ptr64 = 1;
                else if (*u->p == 'F' || *u->p == 'I')
                    ;
                else if (*u->p == 'G')
                    refq = 1;
                else if (*u->p == 'H')
                    refq = 2;
                else
                    break;
            }
            char cv = nextc(u);
            if (cv < 'A' || cv > 'D') {
                u->err = 1;
                goto done;
            }
            cvthis = cv_this(cv);
        }
        fsig s = pfsig(u, is_ctor || is_dtor);
        if (is_conv)
            name = qfull(u, &q, fmt(u, "operator %s", s.ret ? s.ret : ""));
        if (u->flags & UD_NAME_ONLY) {
            res = name;
            goto done;
        }
        const char *out = "";
        if (kind == 3)
            out = "[thunk]:";
        if (!global && !(u->flags & UD_NO_ACCESS_SPECIFIERS))
            out = fmt(u, "%s%s", out, access_str(group));
        if (!(u->flags & UD_NO_MEMBER_TYPE)) {
            if (kind == 1)
                out = fmt(u, "%sstatic ", out);
            else if (kind == 2 || kind == 3)
                out = fmt(u, "%svirtual ", out);
        }
        int retfn = s.ret_pre && *s.ret_post && s.ret && !is_conv &&
                    !(u->flags & (UD_NO_FUNCTION_RETURNS | UD_NO_ARGUMENTS));
        if (retfn) /* int (__cdecl*__cdecl ff(int))(int) */
            out = fmt(u, "%s%s%s%s", out, s.ret_pre, s.cc[0] && !no_ms(u) ? s.cc : "", s.cc[0] && !no_ms(u) ? " " : "");
        else if (s.ret && !is_conv && !(u->flags & UD_NO_FUNCTION_RETURNS))
            out = fmt(u, "%s%s ", out, s.ret);
        if (!retfn && s.cc[0] && !no_ms(u))
            out = fmt(u, "%s%s ", out, s.cc);
        out = fmt(u, "%s%s", out, name);
        if (kind == 3)
            out = fmt(u, "%s`adjustor{%lld}'", out, adjustor);
        if (!(u->flags & UD_NO_ARGUMENTS))
            out = fmt(u, "%s(%s)", out, s.params);
        if (!global && kind != 1 && !(u->flags & UD_NO_ARGUMENTS)) {
            if (!(u->flags & UD_NO_CV_THISTYPE))
                out = fmt(u, "%s%s", out, cvthis);
            if (ptr64 && !no_ms(u) && !(u->flags & UD_NO_MS_THISTYPE))
                out = fmt(u, "%s __ptr64", out);
            if (refq)
                out = fmt(u, "%s %s", out, refq == 1 ? "&" : "&&");
        }
        if (retfn)
            out = fmt(u, "%s%s", out, s.ret_post);
        res = out;
    }
done:
    u->br = outer;
    return res;
}

/* ---- entry points ------------------------------------------------------------------------------- */

static void und_free(und *u)
{
    for (int i = 0; i < u->nmem; i++)
        free(u->mem[i]);
    free(u->mem);
}

/* Undecorates name; the result is malloc'd, NULL when the name is not (fully) decodable. */
char *aw_undname(const char *name, unsigned flags)
{
    if (!name)
        return NULL;
    if (*name == '.')
        name++;
    und u;
    memset(&u, 0, sizeof u);
    bref top;
    memset(&top, 0, sizeof top);
    u.flags = flags;
    u.br = &top;
    u.p = name;
    char *out = NULL;
    if (name[0] == '?') {
        if ((name[1] == 'A' || name[1] == 'B') && strchr("UVTW", name[2]) && name[2]) {
            /* RTTI type name: ?AVFoo@@ */
            u.p = name;
            ty t = ptype(&u);
            if (!u.err && !*u.p)
                out = strdup(ty_str(&u, t));
        }
        if (!out) {
            und_free(&u);
            memset(&u, 0, sizeof u);
            memset(&top, 0, sizeof top);
            u.flags = flags;
            u.br = &top;
            u.p = name + 1;
            const char *r = psym_inner(&u);
            /* a name-only request stops after the name: the encoding is not read */
            if (!u.err && (!*u.p || (flags & UD_NAME_ONLY)))
                out = strdup(r);
        }
    } else {
        ty t = ptype(&u); /* a bare type, as type_info stores for non-class types */
        if (!u.err && !*u.p)
            out = strdup(ty_str(&u, t));
    }
    und_free(&u);
    return out;
}

typedef void *(AWCDECL *UD_ALLOC)(size_t);
typedef void(AWCDECL *UD_FREE)(void *);

/* char *__unDName(char *buffer, const char *mangled, int buflen, alloc, free, unsigned short flags).
 * With a NULL buffer the result is allocated with alloc; otherwise it is copied to buffer and cut
 * to buflen - 1 characters. NULL when the name cannot be undecorated. */
API(msvcrt, char *, __unDName, (char *buf, const char *name, int buflen, UD_ALLOC alloc, UD_FREE fr,
                                unsigned short flags))
{
    (void)fr;
    char *r = aw_undname(name, flags);
    if (!r)
        return NULL;
    size_t n = strlen(r);
    if (!buf) {
        char *m = alloc ? alloc(n + 1) : NULL;
        if (m)
            memcpy(m, r, n + 1);
        free(r);
        return m;
    }
    if (buflen <= 0) {
        free(r);
        return NULL;
    }
    if (n >= (size_t)buflen)
        n = (size_t)buflen - 1;
    memcpy(buf, r, n);
    buf[n] = 0;
    free(r);
    return buf;
}
