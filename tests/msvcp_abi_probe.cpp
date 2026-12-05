// Probe for the msvcp140 namespace (MSVC C++ standard library) written the way a program is: C++ against
// declarations of the MSVC STL classes, compiled by clang for the Microsoft C++ ABI of the target
// (i686-pc-windows-msvc or x86_64-pc-windows-msvc). The compiler therefore decides everything the runtime
// has to agree with:
//   - the decorated names it imports (they are read back from the object to build the import library, so
//     a name the runtime does not export is an unresolved import at relink time),
//   - the calling conventions (thiscall on x86, hidden return pointers, the hidden `most derived` flag of
//     constructors of classes with virtual bases, callee-pop of every argument size),
//   - the object layouts (ios_base, basic_ios, streambuf, the vbtables of istream/ostream/iostream,
//     fpos / locale passed and returned by value) and the vftable order of a program-side
//     basic_streambuf subclass that the runtime drives through virtual calls,
//   - the exception data a throw site raises: the library's exceptions are caught through SEH and their
//     ThrowInfo / CatchableType tables, copy constructors, destructors, what() and complete object locator
//     are walked with the layout of the target (x86: three parameters, absolute pointers; x64: four
//     parameters and RVAs from an image base).
// The class declarations follow the MSVC STL headers (stl/inc/xiosbase, ios, streambuf, istream, ostream,
// xlocale, xlocnum, xthreads.h); only the members the probe uses are declared. Every member the library
// exports is declared but not defined (extern template ... dllimport), so each call is an import.
//
// No CRT: tests/msvcp_abi.sh links it with -entry:entry. Prints "name=ok|FAIL" per check, then
// failures=N. Compile at -O0: the stack balance of every call is checked (STK).
#define IMP __declspec(dllimport)
#define CDECL __cdecl
#ifdef __i386__
#define THISCALL __thiscall
#define STDCALL __stdcall
#define ESP "esp"
#else
#define THISCALL
#define STDCALL
#define ESP "rsp"
#endif

typedef decltype(sizeof 0) size_t;
typedef unsigned long long ULONG_PTR_;
typedef unsigned long DWORD;
typedef void *HANDLE;

extern "C" {
void *memset(void *d, int c, size_t n) { unsigned char *p = (unsigned char *)d; while (n--) *p++ = (unsigned char)c; return d; }
void *memcpy(void *d, const void *s, size_t n) { unsigned char *p = (unsigned char *)d; const unsigned char *q = (const unsigned char *)s; while (n--) *p++ = *q++; return d; }
}
inline void *operator new(size_t, void *p) { return p; }

extern "C" {
int _fltused = 0;
IMP HANDLE STDCALL GetStdHandle(DWORD);
IMP int STDCALL WriteFile(HANDLE, const void *, DWORD, DWORD *, void *);
IMP void STDCALL ExitProcess(unsigned);
IMP void STDCALL Sleep(DWORD);
IMP DWORD STDCALL GetCurrentThreadId(void);
IMP int STDCALL DeleteFileA(const char *);
IMP DWORD STDCALL GetFileAttributesA(const char *);
}

// ---- the MSVC STL classes ---------------------------------------------------------------------------------
struct _Mbstatet { unsigned long _Wchar; unsigned short _Byte, _State; }; // global, like the CRT's
namespace std {
typedef long long streamsize;
typedef long long streamoff;
template <class E> struct char_traits {};
template <class S> class fpos {
public:
    fpos(streamoff o = 0) : _Myoff(o), _Fpos(0), _Mystate() {}
    streamoff _Myoff;
    long long _Fpos;
    S _Mystate;
};
typedef fpos<_Mbstatet> streampos;

// locale: an 8-byte block here (a pointer); returned through a hidden pointer (it has a copy constructor and a
// destructor), as in the real class
class locale {
public:
    class facet {
    public:
        virtual ~facet() {}
        unsigned long _Myrefs;
    };
    class id {
    public:
        size_t _Id;
        static int idcnt() { return _Id_cnt; }
    private:
        IMP static int _Id_cnt;
    };
    class _Locimp;
    locale() : _Ptr(0) {}
    locale(const locale &o) : _Ptr(o._Ptr) {}
    ~locale() {}
    _Locimp *_Ptr;
    static _Locimp *global() { return _Getgloballocale(); }
private:
    IMP static _Locimp *CDECL _Getgloballocale();
};
class codecvt_base : public locale::facet {
public:
    IMP bool always_noconv() const;
};
template <class E, class B, class S>
class codecvt : public codecvt_base {
public:
    int in(S &, const B *, const B *, const B *&, E *, E *, E *&) const;
    int out(S &, const E *, const E *, const E *&, B *, B *, B *&) const;
    int unshift(S &, B *, B *, B *&) const;
    static size_t CDECL _Getcat(const locale::facet **, const locale *);
    static locale::id id;
};
extern template class IMP codecvt<char, char, _Mbstatet>;

class IMP _Lockit {
public:
    explicit _Lockit(int);
    _Lockit();
    ~_Lockit();
    int _Locktype;
};

class ios_base {
public:
    virtual ~ios_base() { _Ios_base_dtor(this); }
    IMP int flags() const;
    IMP int flags(int);
    IMP int setf(int);
    IMP int setf(int, int);
    IMP void unsetf(int);
    IMP explicit operator bool() const;
    IMP bool good() const;
    IMP bool eof() const;
    IMP bool fail() const;
    IMP bool bad() const;
    IMP int rdstate() const;
    IMP streamsize width() const;
    IMP streamsize width(streamsize);
    IMP streamsize precision() const;
    IMP streamsize precision(streamsize);
    IMP int exceptions() const;
    IMP void exceptions(int);
    IMP void clear(int, bool = false);
    size_t _Stdstr;
    int _Mystate, _Except, _Fmtfl;
    streamsize _Prec, _Wide;
    void *_Arr, *_Calls;
    locale *_Ploc;
private:
    IMP static void CDECL _Ios_base_dtor(ios_base *);
};

template <class E, class T = char_traits<E>> class basic_streambuf;
template <class E, class T = char_traits<E>> class basic_ostream;
template <class E, class T = char_traits<E>> class basic_istream;
template <class E, class T = char_traits<E>> class basic_iostream;

template <class E, class T>
class basic_streambuf {
public:
    typedef streampos pos_type;
    typedef streamoff off_type;
    virtual ~basic_streambuf();
    virtual void _Lock();
    virtual void _Unlock();
    int sputc(E);
    streamsize sputn(const E *, streamsize);
    int sgetc();
    int sbumpc();
    int snextc();
    streamsize sgetn(E *, streamsize);
    streamsize in_avail();
    int pubsync();
    locale getloc() const;
protected:
    basic_streambuf();
    E *_Pninc();
    E *gptr() const;
    E *pptr() const;
    E *eback() const;
    E *pbase() const;
    E *egptr() const;
    E *epptr() const;
    void gbump(int);
    void pbump(int);
    void setg(E *, E *, E *);
    void setp(E *, E *);
    void setp(E *, E *, E *);
    void _Init();
    void _Init(E **, E **, int *, E **, E **, int *);
    streamsize _Gnavail() const;
    streamsize _Pnavail() const;
    E *_Gninc();
    E *_Gndec();
    virtual int overflow(int);
    virtual int pbackfail(int);
    virtual streamsize showmanyc();
    virtual int underflow();
    virtual int uflow();
    virtual streamsize xsgetn(E *, streamsize);
    virtual streamsize xsputn(const E *, streamsize);
    virtual pos_type seekoff(off_type, int, int = 3);
    virtual pos_type seekpos(pos_type, int = 3);
    virtual basic_streambuf *setbuf(E *, streamsize);
    virtual int sync();
    virtual void imbue(const locale &);
public:
    E *_Gfirst, *_Pfirst, **_IGfirst, **_IPfirst;
    E *_Gnext, *_Pnext, **_IGnext, **_IPnext;
    int _Gcount, _Pcount;
    int *_IGcount, *_IPcount;
    locale *_Plocale;
};
extern template class IMP basic_streambuf<char>;

template <class E, class T = char_traits<E>>
class basic_ios : public ios_base {
public:
    virtual ~basic_ios();
    void clear(int = 0, bool = false);
    void setstate(int, bool = false);
    basic_streambuf<E, T> *rdbuf() const;
    basic_streambuf<E, T> *rdbuf(basic_streambuf<E, T> *);
    E fill() const;
    E fill(E);
    basic_ostream<E, T> *tie() const;
protected:
    basic_ios();
    void init(basic_streambuf<E, T> *, bool = false);
public:
    basic_streambuf<E, T> *_Mystrbuf;
    basic_ostream<E, T> *_Tiestr;
    E _Fillch;
};
extern template class IMP basic_ios<char>;

template <class E, class T>
class basic_ostream : virtual public basic_ios<E, T> {
public:
    typedef basic_ostream &(CDECL *pfn_t)(basic_ostream &);
    explicit basic_ostream(basic_streambuf<E, T> *, bool = false);
    virtual ~basic_ostream();
    basic_ostream &flush();
    void _Osfx();
    basic_ostream &operator<<(unsigned short);
    basic_ostream &operator<<(short);
    basic_ostream &operator<<(int);
    basic_ostream &operator<<(unsigned int);
    basic_ostream &operator<<(long);
    basic_ostream &operator<<(unsigned long);
    basic_ostream &operator<<(long long);
    basic_ostream &operator<<(unsigned long long);
    basic_ostream &operator<<(bool);
    basic_ostream &operator<<(const void *);
    basic_ostream &operator<<(ios_base &(CDECL *)(ios_base &));
    basic_ostream &operator<<(double);
    basic_ostream &operator<<(float);
    basic_ostream &operator<<(long double);
    basic_ostream &put(E);
    basic_ostream &write(const E *, streamsize);
};
extern template class IMP basic_ostream<char>;

template <class E, class T>
class basic_istream : virtual public basic_ios<E, T> {
public:
    typedef streampos pos_type;
    explicit basic_istream(basic_streambuf<E, T> *, bool = false);
    virtual ~basic_istream();
    bool _Ipfx(bool = false);
    int peek();
    int get();
    basic_istream &get(E &);
    basic_istream &get(E *, streamsize);
    basic_istream &get(E *, streamsize, E);
    basic_istream &read(E *, streamsize);
    basic_istream &ignore(streamsize = 1, int = -1);
    streamsize gcount() const;
    basic_istream &operator>>(double &);
    basic_istream &operator>>(float &);
    basic_istream &operator>>(unsigned short &);
    basic_istream &operator>>(basic_istream &(CDECL *)(basic_istream &));
    basic_istream &operator>>(int &);
    basic_istream &operator>>(unsigned int &);
    basic_istream &operator>>(long &);
    basic_istream &operator>>(unsigned long &);
    basic_istream &operator>>(long long &);
    basic_istream &operator>>(unsigned long long &);
    basic_istream &operator>>(short &);
    basic_istream &operator>>(ios_base &(CDECL *)(ios_base &));
    basic_istream &seekg(streamoff, int);
    basic_istream &seekg(pos_type);
    pos_type tellg();
    streamsize _Chcount;
};
extern template class IMP basic_istream<char>;

template <class E, class T>
class basic_iostream : public basic_istream<E, T>, public basic_ostream<E, T> {
public:
    explicit basic_iostream(basic_streambuf<E, T> *);
    virtual ~basic_iostream();
};
extern template class IMP basic_iostream<char>;

// the wchar_t spellings the library exports share the object layout of the narrow ones
template <> class IMP basic_ios<wchar_t, char_traits<wchar_t>> {
public:
    void clear(int = 0, bool = false);
};
template <> class IMP basic_ostream<wchar_t, char_traits<wchar_t>> {
public:
    basic_ostream &write(const wchar_t *, streamsize);
};
template <> class IMP basic_istream<wchar_t, char_traits<wchar_t>> {
public:
    typedef streampos pos_type;
    basic_istream &read(wchar_t *, streamsize);
    streamsize gcount() const;
    basic_istream &seekg(streamoff, int);
    basic_istream &seekg(pos_type);
    pos_type tellg();
};

extern IMP const streamoff _BADOFF;
typedef void(CDECL *new_handler)();
IMP const char *CDECL _Syserror_map(int);
IMP bool CDECL uncaught_exception();
IMP new_handler CDECL set_new_handler(new_handler);
IMP void CDECL _Xlength_error(const char *);
IMP void CDECL _Xinvalid_argument(const char *);
IMP void CDECL _Xout_of_range(const char *);
IMP void CDECL _Xbad_alloc();
IMP void CDECL _Xbad_function_call();
IMP void CDECL _Throw_C_error(int);
IMP void CDECL _Throw_Cpp_error(int);
IMP unsigned int CDECL _Random_device();
} // namespace std
struct _iobuf;
namespace std {
IMP _iobuf *CDECL _Fiopen(const char *, int, int);
IMP _iobuf *CDECL _Fiopen(const wchar_t *, int, int);
IMP _iobuf *CDECL _Fiopen(const unsigned short *, int, int);
} // namespace std

typedef std::basic_streambuf<char> sbuf;
typedef std::basic_ostream<char> ostr;
typedef std::basic_istream<char> istr;
typedef std::basic_iostream<char> iostr;
typedef std::basic_ios<char> bios;
typedef std::basic_ostream<wchar_t> wostr;
typedef std::basic_istream<wchar_t> wistr;
typedef std::basic_ios<wchar_t> wbios;

// ---- the threading layer (xthreads.h) ----------------------------------------------------------------------------
struct _Thrd_t { void *_Hnd; unsigned _Id; };
typedef unsigned(STDCALL *thrd_cb)(void *);
extern "C" {
IMP void CDECL _Mtx_init_in_situ(void *, int);
IMP void CDECL _Mtx_destroy_in_situ(void *);
IMP int CDECL _Mtx_init(void **, int);
IMP void CDECL _Mtx_destroy(void *);
IMP int CDECL _Mtx_lock(void *);
IMP int CDECL _Mtx_trylock(void *);
IMP int CDECL _Mtx_unlock(void *);
IMP void CDECL _Cnd_init_in_situ(void *);
IMP void CDECL _Cnd_destroy_in_situ(void *);
IMP int CDECL _Cnd_init(void **);
IMP void CDECL _Cnd_destroy(void *);
IMP int CDECL _Cnd_wait(void *, void *);
IMP int STDCALL _Cnd_timedwait_for_unchecked(void *, void *, unsigned);
IMP int CDECL _Cnd_signal(void *);
IMP int CDECL _Cnd_broadcast(void *);
IMP void CDECL _Cnd_register_at_thread_exit(void *, void *, int *);
IMP void CDECL _Cnd_do_broadcast_at_thread_exit(void);
IMP int CDECL _Thrd_start(_Thrd_t *, thrd_cb, void *);
IMP int CDECL _Thrd_join(_Thrd_t, int *);
IMP unsigned CDECL _Thrd_id(void);
IMP long long CDECL _Xtime_get_ticks(void);
IMP long long CDECL _Query_perf_counter(void);
IMP long long CDECL _Query_perf_frequency(void);
}

// ---- reporting ----------------------------------------------------------------------------------------------------
static HANDLE out;
static int fails;
static size_t slen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static void put(const char *s) { DWORD w; WriteFile(out, s, (DWORD)slen(s), &w, 0); }
static void putu(unsigned long long v)
{
    char b[24]; int i = 23; b[i] = 0;
    do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    put(b + i);
}
static void check(const char *what, bool ok)
{
    put(what);
    if (ok) put("=ok\n");
    else { put("=FAIL\n"); fails++; }
}
static bool seq(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return *a == *b; }

// every call must leave the stack pointer where it found it (callee-pop sizes, hidden pointers, cdecl)
static unsigned stack_bad;
#define STK(expr)                                                                                          \
    ({                                                                                                     \
        size_t a_, b_;                                                                              \
        __asm__ volatile("mov %%" ESP ", %0" : "=r"(a_));                                                  \
        auto r_ = (expr);                                                                                  \
        __asm__ volatile("mov %%" ESP ", %0" : "=r"(b_));                                                  \
        if (a_ != b_) stack_bad++;                                                                         \
        r_;                                                                                                \
    })
#define STKV(expr)                                                                                         \
    do {                                                                                                   \
        size_t a_, b_;                                                                              \
        __asm__ volatile("mov %%" ESP ", %0" : "=r"(a_));                                                  \
        expr;                                                                                              \
        __asm__ volatile("mov %%" ESP ", %0" : "=r"(b_));                                                  \
        if (a_ != b_) stack_bad++;                                                                         \
    } while (0)

// ---- layouts the library and the program inline code agree on --------------------------------------------------------
#ifdef __i386__
static_assert(sizeof(std::ios_base) == 56, "ios_base");
static_assert(sizeof(sbuf) == 56, "basic_streambuf");
static_assert(sizeof(bios) == 72, "basic_ios");
static_assert(sizeof(std::fpos<_Mbstatet>) == 24, "fpos");
static_assert(sizeof(ostr) == 80 && sizeof(istr) == 88 && sizeof(iostr) == 96, "stream objects");
#else
static_assert(sizeof(std::ios_base) == 72, "ios_base");
static_assert(sizeof(sbuf) == 104, "basic_streambuf");
static_assert(sizeof(bios) == 96, "basic_ios");
static_assert(sizeof(std::fpos<_Mbstatet>) == 24, "fpos");
#endif

// ---- threads ------------------------------------------------------------------------------------------------------------
static char mtx_buf[80] __attribute__((aligned(16)));
static char rmtx_buf[80] __attribute__((aligned(16)));
static char zmtx_buf[80] __attribute__((aligned(16))); // never initialised: all-zero storage
static char cnd_buf[72] __attribute__((aligned(16)));
static volatile long counter;
static volatile int flag, ready, woke;

static unsigned STDCALL count_thread(void *arg)
{
    for (int i = 0; i < 2000; i++) {
        _Mtx_lock(mtx_buf);
        counter = counter + 1;
        _Mtx_unlock(mtx_buf);
    }
    return (unsigned)(size_t)arg;
}
static volatile int try_result = -1;
static unsigned STDCALL try_thread(void *)
{
    try_result = _Mtx_trylock(rmtx_buf);
    if (try_result == 0) _Mtx_unlock(rmtx_buf);
    return 0;
}
static unsigned STDCALL wait_thread(void *)
{
    _Mtx_lock(mtx_buf);
    __atomic_add_fetch(&ready, 1, __ATOMIC_SEQ_CST);
    while (!flag) _Cnd_wait(cnd_buf, mtx_buf);
    __atomic_add_fetch(&woke, 1, __ATOMIC_SEQ_CST);
    _Mtx_unlock(mtx_buf);
    return 0;
}
static volatile int exit_flag, exit_registered;
static unsigned STDCALL exit_note_thread(void *)
{
    _Mtx_lock(mtx_buf);
    _Cnd_register_at_thread_exit(cnd_buf, mtx_buf, (int *)&exit_flag);
    exit_registered = 1;
    Sleep(30);
    _Cnd_do_broadcast_at_thread_exit();
    return 0;
}

static void test_threads()
{
    _Mtx_init_in_situ(mtx_buf, 1);
    _Thrd_t t1, t2;
    check("thrd_start1", _Thrd_start(&t1, count_thread, (void *)7) == 0 && t1._Hnd);
    check("thrd_start2", _Thrd_start(&t2, count_thread, (void *)9) == 0);
    int c1 = -1, c2 = -1;
    check("thrd_join1", _Thrd_join(t1, &c1) == 0 && c1 == 7);
    check("thrd_join2", _Thrd_join(t2, &c2) == 0 && c2 == 9);
    check("mutex_counter", counter == 4000);
    check("thrd_id", _Thrd_id() == GetCurrentThreadId());
    check("thrd_id_thread_differs", t1._Id != _Thrd_id() && t1._Id != t2._Id);
    check("zero_mutex_lock", _Mtx_lock(zmtx_buf) == 0 && _Mtx_unlock(zmtx_buf) == 0 && _Mtx_lock(zmtx_buf) == 0);
    _Mtx_unlock(zmtx_buf);

    _Mtx_init_in_situ(rmtx_buf, 0x100 | 2);
    check("rec_lock1", _Mtx_lock(rmtx_buf) == 0);
    check("rec_lock2", _Mtx_lock(rmtx_buf) == 0);
    check("rec_trylock_owner", _Mtx_trylock(rmtx_buf) == 0);
    _Thrd_t t3;
    try_result = -1;
    _Thrd_start(&t3, try_thread, 0);
    _Thrd_join(t3, 0);
    check("rec_trylock_other_busy", try_result == 3);
    _Mtx_unlock(rmtx_buf); _Mtx_unlock(rmtx_buf); _Mtx_unlock(rmtx_buf);
    try_result = -1;
    _Thrd_start(&t3, try_thread, 0);
    _Thrd_join(t3, 0);
    check("rec_released", try_result == 0);
    _Mtx_destroy_in_situ(rmtx_buf);

    void *hm = 0, *hc = 0;
    check("mtx_init_alloc", _Mtx_init(&hm, 1) == 0 && hm);
    check("cnd_init_alloc", _Cnd_init(&hc) == 0 && hc);
    check("heap_lock", _Mtx_lock(hm) == 0);
    check("cnd_timedwait_stdcall", STK(_Cnd_timedwait_for_unchecked(hc, hm, 30)) == 2);
    check("heap_unlock", _Mtx_unlock(hm) == 0);
    _Mtx_destroy(hm);
    _Cnd_destroy(hc);

    _Cnd_init_in_situ(cnd_buf);
    _Thrd_t w[3];
    for (int i = 0; i < 3; i++) _Thrd_start(&w[i], wait_thread, 0);
    for (int i = 0; i < 1000 && ready < 3; i++) Sleep(5);
    Sleep(20);
    check("cnd_waiters_blocked", ready == 3 && woke == 0);
    _Mtx_lock(mtx_buf);
    flag = 1;
    _Mtx_unlock(mtx_buf);
    _Cnd_broadcast(cnd_buf);
    for (int i = 0; i < 3; i++) _Thrd_join(w[i], 0);
    check("cnd_broadcast_all", woke == 3);

    flag = 0; ready = 0; woke = 0;
    _Thrd_t s[2];
    for (int i = 0; i < 2; i++) _Thrd_start(&s[i], wait_thread, 0);
    for (int i = 0; i < 1000 && ready < 2; i++) Sleep(5);
    Sleep(20);
    _Mtx_lock(mtx_buf); flag = 1; _Mtx_unlock(mtx_buf);
    _Cnd_signal(cnd_buf);
    for (int i = 0; i < 400 && woke < 1; i++) Sleep(5);
    check("cnd_signal_one", woke == 1);
    _Cnd_broadcast(cnd_buf);
    _Thrd_join(s[0], 0); _Thrd_join(s[1], 0);
    check("cnd_signal_rest", woke == 2);

    _Thrd_t e;
    _Thrd_start(&e, exit_note_thread, 0);
    for (int i = 0; i < 1000 && !exit_registered; i++) Sleep(2);
    _Mtx_lock(mtx_buf);
    check("exit_note_flag", exit_flag == 1);
    _Mtx_unlock(mtx_buf);
    _Thrd_join(e, 0);
}

// ---- time, random_device, _Lockit, locale and codecvt ----------------------------------------------------------------
static void test_misc()
{
    long long t1 = _Xtime_get_ticks(), t2 = _Xtime_get_ticks();
    check("xtime_since_1970", t1 > 17000000000000000ll);
    check("xtime_increases", t2 >= t1);
    check("perf_frequency", _Query_perf_frequency() > 0);
    long long c1 = _Query_perf_counter();
    Sleep(3);
    check("perf_counter_increases", _Query_perf_counter() > c1);
    unsigned r = std::_Random_device();
    (void)r;
    check("random_device_returns", true);

    {
        std::_Lockit a(2);
        check("lockit_kind", a._Locktype == 2);
        std::_Lockit b(2); // recursive on the same thread
        std::_Lockit c;
        check("lockit_default", c._Locktype == 0);
    }
    check("locale_id_cnt", std::locale::id::idcnt() >= 0);
    check("getgloballocale", std::locale::global() != 0);
    check("badoff", std::_BADOFF == -1);
    check("syserror_map", seq(std::_Syserror_map(22), "invalid argument") &&
                              seq(std::_Syserror_map(2), "no such file or directory") &&
                              seq(std::_Syserror_map(9999), "unknown error"));
    check("uncaught_false", !std::uncaught_exception());
    static void (CDECL *const nh)() = [] {};
    check("set_new_handler", std::set_new_handler(nh) == 0 && std::set_new_handler(0) == nh);

    const std::locale::facet *facet = 0;
    typedef std::codecvt<char, char, _Mbstatet> cvt;
    size_t cat = cvt::_Getcat(&facet, 0);
    check("codecvt_getcat", cat == 2 && facet);
    const cvt *cv = (const cvt *)facet;
    check("codecvt_noconv", cv->always_noconv());
    _Mbstatet state = {};
    const char *src = "abc";
    char dst[8] = {0};
    const char *mid1 = 0;
    char *mid2 = 0;
    check("codecvt_in", cv->in(state, src, src + 3, mid1, dst, dst + 8, mid2) == 3 && mid1 == src && mid2 == dst);
    check("codecvt_out", cv->out(state, src, src + 3, mid1, dst, dst + 8, mid2) == 3);
    mid2 = 0;
    check("codecvt_unshift", cv->unshift(state, dst, dst + 8, mid2) == 3 && mid2 == dst);

    DeleteFileA("fi_a.bin");
    _iobuf *fp = std::_Fiopen("fi_a.bin", 0x12, 0); // out|trunc
    check("fiopen_create", fp != 0 && GetFileAttributesA("fi_a.bin") != 0xffffffffu);
    check("fiopen_read", std::_Fiopen("fi_a.bin", 0x01, 0) != 0);
    check("fiopen_noreplace", std::_Fiopen("fi_a.bin", 0x82, 0) == 0);
    check("fiopen_missing", std::_Fiopen("fi_missing.bin", 0x21, 0) == 0);
    check("fiopen_invalid", std::_Fiopen("fi_a.bin", 0, 0) == 0);
    check("fiopen_append", std::_Fiopen("fi_a.bin", 0x2a, 0) != 0);
    check("fiopen_wide", std::_Fiopen(L"fi_a.bin", 0x01, 0) != 0);
    DeleteFileA("fi_a.bin");
}

// ---- C++ exceptions, caught through SEH ------------------------------------------------------------------------------
struct EXCEPTION_RECORD_ {
    DWORD ExceptionCode, ExceptionFlags;
    EXCEPTION_RECORD_ *ExceptionRecord;
    void *ExceptionAddress;
    DWORD NumberParameters;
    size_t ExceptionInformation[15];
};
struct EXCEPTION_POINTERS_ { EXCEPTION_RECORD_ *ExceptionRecord; void *ContextRecord; };
#define GETEXC() ((EXCEPTION_POINTERS_ *)_exception_info())

struct caught_t {
    DWORD code, nparams;
    size_t info[4];
    char names[320];
    char what[160], copywhat[160];
    int nnames;
    bool copy_ok, unwind_ok, col_ok;
    int val;
    const char *catname, *catmsg;
};
static caught_t C;

static void append(char *dst, int cap, const char *s)
{
    int n = (int)slen(dst);
    while (*s && n < cap - 1) dst[n++] = *s++;
    dst[n] = 0;
}

// the tables hold absolute pointers on x86 and RVAs from an image base on x64
#ifdef __i386__
static const char *at(const char *, unsigned v) { return (const char *)(size_t)v; }
#else
static const char *at(const char *base, unsigned v) { return base + v; }
#endif
struct StringObj { union { char buf[16]; char *ptr; }; size_t size, res; };
static const unsigned EXC_SIZE = sizeof(void *) * 3;

static int filt(EXCEPTION_POINTERS_ *ep)
{
    EXCEPTION_RECORD_ *r = ep->ExceptionRecord;
    memset(&C, 0, sizeof C);
    C.code = r->ExceptionCode;
    C.nparams = r->NumberParameters;
    const unsigned want_params = sizeof(void *) == 4 ? 3 : 4;
    if (r->ExceptionCode != 0xE06D7363 || r->NumberParameters < want_params) return 1;
    for (unsigned i = 0; i < want_params; i++) C.info[i] = r->ExceptionInformation[i];
    const char *base = sizeof(void *) == 4 ? 0 : (const char *)C.info[3];
    const unsigned *ti = (const unsigned *)C.info[2];
    const unsigned *cta = (const unsigned *)at(base, ti[3]);
    C.nnames = (int)cta[0];
    const size_t name_off = sizeof(void *) * 2; // TypeDescriptor: pVFTable, spare, name
    for (int i = 0; i < C.nnames; i++) {
        const unsigned *ct = (const unsigned *)at(base, cta[1 + i]);
        append(C.names, sizeof C.names, at(base, ct[1]) + name_off);
        append(C.names, sizeof C.names, "|");
    }
    char *obj = (char *)C.info[1];
    void **vt = *(void ***)obj;
    typedef const char *(THISCALL * what_t)(void *);
    append(C.what, sizeof C.what, ((what_t)vt[1])(obj));
    // the copy constructor of the first catchable type (thiscall: this = destination), then the unwind destructor
    const unsigned *ct0 = (const unsigned *)at(base, cta[1]);
    int size = (int)ct0[5];
    static char tmp[64];
    memset(tmp, 0xcc, sizeof tmp);
    typedef void(THISCALL * copy_t)(void *, void *);
    ((copy_t)at(base, ct0[6]))(tmp, obj);
    void **cvt = *(void ***)tmp;
    append(C.copywhat, sizeof C.copywhat, ((what_t)cvt[1])(tmp));
    C.copy_ok = seq(C.what, C.copywhat) && size >= (int)EXC_SIZE && (unsigned char)tmp[size] == 0xcc;
    typedef void(THISCALL * unwind_t)(void *);
    ((unwind_t)at(base, ti[1]))(tmp);
    C.unwind_ok = ((const char **)tmp)[1] == 0;
    // the complete object locator in front of the vftable
    const unsigned *col = (const unsigned *)vt[-1];
    if (sizeof(void *) == 4) {
        // x86: signature 0, offset, cdOffset, pTypeDescriptor, pClassDescriptor (absolute pointers)
        C.col_ok = col && col[0] == 0 && col[1] == 0 && seq((const char *)(size_t)col[3] + name_off, at(base, ct0[1]) + name_off);
    } else {
        // x64: signature 1; the self RVA gives the image base
        C.col_ok = col && col[0] == 1 && (const char *)col - col[5] == base &&
                   seq(base + col[3] + name_off, base + ct0[1] + name_off);
    }
    if (C.nnames > 0 && size == (int)(sizeof(void *) == 4 ? 20 : 40)) {
        C.val = *(int *)(obj + EXC_SIZE);
        const void *cat = *(void **)(obj + EXC_SIZE + sizeof(void *));
        void **cv = *(void ***)cat;
        C.catname = ((const char *(THISCALL *)(const void *))cv[1])(cat);
        static StringObj str;
        memset(&str, 0, sizeof str);
        ((void *(THISCALL *)(const void *, void *, int))cv[2])(cat, &str, C.val);
        C.catmsg = str.res < 16 ? str.buf : str.ptr;
    }
    return 1;
}

static int try_call(void (*fn)(void *), void *a)
{
    __try {
        fn(a);
    } __except (filt(GETEXC())) {
        return 1;
    }
    return 0;
}

static void t_xlen(void *a) { std::_Xlength_error((const char *)a); }
static void t_xinvalid(void *a) { std::_Xinvalid_argument((const char *)a); }
static void t_xrange(void *a) { std::_Xout_of_range((const char *)a); }
static void t_xalloc(void *) { std::_Xbad_alloc(); }
static void t_xfcall(void *) { std::_Xbad_function_call(); }
static void t_cerr(void *a) { std::_Throw_C_error((int)(size_t)a); }
static void t_cpperr(void *a) { std::_Throw_Cpp_error((int)(size_t)a); }
static void t_nothing(void *) { _Mtx_lock(zmtx_buf); _Mtx_unlock(zmtx_buf); }

static void test_exceptions()
{
    check("xlength_raises", try_call(t_xlen, (void *)"vector too long") == 1);
    check("xlength_code", C.code == 0xE06D7363 && C.nparams == (sizeof(void *) == 4 ? 3u : 4u) && C.info[0] == 0x19930520);
    check("xlength_types", seq(C.names, ".?AVlength_error@std@@|.?AVlogic_error@std@@|.?AVexception@std@@|"));
    check("xlength_what", seq(C.what, "vector too long"));
    check("xlength_copy_unwind", C.copy_ok && C.unwind_ok);
    check("xlength_locator", C.col_ok);
    check("xrange", try_call(t_xrange, (void *)"invalid string position") == 1 &&
                        seq(C.names, ".?AVout_of_range@std@@|.?AVlogic_error@std@@|.?AVexception@std@@|") &&
                        seq(C.what, "invalid string position") && C.copy_ok && C.unwind_ok);
    check("xinvalid_argument", try_call(t_xinvalid, (void *)"bad arg") == 1 &&
                                   seq(C.names, ".?AVinvalid_argument@std@@|.?AVlogic_error@std@@|.?AVexception@std@@|") &&
                                   seq(C.what, "bad arg") && C.copy_ok && C.unwind_ok && C.col_ok);
    check("xbad_alloc", try_call(t_xalloc, 0) == 1 && seq(C.names, ".?AVbad_alloc@std@@|.?AVexception@std@@|") &&
                            seq(C.what, "bad allocation") && C.copy_ok && C.unwind_ok);
    check("xbad_function_call", try_call(t_xfcall, 0) == 1 &&
                                    seq(C.names, ".?AVbad_function_call@std@@|.?AVexception@std@@|") &&
                                    seq(C.what, "bad function call") && C.copy_ok);
    check("throw_cpp_error", try_call(t_cpperr, (void *)1) == 1 &&
                                 seq(C.names, ".?AVsystem_error@std@@|.?AVruntime_error@std@@|.?AVexception@std@@|") &&
                                 seq(C.what, "invalid argument: invalid argument") && C.val == 22);
    check("syserror_category", C.catname && seq(C.catname, "generic") && C.catmsg && seq(C.catmsg, "invalid argument"));
    check("throw_cpp_error_copy", C.copy_ok && C.unwind_ok && C.col_ok);
    check("throw_c_error_busy", try_call(t_cerr, (void *)3) == 1 && C.val == 16 &&
                                    seq(C.what, "device or resource busy: device or resource busy"));
    check("throw_c_error_nomem", try_call(t_cerr, (void *)1) == 1 && C.val == 11);
    check("throw_c_error_error", try_call(t_cerr, (void *)4) == 1 && C.val == 22);
    check("no_pending_leak", try_call(t_nothing, 0) == 0);
}

// ---- a program-side basic_streambuf: the runtime drives these virtuals ---------------------------------------------
struct MyBuf : sbuf {
    char put_area[256];
    const char *getsrc;
    int getleft;
    int overflows, syncs, unlocks;
    std::streamoff cur_pos;
    void (*on_unlock)();
    // the wide phase: xsputn / xsgetn see 2-byte elements
    bool wide;
    unsigned short wput[64];
    int wputn;
    const unsigned short *wgetsrc;
    int wgetleft;
    MyBuf() : getsrc(0), getleft(0), overflows(0), syncs(0), unlocks(0), cur_pos(0), on_unlock(0), wide(false), wputn(0), wgetsrc(0), wgetleft(0) { reset_put(); }
    void reset_put()
    {
        memset(put_area, 0, sizeof put_area);
        setp(put_area, put_area + sizeof put_area);
    }
    void set_get(const char *s)
    {
        int n = (int)slen(s);
        setg((char *)s, (char *)s, (char *)s + n);
    }
    // the characters written so far
    const char *taken()
    {
        static char r[256];
        int n = (int)(pptr() - put_area);
        memcpy(r, put_area, (size_t)n);
        r[n] = 0;
        reset_put();
        return r;
    }
    void P_setg(char *a, char *b, char *c) { setg(a, b, c); }
    char *Pbase() { return pbase(); }
    char *Epptr() { return epptr(); }
    char *Eback() { return eback(); }
    char *Egptr() { return egptr(); }
    void Pbump(int n) { pbump(n); }
    void Setp3(char *a, char *b, char *c) { setp(a, b, c); }
    char *P_gptr() { return gptr(); }
    char *P_pptr() { return pptr(); }
    char *P_pninc() { return _Pninc(); }
    void P_gbump(int n) { gbump(n); }
    void P_init() { _Init(); }
    void P_init6(char **gf, char **gn, int *gc, char **pf, char **pn, int *pc) { _Init(gf, gn, gc, pf, pn, pc); }
    std::streamsize P_gnavail() { return _Gnavail(); }
    std::streamsize P_pnavail() { return _Pnavail(); }
    char *P_gninc() { return _Gninc(); }
    char *P_gndec() { return _Gndec(); }
    int B_overflow(int c) { return sbuf::overflow(c); }
    int B_underflow() { return sbuf::underflow(); }
    int B_sync() { return sbuf::sync(); }
    std::streamsize B_xsputn(const char *s, std::streamsize n) { return sbuf::xsputn(s, n); }
    std::streamsize B_showmanyc() { return sbuf::showmanyc(); }
    int B_pbackfail(int c) { return sbuf::pbackfail(c); }
    int B_uflow() { return sbuf::uflow(); }
    std::streamsize B_xsgetn(char *d, std::streamsize n) { return sbuf::xsgetn(d, n); }
    pos_type B_seekoff() { return sbuf::seekoff(0, 0); }
    pos_type B_seekpos(pos_type p) { return sbuf::seekpos(p); }
    sbuf *B_setbuf() { return sbuf::setbuf(0, 0); }
    void B_imbue(const std::locale &l) { sbuf::imbue(l); }
    void B_lock() { sbuf::_Lock(); }
    void B_unlock() { sbuf::_Unlock(); }
    // program overrides
    int overflow(int) override { overflows++; return -1; } // the put area is full: no room
    int sync() override { syncs++; return 0; }
    void _Unlock() override { unlocks++; if (on_unlock) on_unlock(); }
    pos_type seekoff(off_type off, int dir, int) override
    {
        cur_pos = (dir == 1 ? cur_pos : 0) + off;
        return pos_type(cur_pos);
    }
    pos_type seekpos(pos_type p, int) override { cur_pos = p._Myoff; return pos_type(cur_pos); }
    std::streamsize xsputn(const char *s, std::streamsize n) override
    {
        if (!wide) return sbuf::xsputn(s, n);
        std::streamsize k = n < 64 - wputn ? n : 64 - wputn;
        memcpy(wput + wputn, s, (size_t)k * 2);
        wputn += (int)k;
        return k;
    }
    std::streamsize xsgetn(char *d, std::streamsize n) override
    {
        if (!wide) return sbuf::xsgetn(d, n);
        std::streamsize k = n < wgetleft ? n : wgetleft;
        memcpy(d, wgetsrc, (size_t)k * 2);
        wgetsrc += k;
        wgetleft -= (int)k;
        return k;
    }
};

// no CRT, so no dynamic initialisation: the buffer is constructed by entry()
static char mb_mem[sizeof(MyBuf)] __attribute__((aligned(16)));
#define mb (*(MyBuf *)mb_mem)

// ---- vcruntime / msvcrt: operator new and delete, the classic std::exception, type_info -----------------------------
// (the declarations of <exception>, <new> and <typeinfo> of the CRT)
class exception {
public:
    exception(const char *const &, int);
    exception(const exception &);
    virtual ~exception();
    virtual const char *what() const;
    const char *_Mywhat;
    int _Mydofree;
};
struct __std_type_info_data { const char *_UndecoratedName; const char _DecoratedName[1]; };
extern "C" {
IMP int CDECL __std_type_info_compare(const __std_type_info_data *, const __std_type_info_data *);
IMP const char *CDECL __std_type_info_name(__std_type_info_data *, void *);
IMP void CDECL __std_type_info_destroy_list(void *);
}

static void test_vcruntime()
{
    void *p = ::operator new(24);
    check("operator_new", p != 0);
    memset(p, 1, 24);
    ::operator delete(p);
    void *q = ::operator new[](40);
    check("operator_new_array", q != 0);
    ::operator delete[](q);
    void *r = ::operator new(8);
    ::operator delete(r, 8);
    void *t = ::operator new[](8);
    ::operator delete[](t, 8);
    check("operator_delete_forms", true);

    const char *msg = "classic what";
    exception e(msg, 0);
    check("exception_what", seq(e.what(), "classic what") && e._Mydofree == 1 && e._Mywhat != msg);
    exception c(e);
    check("exception_copy", seq(c.what(), "classic what") && c._Mywhat != e._Mywhat);
    exception n(msg, 1);
    check("exception_nocopy", n._Mywhat == msg && n._Mydofree == 0);
    check("exception_virtual_what", ((const char *(THISCALL *)(void *))(*(void ***)&e)[1])(&e) != 0);
    e.exception::~exception();
    check("exception_dtor", e._Mywhat == 0 && e._Mydofree == 0);
    c.exception::~exception();

    __std_type_info_data a = {0, {'.'}}, b = {0, {'.'}};
    // the decorated names live in a real block: the flexible array of the C struct
    static struct { const char *u; char d[16]; } ta = {0, ".?AVfoo@@"}, tb = {0, ".?AVfoo@@"}, tc = {0, ".?AVbar@@"};
    check("type_info_compare", __std_type_info_compare((__std_type_info_data *)&ta, (__std_type_info_data *)&tb) == 0 &&
                                   __std_type_info_compare((__std_type_info_data *)&ta, (__std_type_info_data *)&tc) != 0);
    static struct { void *mem; void *next; } root = {0, 0};
    const char *nm = __std_type_info_name((__std_type_info_data *)&ta, &root);
    check("type_info_name", seq(nm, "class foo") && ta.u == nm);
    __std_type_info_destroy_list(&root);
    (void)a; (void)b;
}

// ---- the rest of the threading layer ----------------------------------------------------------------------------
struct xtime64 { long long sec; long nsec; };
extern "C" {
IMP int CDECL _Mtx_timedlock(void *, const xtime64 *);
IMP int CDECL _Mtx_current_owns(void *);
IMP int CDECL _Cnd_timedwait(void *, void *, const xtime64 *);
IMP void CDECL _Cnd_unregister_at_thread_exit(void *);
IMP int CDECL _Thrd_create(_Thrd_t *, int(CDECL *)(void *), void *);
IMP _Thrd_t CDECL _Thrd_current(void);
IMP int CDECL _Thrd_detach(_Thrd_t);
IMP unsigned CDECL _Thrd_hardware_concurrency(void);
IMP void CDECL _Thrd_sleep(const xtime64 *);
IMP void CDECL _Thrd_sleep_for(const unsigned long);
IMP void CDECL _Thrd_yield(void);
}
static volatile int created_ran;
static int CDECL created_fn(void *arg) { created_ran = (int)(size_t)arg; return 42; }

static xtime64 abs_after_ms(int ms)
{
    unsigned long long t = (unsigned long long)_Xtime_get_ticks(); // 100 ns since 1970
    t += (unsigned long long)ms * 10000;
    // no 64-bit division helper without the CRT: shift and subtract
    unsigned long long q = 0, r = 0;
    for (int i = 63; i >= 0; i--) {
        r = (r << 1) | ((t >> i) & 1);
        if (r >= 10000000ull) { r -= 10000000ull; q |= 1ull << i; }
    }
    xtime64 x = {(long long)q, (long)(r * 100)};
    return x;
}

static void test_threads_more()
{
    static char m[80] __attribute__((aligned(16)));
    static char cv[72] __attribute__((aligned(16)));
    _Mtx_init_in_situ(m, 1 | 4); // plain, timed
    check("mtx_timedlock", _Mtx_timedlock(m, &(const xtime64 &)abs_after_ms(100)) == 0);
    check("mtx_current_owns", _Mtx_current_owns(m) != 0);
    _Mtx_unlock(m);
    check("mtx_not_owned", _Mtx_current_owns(m) == 0);
    _Cnd_init_in_situ(cv);
    _Mtx_lock(m);
    xtime64 x = abs_after_ms(20);
    check("cnd_timedwait_timeout", STK(_Cnd_timedwait(cv, m, &x)) == 2 && _Mtx_current_owns(m) != 0);
    _Mtx_unlock(m);
    _Cnd_unregister_at_thread_exit(m);
    _Cnd_destroy_in_situ(cv);
    _Mtx_destroy_in_situ(m);

    _Thrd_t t;
    created_ran = 0;
    check("thrd_create", STK(_Thrd_create(&t, created_fn, (void *)5)) == 0 && t._Hnd);
    int code = 0;
    check("thrd_create_join", _Thrd_join(t, &code) == 0 && code == 42 && created_ran == 5);
    _Thrd_t d;
    check("thrd_create_detach", _Thrd_create(&d, created_fn, (void *)6) == 0 && _Thrd_detach(d) == 0);
    for (int i = 0; i < 400 && created_ran != 6; i++) Sleep(5);
    check("thrd_detached_ran", created_ran == 6);
    _Thrd_t cur = STK(_Thrd_current());
    check("thrd_current", cur._Id == GetCurrentThreadId());
    check("thrd_hardware_concurrency", _Thrd_hardware_concurrency() >= 1);
    long long t0 = _Xtime_get_ticks();
    xtime64 until = abs_after_ms(20);
    STKV(_Thrd_sleep(&until));
    STKV(_Thrd_sleep_for(10));
    _Thrd_yield();
    check("thrd_sleep", _Xtime_get_ticks() - t0 >= 25 * 10000);
}

// ---- basic_ios on its own, the vftables, and the destructors of the stream classes --------------------------------------
struct MyIos : bios {
    explicit MyIos(sbuf *s) { init(s); }
    ~MyIos() {}
};

static void test_ios_misc()
{
    mb.reset_put();
    {
        char buf[sizeof(MyIos) + 16];
        MyIos *mi = new (buf) MyIos(&mb);
        check("basic_ios_init", mi->rdbuf() == &mb && mi->good() && mi->_Fmtfl == 0x201 && mi->_Prec == 6 &&
                                    mi->_Fillch == ' ' && mi->_Ploc != 0);
        mi->~MyIos(); // the virtual call: MyIos's destructor, then basic_ios' (imported) one
        check("basic_ios_dtor_clears_locale", mi->_Ploc == 0);
    }
    // the base-object destructors of the stream classes, called directly
    char b1[sizeof(ostr) + 16], b2[sizeof(istr) + 16], b3[sizeof(iostr) + 16];
    ostr *o = new (b1) ostr(&mb);
    o->ostr::~ostr();
    istr *i = new (b2) istr(&mb);
    i->istr::~istr();
    iostr *io = new (b3) iostr(&mb);
    io->iostr::~iostr();
    check("stream_base_dtors", true);
    // ios_base::clear and ios_base::exceptions reached through ios_base itself
    char b4[sizeof(ostr) + 16];
    ostr *o2 = new (b4) ostr(&mb);
    bios &ios = *o2;
    ios.ios_base::clear(4, false);
    check("ios_base_clear", ios.bad());
    ios.ios_base::clear(0, false);
    o2->ostr::~ostr();

    // narrow read, the remaining protected accessors
    mb.reset_put();
    mb.set_get("abcdefgh");
    char b5[sizeof(istr) + 16];
    istr *rs = new (b5) istr(&mb);
    char got[8] = {0};
    check("istream_read", STK(&rs->read(got, 3)) == rs && seq(got, "abc") && rs->gcount() == 3);
    check("istream_read_short", rs->read(got, 8).gcount() == 5 && (static_cast<bios &>(*rs)._Mystate & 3) == 3);
    rs->istr::~istr();
    mb.reset_put();
    check("sb_accessors", mb.Pbase() == mb.put_area && mb.Epptr() == mb.put_area + 256);
    mb.Pbump(3);
    check("sb_pbump", mb.P_pptr() == mb.put_area + 3 && mb._Pcount == 253);
    mb.Setp3(mb.put_area, mb.put_area + 10, mb.put_area + 100);
    check("sb_setp3", mb.P_pptr() == mb.put_area + 10 && mb.Pbase() == mb.put_area && mb.Epptr() == mb.put_area + 100);
    mb.set_get("xyz");
    check("sb_eback_egptr", mb.Eback() != 0 && mb.Egptr() == mb.Eback() + 3);
    mb.reset_put();
    // the unsigned short spelling of _Fiopen
    check("fiopen_ushort_missing", std::_Fiopen((const unsigned short *)u"fi_missing_u.bin", 0x21, 0) == 0);
    check("codecvt_id", std::codecvt<char, char, _Mbstatet>::id._Id == 0);
}

// ---- streams --------------------------------------------------------------------------------------------------------------
static bool took(const char *expect)
{
    const char *got = mb.taken();
    bool ok = seq(got, expect);
    if (!ok) { put("  expected '"); put(expect); put("' got '"); put(got); put("'\n"); }
    return ok;
}
static std::ios_base &CDECL my_hex(std::ios_base &ios)
{
    ios._Fmtfl = (ios._Fmtfl & ~0xe00) | 0x800;
    return ios;
}
static void t_setfail(void *ios) { ((bios *)ios)->setstate(2); }
static void t_setexc(void *ios) { ((bios *)ios)->exceptions(2); }
static void *seen_by_manip;
static int t_int_target;
static void t_isint(void *is) { (void)(*(istr *)is >> t_int_target); } // a tail call: no frame of its own
static char nested_names[320];
static int nested_hit;
static void unlock_nested()
{
    // program code run from the sentry's unlock: it calls throwing entry points of its own
    nested_hit = try_call(t_xalloc, 0) == 1;
    memcpy(nested_names, C.names, sizeof nested_names);
}

static void test_streambuf()
{
    mb.reset_put();
    check("sb_indirection_pointers", mb._IGfirst == &mb._Gfirst && mb._IPfirst == &mb._Pfirst &&
                                         mb._IGnext == &mb._Gnext && mb._IPnext == &mb._Pnext &&
                                         mb._IGcount == &mb._Gcount && mb._IPcount == &mb._Pcount);
    check("sb_locale_slot", mb._Plocale != 0);
    check("sputc", STK(mb.sputc('Q')) == 'Q' && mb.P_pptr() == mb.put_area + 1 && mb._Pcount == 255);
    check("sputn", STK(mb.sputn("abc", 3)) == 3 && took("Qabc"));
    *mb._IPcount = 2;
    check("sputn_overflow", mb.sputn("wxyz", 4) == 2 && took("wx"));
    mb.set_get("hello");
    mb.P_gbump(2);
    check("gptr_gbump", *mb.P_gptr() == 'l' && mb._Gcount == 3);
    check("sgetc_sbumpc", mb.sgetc() == 'l' && mb.sbumpc() == 'l' && mb.snextc() == 'o');
    check("in_avail", mb.in_avail() == 1);
    check("pubsync", mb.pubsync() == 0 && mb.syncs == 1);
    char got[8] = {0};
    mb.set_get("xyz");
    check("sgetn", mb.sgetn(got, 2) == 2 && got[0] == 'x' && got[1] == 'y');

    // the runtime's own defaults of the protected virtuals
    check("sb_defaults", mb.B_overflow('x') == -1 && mb.B_underflow() == -1 && mb.B_sync() == 0 &&
                             mb.B_showmanyc() == 0 && mb.B_pbackfail('c') == -1);
    mb.set_get("");
    check("sb_uflow_default", mb.B_uflow() == -1);
    check("sb_setbuf_default", mb.B_setbuf() == &mb);
    std::locale tmp;
    mb.B_imbue(tmp);
    mb.B_lock();
    mb.B_unlock();
    mb.reset_put();
    check("sb_xsputn_default", mb.B_xsputn("ab", 2) == 2 && took("ab"));
    mb.set_get("0123456789");
    char d4[5] = {0};
    check("sb_xsgetn_default", mb.B_xsgetn(d4, 4) == 4 && seq(d4, "0123"));
    std::fpos<_Mbstatet> fpd = mb.B_seekoff();
    check("seekoff_base_default", fpd._Myoff == -1);
    fpd = mb.B_seekpos(std::fpos<_Mbstatet>(5));
    check("seekpos_base_default", fpd._Myoff == -1);

    // getloc: the locale of the buffer, returned through a hidden pointer after `this`
    std::locale loc = STK(mb.getloc());
    check("sb_getloc", loc._Ptr != 0 && loc._Ptr == std::locale::global());

    // _Init and the pointer accessors
    {
        static char fresh[sizeof(MyBuf)] __attribute__((aligned(16)));
        MyBuf *f = new (fresh) MyBuf;
        f->P_init();
        check("sb_Init", f->_IGfirst == &f->_Gfirst && f->_IPfirst == &f->_Pfirst && f->_IGnext == &f->_Gnext &&
                             f->_IPnext == &f->_Pnext && f->_IGcount == &f->_Gcount && f->_IPcount == &f->_Pcount &&
                             f->_Gfirst == 0 && f->_Pfirst == 0 && f->_Gcount == 0 && f->_Pcount == 0);
        char *gf = 0, *gn = 0, *pf = 0, *pn = 0;
        int gc = 7, pc = 9;
        f->P_init6(&gf, &gn, &gc, &pf, &pn, &pc);
        check("sb_Init6", f->_IGfirst == &gf && f->_IGnext == &gn && f->_IGcount == &gc && f->_IPfirst == &pf &&
                              f->_IPnext == &pn && f->_IPcount == &pc);
    }
    static char area[8];
    *mb._IPfirst = area;
    *mb._IPnext = area + 2;
    *mb._IPcount = 6;
    check("pnavail", mb.P_pnavail() == 6);
    *mb._IGnext = area + 1;
    *mb._IGcount = 5;
    check("gnavail", mb.P_gnavail() == 5);
    char *was = *mb._IGnext;
    check("gninc", mb.P_gninc() == was && *mb._IGnext == was + 1 && *mb._IGcount == 4);
    check("gndec", mb.P_gndec() == was && *mb._IGnext == was && *mb._IGcount == 5);
    mb.reset_put();
    char *pp = mb.P_pninc();
    check("sb_Pninc", pp == mb.put_area && mb.P_pptr() == mb.put_area + 1 && mb._Pcount == 255);
    mb.reset_put();
}

static void test_ostream()
{
    mb.reset_put();
    char buf[sizeof(ostr) + 16];
    memset(buf, 0x5a, sizeof buf);
    ostr *os = new (buf) ostr(&mb);
    bios &ios = *os;
    check("os_vbtable", (char *)&ios - (char *)os == 8 && (*(int **)os)[1] == 8);
    check("os_state", ios.good() && ios._Fmtfl == 0x201 && ios._Prec == 6 && ios._Fillch == ' ' &&
                          ios._Mystrbuf == &mb && ios.flags() == 0x201 && ios._Wide == 0);
    check("os_int", STK(&(*os << -42)) == os && took("-42"));
    check("os_int_min", &(*os << (int)0x80000000) == os && took("-2147483648"));
    check("os_uint", &(*os << 4000000000u) == os && took("4000000000"));
    check("os_ulong", &(*os << 4000000000ul) == os && took("4000000000"));
    check("os_long", &(*os << -7l) == os && took("-7"));
    check("os_llong", &(*os << -5000000000ll) == os && took("-5000000000"));
    check("os_ullong", &(*os << 18446744073709551615ull) == os && took("18446744073709551615"));
    check("os_ushort", &(*os << (unsigned short)65535) == os && took("65535"));
    check("os_short", &(*os << (short)-3) == os && took("-3"));
    check("os_bool", &(*os << true) == os && took("1"));
    ios._Fmtfl |= 0x4000;
    *os << false << true;
    check("os_boolalpha", took("falsetrue"));
    ios._Fmtfl = 0x201;
    *os << (const void *)0x1234;
    check("os_pointer", took(sizeof(void *) == 4 ? "00001234" : "0000000000001234"));
    ios._Fmtfl = 0x201 | 0x20;
    *os << 5 << 5u;
    check("showpos", took("+55"));
    ios._Fmtfl = 0x1 | 0x800;
    *os << 255;
    check("hex", took("ff"));
    ios._Fmtfl |= 0x8;
    *os << 255 << 0;
    check("hex_showbase", took("0xff0"));
    ios._Fmtfl |= 0x4;
    *os << -1;
    check("hex_upper_negative", took("0XFFFFFFFF"));
    ios._Fmtfl = 0x1 | 0x400 | 0x8;
    *os << 8;
    check("oct_showbase", took("010"));
    ios._Fmtfl = 0x201;
    STK(ios.width(8));
    check("width_get", ios.width() == 8);
    *os << 42;
    check("width_right", took("      42") && ios.width() == 0);
    ios._Fmtfl = 0x201 | 0x40;
    ios.width(6);
    *os << 42;
    check("width_left", took("42    "));
    ios._Fmtfl = 0x201 | 0x100;
    ios.width(6);
    *os << -42;
    check("width_internal", took("-   42"));
    ios._Fmtfl = 0x201;
    ios.fill('*');
    ios.width(5);
    *os << 7;
    check("fill_char", took("****7") && ios.fill() == '*');
    ios.fill(' ');
    *os << 3.5;
    os->put(' ');
    *os << 1e10;
    os->put(' ');
    *os << 123456789.0;
    os->put(' ');
    *os << 0.0001;
    check("double_general", took("3.5 1e+10 1.23457e+08 0.0001"));
    *os << 1.5f;
    os->put(' ');
    *os << (long double)2.25;
    check("float_long_double", took("1.5 2.25"));
    ios._Fmtfl = 0x201 | 0x2000;
    ios.precision(2);
    *os << 3.14159;
    os->put(' ');
    ios.precision(6);
    *os << 2.5;
    check("double_fixed", took("3.14 2.500000"));
    ios._Fmtfl = 0x201 | 0x1000;
    ios.precision(3);
    *os << 12345.678;
    check("double_scientific", took("1.235e+04"));
    ios._Fmtfl = 0x201 | 0x10;
    ios.precision(6);
    *os << 2.0;
    check("double_showpoint", took("2.00000"));
    ios._Fmtfl = 0x201;
    ios.width(9);
    *os << -1.5;
    check("double_width", took("     -1.5"));
    *os << my_hex << 255;
    check("manipulator", (ios._Fmtfl & 0xe00) == 0x800 && took("ff"));
    ios._Fmtfl = 0x201;
    os->put('Z');
    check("put_flush", &os->flush() == os && took("Z") && mb.syncs >= 1);
    os->write("hello", 5);
    check("write", took("hello"));
    int before = mb.syncs;
    ios._Fmtfl = 0x201 | 0x2; // unitbuf: _Osfx flushes through sync()
    os->_Osfx();
    check("osfx", ios.good() && mb.syncs == before + 1);
    ios._Fmtfl = 0x201;

    // state: a failed stream writes nothing; exceptions are real C++ exceptions
    ios.setstate(4);
    check("setstate_bad", !ios.good() && (ios._Mystate & 4) && ios.bad() && ios.fail() && !(bool)ios);
    *os << 5;
    check("failed_stream_silent", took("") && ios._Mystate == 4);
    ios.clear();
    check("clear", ios.good() && ios.rdstate() == 0 && (bool)ios);
    ios.clear(1);
    check("eof_state", ios.eof() && !ios.fail());
    ios.clear();
    ios.exceptions(2);
    check("exceptions_get", ios.exceptions() == 2);
    check("failbit_throws", try_call(t_setfail, &ios) == 1 &&
                                seq(C.names, ".?AVfailure@ios_base@std@@|.?AVsystem_error@std@@|.?AVruntime_error@std@@|.?AVexception@std@@|") &&
                                seq(C.what, "ios_base::failbit set: iostream error") && C.copy_ok && C.unwind_ok &&
                                C.col_ok && (ios._Mystate & 2) && C.val == 1 && seq(C.catname, "iostream"));
    ios.exceptions(0);
    ios.clear();
    *mb._IPcount = 0; // a put area with no room: overflow() is program code and returns the character... use a failing one
    mb.reset_put();
    ios.clear();
    // tie
    check("ios_tie_null", ios.tie() == 0);
    ios._Tiestr = os;
    check("ios_tie", ios.tie() == os);
    ios._Tiestr = 0;
    check("rdbuf_get_set", ios.rdbuf() == &mb && ios.rdbuf(&mb) == &mb);
    // the destructors are harmless
    os->~ostr();
    check("ostream_dtor_clears_locale", ios._Ploc == 0);
    mb.reset_put();

    // setf / unsetf / flags
    char buf2[sizeof(ostr) + 16];
    ostr *o2 = new (buf2) ostr(&mb);
    bios &i2 = *o2;
    check("flags_set", i2.flags(0x1) == 0x201 && i2.flags() == 1);
    check("setf1", i2.setf(0x800) == 1 && i2.flags() == 0x801);
    check("setf2", i2.setf(0x400, 0xe00) == 0x801 && (i2.flags() & 0xe00) == 0x400);
    i2.unsetf(0x400);
    check("unsetf", (i2.flags() & 0x400) == 0);
    check("precision_set", i2.precision(9) == 6 && i2.precision() == 9);
    o2->~ostr();
}


static void test_iostream()
{
    mb.reset_put();
    char buf[sizeof(iostr) + 16];
    memset(buf, 0x5a, sizeof buf);
    iostr *io = new (buf) iostr(&mb);
    istr *is = io;
    ostr *os = io;
    bios &ios = *os;
    check("iostr_layout", (void *)&ios != (void *)io && ios.good() && ios._Mystrbuf == &mb && ios._Fmtfl == 0x201 &&
                              is->_Chcount == 0 && (void *)static_cast<bios *>(is) == (void *)&ios);
    mb.set_get("3.25 -1e3 abc\nsecond line\nxx");
    double d = 0;
    check("is_double", STK(&(*is >> d)) == is && d == 3.25 && ios.good());
    check("is_double_exp", &(*is >> d) == is && d == -1000.0 && ios.good());
    check("peek", is->peek() == ' ' && is->get() == ' ' && is->peek() == 'a');
    char line[32];
    check("get_str", STK(&is->get(line, 16)) == is && seq(line, "abc") && is->gcount() == 3 && is->get() == '\n');
    check("get_str_limit", &is->get(line, 6) == is && seq(line, "secon") && is->gcount() == 5);
    char c1 = 0;
    check("get_char", &is->get(c1) == is && c1 == 'd' && is->gcount() == 1);
    char l2[16];
    check("get_delim", STK(&is->get(l2, 16, 'e')) == is && seq(l2, " lin") && is->gcount() == 4);
    *is >> d;
    check("is_double_fail", !ios.good() && (ios._Mystate & 2));
    ios._Mystate = 0;
    mb.set_get("17 -3 0x1F 4000000000");
    ios._Fmtfl = 0x1; // skipws only: the base comes from the prefix
    int iv = 0;
    *is >> iv;
    check("is_int_dec", iv == 17 && ios.good());
    *is >> iv;
    check("is_int_neg", iv == -3);
    *is >> iv;
    check("is_int_hex_prefix", iv == 31 && !(ios._Mystate & 2));
    unsigned uv = 0;
    ios._Fmtfl = 0x201;
    *is >> uv;
    check("is_uint", uv == 4000000000u);
    check("peek_eof", is->peek() == -1 && (ios._Mystate & 1));
    ios._Mystate = 0;
    mb.reset_put();
    *os << 77;
    check("iostream_write_side", took("77") && ios.good());
    io->~iostr();
}

static istr &CDECL my_manip_is(istr &is)
{
    seen_by_manip = &is;
    return *(istr *)0x1234;
}

static void test_regressions()
{
    mb.reset_put();
    char buf[sizeof(istr) + 16];
    memset(buf, 0x5a, sizeof buf);
    istr *is = new (buf) istr(&mb);
    bios &ios = *is;

    // _Ipfx skips white space, fails at end of input
    static const char text[] = "  \t\ntrail";
    mb.set_get(text);
    check("ipfx_skip", STK(is->_Ipfx(false)) && *mb.P_gptr() == 't');
    mb.P_setg((char *)text, (char *)text + sizeof text - 1, (char *)text + sizeof text - 1);
    check("ipfx_eof", !is->_Ipfx(false) && (ios._Mystate & 3) == 3);
    ios.clear();
    mb.set_get(text);
    check("ipfx_noskip", is->_Ipfx(true) && *mb.P_gptr() == ' ');

    // peek() and ignore() at the end of a good stream: eofbit only
    mb.set_get("");
    check("peek_eof_only_eofbit", is->peek() == -1 && ios._Mystate == 1);
    ios.clear();
    mb.set_get("");
    STK(&is->ignore(1, -1));
    check("ignore_eof_only_eofbit", ios._Mystate == 1 && is->gcount() == 0);
    ios.clear();
    mb.set_get("ab");
    is->ignore(1, -1);
    check("ignore_one", ios._Mystate == 0 && is->gcount() == 1 && is->peek() == 'b' && ios._Mystate == 0);

    // a failed sentry leaves a float alone
    float f = 1.5f;
    ios._Mystate = 4;
    mb.set_get("9.5 ");
    *is >> f;
    check("float_failed_sentry_unchanged", f == 1.5f);
    ios._Mystate = 0;
    *is >> f;
    check("float_extracts", f == 9.5f && ios._Mystate == 0);

    // unsigned extraction of negative numbers wraps like MSVC; out-of-range magnitudes fail
    unsigned u = 0;
    unsigned short us = 0;
    unsigned long long ull = 0;
    long l = 0;
    unsigned long ul = 0;
    long long ll = 0;
    short sh = 0;
    mb.set_get("-5 ");
    *is >> u;
    check("uint_negative_wraps", u == 4294967291u && ios._Mystate == 0);
    mb.set_get("4294967295 ");
    *is >> u;
    check("uint_max", u == 4294967295u && ios._Mystate == 0);
    mb.set_get("4294967296 ");
    *is >> u;
    check("uint_overflow_fails", (ios._Mystate & 2) != 0);
    ios._Mystate = 0;
    mb.set_get("-5 ");
    *is >> us;
    check("ushort_negative_wraps", us == 65531 && ios._Mystate == 0);
    mb.set_get("65535 ");
    *is >> us;
    check("ushort_max", us == 65535 && ios._Mystate == 0);
    mb.set_get("70000 ");
    *is >> us;
    check("ushort_overflow_fails", (ios._Mystate & 2) != 0 && us == 65535);
    ios._Mystate = 0;
    mb.set_get("-1 ");
    *is >> ull;
    check("ullong_negative_wraps", ull == 18446744073709551615ull && ios._Mystate == 0);
    mb.set_get("-123456 4000000000 -9000000000 -7 ");
    *is >> l >> ul >> ll >> sh;
    check("long_ulong_llong_short", l == -123456 && ul == 4000000000ul && ll == -9000000000ll && sh == -7 &&
                                        ios._Mystate == 0);

    // the istream manipulator overload: pf(*this) is what operator>> returns
    seen_by_manip = 0;
    check("istream_manip", &(*is >> my_manip_is) == (istr *)0x1234 && seen_by_manip == is);
    mb.set_get("");
    *is >> my_hex;
    check("istream_ios_manip", (ios._Fmtfl & 0xe00) == 0x800);
    ios._Fmtfl = 0x201;

    // ios_base::exceptions(mask) re-checks the state and throws ios_base::failure
    ios._Mystate = 0;
    ios.exceptions(2);
    check("exceptions_set_no_throw", ios._Except == 2 && ios._Mystate == 0);
    ios._Mystate = 2;
    check("exceptions_set_throws", try_call(t_setexc, &ios) == 1 &&
                                       seq(C.names, ".?AVfailure@ios_base@std@@|.?AVsystem_error@std@@|.?AVruntime_error@std@@|.?AVexception@std@@|") &&
                                       seq(C.what, "ios_base::failbit set: iostream error"));
    ios._Except = 0;
    ios._Mystate = 0;

    // a queued ios_base::failure is not raised early by throwing calls the program makes from the streambuf's unlock
    ios._Except = 2;
    mb.set_get("abc");
    mb.on_unlock = unlock_nested;
    nested_hit = 0;
    nested_names[0] = 0;
    int raised = try_call(t_isint, is);
    check("nested_call_keeps_own_exception", nested_hit && seq(nested_names, ".?AVbad_alloc@std@@|.?AVexception@std@@|"));
    check("queued_exception_survives_unlock", raised == 1 &&
                                                  seq(C.names, ".?AVfailure@ios_base@std@@|.?AVsystem_error@std@@|.?AVruntime_error@std@@|.?AVexception@std@@|"));
    mb.on_unlock = 0;
    ios._Except = 0;
    ios._Mystate = 0;
    is->~istr();
    check("istream_dtor_harmless", ios._Mystrbuf == &mb);
}

static void test_seek_wide()
{
    char buf[sizeof(istr) + 16];
    memset(buf, 0, sizeof buf);
    istr *is = new (buf) istr(&mb);
    bios &ios = *is;
    mb.cur_pos = 0;
    check("tellg_zero", STK(is->tellg())._Myoff == 0);
    check("seekg_off", STK(&is->seekg(123, 0)) == is && mb.cur_pos == 123);
    check("tellg_123", is->tellg()._Myoff == 123);
    check("seekg_pos", STK(&is->seekg(std::fpos<_Mbstatet>(456))) == is && mb.cur_pos == 456);
    check("tellg_456", is->tellg()._Myoff == 456);
    check("seekg_state_good", ios.good());

    // the wide spellings use the same object layout and the same streambuf virtuals
    wistr *wis = (wistr *)is;
    mb.cur_pos = 7;
    check("tellg_W", wis->tellg()._Myoff == 7);
    check("seekg_W_off", STK(&wis->seekg(99, 0)) == wis && mb.cur_pos == 99);
    check("seekg_W_pos", &wis->seekg(std::fpos<_Mbstatet>(33)) == wis && mb.cur_pos == 33);
    check("tellg_W_33", wis->tellg()._Myoff == 33);

    // a null buffer fails the seek instead of crashing
    ios._Mystate = 0;
    sbuf *keep = ios._Mystrbuf;
    ios._Mystrbuf = 0;
    is->seekg(std::fpos<_Mbstatet>(5));
    check("seekg_null_buf", (ios._Mystate & 2) != 0);
    ios._Mystrbuf = keep;
    ios._Mystate = 0;

    // wide read/write/gcount/clear drive xsgetn/xsputn with 2-byte elements
    mb.wide = true;
    wostr *wos = (wostr *)is; // the same object layout
    static const unsigned short text[] = {'h', 'e', 'l', 'l', 'o'};
    mb.wputn = 0;
    check("wide_write", STK(&wos->write((const wchar_t *)text, 5)) == wos && mb.wputn == 5 && mb.wput[0] == 'h' &&
                            mb.wput[4] == 'o');
    static const unsigned short more[] = {' ', 'w'};
    wos->write((const wchar_t *)more, 2);
    check("wide_write_more", mb.wputn == 7 && mb.wput[5] == ' ' && mb.wput[6] == 'w');
    static const unsigned short src[] = {'a', 'b', 'c', 'd', 'e'};
    mb.wgetsrc = src;
    mb.wgetleft = 5;
    wchar_t got[8] = {0};
    check("wide_read", STK(&wis->read(got, 4)) == wis && wis->gcount() == 4 && got[0] == 'a' && got[3] == 'd');
    check("wide_read_short", &wis->read(got, 4) == wis && wis->gcount() == 1 && (ios._Mystate & 3) == 3);
    ((wbios *)(void *)&ios)->clear(0, false);
    check("wide_clear", ios._Mystate == 0);
    mb.wide = false;
    is->~istr();
}

extern "C" void entry()
{
    out = GetStdHandle((DWORD)-11);
    new (mb_mem) MyBuf;
    test_threads();
    test_misc();
    test_vcruntime();
    test_exceptions();
    test_streambuf();
    test_ostream();
    test_iostream();
    test_regressions();
    test_seek_wide();
    test_threads_more();
    test_ios_misc();
    check("stack_balanced_after_every_call", stack_bad == 0);
    put("failures=");
    putu((unsigned)fails);
    put("\n");
    ExitProcess(fails ? 1 : 0);
}
