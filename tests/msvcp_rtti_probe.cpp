#include <stdint.h>
// Probe for __RTDynamicCast / __RTCastToVoid / __RTtypeid with real MSVC x64 RTTI.
//
// Built by tests/msvcp_rtti.sh with clang for the x86_64-pc-windows-msvc target (the MSVC C++ ABI
// and its RTTI tables) and linked with lld-link, without any CRT. The classes below create the
// complete object locators, class hierarchy descriptors, base class arrays and type descriptors
// the runtime walks. Returns 0 when every cast has the expected result, otherwise the 1-based
// number of the first failing CHECK.

extern "C" void *__RTDynamicCast(void *, long, void *, void *, int);
extern "C" void *__RTCastToVoid(void *);
extern "C" void *__RTtypeid(void *);

struct A {
    virtual ~A();
    int a;
};
A::~A() {}
struct B : A {
    int b;
    ~B() override;
};
B::~B() {}

struct L {
    virtual ~L();
    int l;
};
L::~L() {}
struct R {
    virtual ~R();
    int r;
};
R::~R() {}
struct Both : L, R {
    int x;
    ~Both() override;
};
Both::~Both() {}

struct V {
    virtual ~V();
    int v;
};
V::~V() {}
struct D1 : virtual V {
    int d1;
    ~D1() override;
};
D1::~D1() {}
struct D2 : virtual V {
    int d2;
    ~D2() override;
};
D2::~D2() {}
struct DD : D1, D2 {
    int dd;
    ~DD() override;
};
DD::~DD() {}

struct X {
    virtual ~X();
    int x;
};
X::~X() {}
struct Y1 : X {
    int y1;
    ~Y1() override;
};
Y1::~Y1() {}
struct Y2 : X {
    int y2;
    ~Y2() override;
};
Y2::~Y2() {}
struct Z : Y1, Y2 {
    int z;
    ~Z() override;
};
Z::~Z() {}

struct W {
    virtual ~W();
    int w;
};
W::~W() {}
struct M : Y1, Y2, W {
    int m;
    ~M() override;
};
M::~M() {}

static int step;
#define CHECK(cond)                                                                                      \
    do {                                                                                                 \
        step++;                                                                                          \
        if (!(cond))                                                                                     \
            return step;                                                                                 \
    } while (0)

/* the type descriptor of an object's complete type, from its complete object locator */
static void *complete_td(void *p)
{
    void **vft = *(void ***)p;
    const int *col = (const int *)vft[-1];
#ifdef _M_IX86
    return (void *)(uintptr_t)(unsigned)col[3]; /* x86 locator: pointers */
#else
    const char *base = (const char *)col - col[5]; /* x64 locator: pSelf is the last field */
    return (void *)(base + col[3]);
#endif
}

extern "C" int entry()
{
    B b;
    b.a = 1;
    b.b = 2;
    A *pa = &b;
    CHECK(dynamic_cast<B *>(pa) == &b);          /* single inheritance downcast */
    CHECK(dynamic_cast<A *>(&b) == &b);          /* upcast is free */
    CHECK(dynamic_cast<B *>((A *)nullptr) == nullptr);

    Both both;
    both.l = 3;
    both.r = 4;
    L *pl = &both;
    R *pr = &both;
    CHECK(dynamic_cast<R *>(pl) == pr);          /* multiple-inheritance crosscast */
    CHECK(dynamic_cast<L *>(pr) == pl);
    CHECK(dynamic_cast<Both *>(pr) == &both);    /* downcast from a secondary base */
    CHECK(dynamic_cast<void *>(pr) == &both);    /* complete object through __RTCastToVoid */
    CHECK(dynamic_cast<void *>(pl) == &both);
    CHECK(__RTCastToVoid(pr) == &both);

    DD dd;
    dd.v = 5;
    V *pv = &dd;
    D1 *p1 = &dd;
    D2 *p2 = &dd;
    CHECK(dynamic_cast<V *>(p1) == pv);          /* virtual base upcast (pdisp/vdisp) */
    CHECK(dynamic_cast<DD *>(pv) == &dd);        /* downcast through a virtual base */
    CHECK(dynamic_cast<D2 *>(p1) == p2);         /* crosscast through the virtual base */
    CHECK(dynamic_cast<D1 *>(p2) == p1);

    Z z;
    ((X &)(Y1 &)z).x = 6;
    z.y1 = 7;
    z.y2 = 8;
    z.z = 9;
    Y1 *py1 = &z;
    Y2 *py2 = &z;
    CHECK(dynamic_cast<Z *>(py2) == &z);
    CHECK(dynamic_cast<Z *>(py1) == &z);

    M m;
    m.y1 = 10;
    m.y2 = 11;
    m.w = 12;
    m.m = 13;
    W *pw = &m;
    CHECK(dynamic_cast<X *>(pw) == nullptr);     /* X is ambiguous in M: no unique base */
    CHECK(dynamic_cast<Y2 *>(pw) == (Y2 *)&m);   /* the other targets are unique */
    CHECK(dynamic_cast<M *>(pw) == &m);

    CHECK(__RTtypeid(pa) == complete_td(&b));
    CHECK(__RTtypeid(pv) == complete_td(pv));
    CHECK(__RTDynamicCast(&b, 0, complete_td(&b), complete_td(&b), 0) == &b);
    return 0;
}
