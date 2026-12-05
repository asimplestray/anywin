/* ws2_32: WSAStringToAddressA / W (the inverse of WSAAddressToStringA, ws2_async.c) and
 * WSAGetOverlappedResult.
 *
 * Overlapped socket I/O in this runtime completes inside the WSASend / WSARecv call: the OVERLAPPED
 * (WSAOVERLAPPED) is filled in and its event signalled before the call returns (stk_net.c), so the
 * result is normally final when WSAGetOverlappedResult looks at it.  An operation still marked
 * pending (STATUS_PENDING in Internal) is waited for on the event when fWait is set. */
#include "aw.h"
#include "aw_api.h"
#include "ws2_int.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <string.h>

#define WSA_IO_INCOMPLETE 996
#define STATUS_PENDING 0x103u
#define WAIT_OBJECT_0 0
#define WAIT_FAILED 0xFFFFFFFFu

DWORD WINAPI __aw_ntdll_RtlNtStatusToDosError(LONG status);

/* ---- WSAStringToAddress ----------------------------------------------------------------- */
static int parse_port(const char *s, uint16_t *port)
{
    if (!*s)
        return 0;
    unsigned v = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return 0;
        v = v * 10 + (unsigned)(*s - '0');
        if (v > 65535)
            return 0;
    }
    *port = htons((uint16_t)v);
    return 1;
}

/* "a.b.c.d" in the forms inet_addr accepts (1 to 4 parts, decimal, 0x hex or 0 octal), with an
 * optional ":port"; anything else, trailing blanks included, is rejected */
static int parse_v4(const char *str, uint8_t out[16])
{
    char host[64];
    const char *colon = strchr(str, ':');
    size_t n = colon ? (size_t)(colon - str) : strlen(str);
    uint16_t port = 0;
    if (!n || n >= sizeof host)
        return 0;
    memcpy(host, str, n);
    host[n] = 0;
    if (colon && (strchr(colon + 1, ':') || !parse_port(colon + 1, &port)))
        return 0;
    for (const char *p = host; *p; p++)
        if (!((*p >= '0' && *p <= '9') || *p == '.' || *p == 'x' || *p == 'X' ||
              (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')))
            return 0;
    struct in_addr a;
    if (!inet_aton(host, &a))
        return 0;
    memset(out, 0, 16);
    WORD fam = WS2_AF_INET;
    memcpy(out, &fam, 2);
    memcpy(out + 2, &port, 2); /* already network order */
    memcpy(out + 4, &a, 4);
    return 1;
}

/* "addr", "[addr]" or "[addr]:port", addr with an optional "%scope"; sockaddr_in6 in the Windows
 * layout (family 23, port, flowinfo, address at 8, scope id at 24) */
static int parse_v6(const char *str, uint8_t out[28])
{
    char host[96];
    uint16_t port = 0;
    const char *h = str;
    if (*str == '[') {
        const char *close = strchr(str, ']');
        if (!close)
            return 0;
        size_t n = (size_t)(close - str - 1);
        if (!n || n >= sizeof host)
            return 0;
        memcpy(host, str + 1, n);
        host[n] = 0;
        if (close[1] == ':') {
            if (!parse_port(close + 2, &port))
                return 0;
        } else if (close[1]) {
            return 0;
        }
    } else {
        size_t n = strlen(str);
        if (!n || n >= sizeof host)
            return 0;
        memcpy(host, h, n + 1);
    }
    uint32_t scope = 0;
    char *pct = strchr(host, '%');
    if (pct) {
        *pct = 0;
        if (!pct[1])
            return 0;
        for (const char *p = pct + 1; *p; p++) {
            if (*p < '0' || *p > '9')
                return 0;
            scope = scope * 10 + (uint32_t)(*p - '0');
        }
    }
    struct in6_addr a6;
    if (inet_pton(AF_INET6, host, &a6) != 1)
        return 0;
    memset(out, 0, 28);
    WORD fam = WS2_AF_INET6;
    memcpy(out, &fam, 2);
    memcpy(out + 2, &port, 2);
    memcpy(out + 8, &a6, 16);
    memcpy(out + 24, &scope, 4);
    return 1;
}

API(ws2_32, int, WSAStringToAddressA, (const char *str, int af, void *info, void *addr, int *len))
{
    (void)info;
    if (!str || !addr || !len) {
        ws_set_error(WSAEINVAL);
        return SOCKET_ERROR;
    }
    uint8_t tmp[28];
    int need;
    if (af == WS2_AF_INET) {
        if (!parse_v4(str, tmp)) {
            ws_set_error(WSAEINVAL);
            return SOCKET_ERROR;
        }
        need = 16;
    } else if (af == WS2_AF_INET6) {
        if (!parse_v6(str, tmp)) {
            ws_set_error(WSAEINVAL);
            return SOCKET_ERROR;
        }
        need = 28;
    } else {
        ws_set_error(WSAEINVAL);
        return SOCKET_ERROR;
    }
    if (*len < need) {
        *len = need;
        ws_set_error(WSAEFAULT);
        return SOCKET_ERROR;
    }
    memset(addr, 0, (size_t)need);
    memcpy(addr, tmp, (size_t)need);
    *len = need;
    return 0;
}

API(ws2_32, int, WSAStringToAddressW, (const WCHAR *str, int af, void *info, void *addr, int *len))
{
    if (!str) {
        ws_set_error(WSAEINVAL);
        return SOCKET_ERROR;
    }
    char *u = aw_w2u(str, -1);
    if (!u) {
        ws_set_error(WSAEINVAL);
        return SOCKET_ERROR;
    }
    int r = __aw_ws2_32_WSAStringToAddressA(u, af, info, addr, len);
    free(u);
    return r;
}

/* ---- WSAGetOverlappedResult --------------------------------------------------------------- */
/* WSAOVERLAPPED: Internal (status), InternalHigh (bytes), hEvent (AW_OV_*) */
API(ws2_32, BOOL, WSAGetOverlappedResult, (SOCKET s, void *ov, DWORD *transferred, BOOL wait, DWORD *flags))
{
    if (!ov || !transferred) {
        ws_set_error(WSAEFAULT);
        return FALSE;
    }
    if (fcntl((int)s, F_GETFD) < 0) {
        ws_set_error(WSAENOTSOCK);
        return FALSE;
    }
    volatile ULONG_PTR *status = &AW_OV_STATUS(ov);
    if ((uint32_t)*status == STATUS_PENDING) {
        HANDLE ev = AW_OV_EVENT(ov);
        ev = (HANDLE)((uintptr_t)ev & ~(uintptr_t)1);
        if (!wait) {
            ws_set_error(WSA_IO_INCOMPLETE);
            return FALSE;
        }
        if (!ev || __aw_kernel32_WaitForSingleObject(ev, 0xFFFFFFFFu) != WAIT_OBJECT_0) {
            ws_set_error(WSAEINVAL);
            return FALSE;
        }
    }
    if (flags)
        *flags = 0;
    uint32_t st = (uint32_t)*status;
    if (st != 0 && st != STATUS_PENDING) {
        *transferred = 0;
        ws_set_error((int)__aw_ntdll_RtlNtStatusToDosError((LONG)st));
        return FALSE;
    }
    *transferred = (DWORD)AW_OV_BYTES(ov);
    return TRUE;
}

/* ---- WSAAddressToStringW ------------------------------------------------------------------ */
API(ws2_32, int, WSAAddressToStringW, (void *addr, DWORD len, void *info, WCHAR *str, DWORD *strlenp))
{
    (void)info;
    if (!addr || !strlenp) {
        ws_set_error(WSAEINVAL);
        return SOCKET_ERROR;
    }
    char text[128];
    const uint16_t fam = *(const uint16_t *)addr;
    if (fam == WS2_AF_INET && len >= 16) {
        const uint8_t *p = (const uint8_t *)addr;
        char ip[INET_ADDRSTRLEN];
        if (!inet_ntop(AF_INET, p + 4, ip, sizeof ip))
            goto bad;
        uint16_t port;
        memcpy(&port, p + 2, 2);
        port = ntohs(port);
        if (port)
            snprintf(text, sizeof text, "%s:%u", ip, (unsigned)port);
        else
            snprintf(text, sizeof text, "%s", ip);
    } else if (fam == WS2_AF_INET6 && len >= 28) {
        const uint8_t *p = (const uint8_t *)addr;
        char ip[INET6_ADDRSTRLEN];
        if (!inet_ntop(AF_INET6, p + 8, ip, sizeof ip))
            goto bad;
        uint16_t port;
        memcpy(&port, p + 2, 2);
        port = ntohs(port);
        uint32_t scope;
        memcpy(&scope, p + 24, 4);
        if (scope)
            snprintf(text, sizeof text, "[%s%%%u]:%u", ip, (unsigned)scope, (unsigned)port);
        else if (port)
            snprintf(text, sizeof text, "[%s]:%u", ip, (unsigned)port);
        else
            snprintf(text, sizeof text, "[%s]", ip);
    } else {
        ws_set_error(WSAEAFNOSUPPORT);
        return SOCKET_ERROR;
    }
    WCHAR *w = aw_u2w(text, -1);
    if (!w) {
        ws_set_error(WSAENOBUFS);
        return SOCKET_ERROR;
    }
    DWORD need = (DWORD)aw_wcslen(w);
    if (*strlenp < need + 1) {
        *strlenp = need + 1;
        free(w);
        ws_set_error(WSAEFAULT);
        return SOCKET_ERROR;
    }
    memcpy(str, w, ((size_t)need + 1) * sizeof(WCHAR));
    free(w);
    *strlenp = need;
    return 0;
bad:
    ws_set_error(WSAEINVAL);
    return SOCKET_ERROR;
}
