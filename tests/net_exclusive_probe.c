/* Winsock SO_EXCLUSIVEADDRUSE probe.
 *
 * Windows applications set SO_EXCLUSIVEADDRUSE before binding; libcurl's threaded resolver does
 * exactly that when it builds its wakeup socketpair, and treats a failure as fatal (it reports
 * "getaddrinfo() thread failed to start"). The option must be accepted, and it must leave the
 * socket exclusive: a second bind of the same address has to fail. Loopback TCP only. */
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>

#ifndef SO_EXCLUSIVEADDRUSE
#define SO_EXCLUSIVEADDRUSE (~SO_REUSEADDR)
#endif

static int fails;

static void check(int ok, const char *what)
{
    if (ok) {
        printf("ok %s\n", what);
    } else {
        printf("FAIL %s (WSA %d)\n", what, WSAGetLastError());
        fails++;
    }
}

int main(void)
{
    WSADATA wd;
    check(WSAStartup(MAKEWORD(2, 2), &wd) == 0, "WSAStartup");

    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    check(listener != INVALID_SOCKET, "socket");
    if (listener == INVALID_SOCKET)
        return 1;

    /* Windows defaults this to FALSE; a fresh socket must not claim to be exclusive. */
    int def = -1, dlen = sizeof def;
    check(getsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&def, &dlen) == 0,
          "getsockopt(SO_EXCLUSIVEADDRUSE) before setting");
    check(def == 0, "SO_EXCLUSIVEADDRUSE defaults to 0");

    /* What curl's socketpair.c does before bind(). */
    int on = 1;
    check(setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&on, sizeof on) == 0,
          "setsockopt(SO_EXCLUSIVEADDRUSE) is accepted");

    int val = -1, len = sizeof val;
    check(getsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&val, &len) == 0,
          "getsockopt(SO_EXCLUSIVEADDRUSE) is accepted");
    check(val == 1, "SO_EXCLUSIVEADDRUSE reads back set after enabling it");

    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    check(bind(listener, (struct sockaddr *)&a, sizeof a) == 0, "bind after the option");

    int alen = sizeof a;
    check(getsockname(listener, (struct sockaddr *)&a, &alen) == 0 && ntohs(a.sin_port) != 0,
          "getsockname returns the bound port");
    check(listen(listener, 1) == 0, "listen");

    SOCKET c = socket(AF_INET, SOCK_STREAM, 0);
    check(c != INVALID_SOCKET, "socket client");
    check(connect(c, (struct sockaddr *)&a, sizeof a) == 0, "connect");
    SOCKET s = accept(listener, NULL, NULL);
    check(s != INVALID_SOCKET, "accept");

    char out = 'x', in = 0;
    check(send(c, &out, 1, 0) == 1, "send");
    check(recv(s, &in, 1, 0) == 1 && in == 'x', "recv");

    /* Exclusivity: while the first socket is bound and listening, a plain second bind must fail. */
    SOCKET second = socket(AF_INET, SOCK_STREAM, 0);
    check(bind(second, (struct sockaddr *)&a, sizeof a) == SOCKET_ERROR, "a second bind is refused");
    check(WSAGetLastError() == WSAEADDRINUSE, "the second bind reports WSAEADDRINUSE");

    closesocket(second);

    /* The two reuse modes conflict, in either order, and Windows reports WSAEINVAL without
     * changing either setting. */
    SOCKET a1 = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    check(setsockopt(a1, SOL_SOCKET, SO_REUSEADDR, (char *)&one, sizeof one) == 0,
          "SO_REUSEADDR is accepted");
    check(setsockopt(a1, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&one, sizeof one) == SOCKET_ERROR &&
              WSAGetLastError() == WSAEINVAL,
          "exclusive after reuse is refused with WSAEINVAL");
    int av = -1, al = sizeof av;
    check(getsockopt(a1, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&av, &al) == 0 && av == 0,
          "the refused exclusive option did not stick");
    closesocket(a1);

    SOCKET a2 = socket(AF_INET, SOCK_STREAM, 0);
    check(setsockopt(a2, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&one, sizeof one) == 0,
          "exclusive is accepted first");
    check(setsockopt(a2, SOL_SOCKET, SO_REUSEADDR, (char *)&one, sizeof one) == SOCKET_ERROR &&
              WSAGetLastError() == WSAEINVAL,
          "reuse after exclusive is refused with WSAEINVAL");
    int rv = -1, rl = sizeof rv;
    check(getsockopt(a2, SOL_SOCKET, SO_REUSEADDR, (char *)&rv, &rl) == 0 && rv == 0,
          "the refused reuse option did not stick");
    /* Windows cannot clear SO_EXCLUSIVEADDRUSE once set: a later FALSE is accepted and ignored. */
    int zero3 = 0, ev = 0, el = sizeof ev;
    check(setsockopt(a2, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&zero3, sizeof zero3) == 0,
          "a FALSE after TRUE is accepted");
    check(getsockopt(a2, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&ev, &el) == 0 && ev == 1,
          "the FALSE did not clear exclusivity");
    closesocket(a2);

    /* Distinct descriptors must keep independent state: the old fixed-slot table aliased
     * descriptors 1024 apart. */
    SOCKET many[40];
    int opened = 0;
    for (int i = 0; i < 40; i++) {
        many[i] = socket(AF_INET, SOCK_STREAM, 0);
        if (many[i] != INVALID_SOCKET)
            opened++;
    }
    if (opened == 40) {
        int one2 = 1, zero2 = 0;
        check(setsockopt(many[0], SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&one2, sizeof one2) == 0,
              "exclusive on the first of many");
        check(setsockopt(many[39], SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&zero2, sizeof zero2) == 0,
              "a FALSE on another socket is accepted");
        int m0 = 0, m39 = 1, l0 = sizeof m0, l39 = sizeof m39;
        check(getsockopt(many[0], SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&m0, &l0) == 0 && m0 == 1,
              "the first socket still reads back exclusive");
        check(getsockopt(many[39], SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&m39, &l39) == 0 && m39 == 0,
              "the other socket reads back not exclusive");
    }
    for (int i = 0; i < 40; i++)
        if (many[i] != INVALID_SOCKET)
            closesocket(many[i]);

    /* A FALSE request still validates the descriptor. */
    int zero = 0;
    check(setsockopt(INVALID_SOCKET, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&zero, sizeof zero) ==
              SOCKET_ERROR,
          "a FALSE on an invalid socket is an error");
    check(getsockopt(INVALID_SOCKET, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&val, &len) == SOCKET_ERROR,
          "getsockopt on an invalid socket is an error");

    closesocket(s);
    closesocket(c);
    closesocket(listener);
    WSACleanup();

    if (fails) {
        printf("net_exclusive: %d failure(s)\n", fails);
        return 1;
    }
    printf("net_exclusive: ok\n");
    return 0;
}
