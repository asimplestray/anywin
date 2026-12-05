/* anywin runtime - networking pieces for SuperTuxKart (worker B):
 *   WS2_32   WSASendTo / WSARecvFrom   (scatter/gather datagrams over the Linux socket fds)
 *   IPHLPAPI GetAdaptersAddresses      (from getifaddrs, IP_ADAPTER_ADDRESSES_LH x64 layout)
 *   DNSAPI   DnsQuery_W / DnsFree      (resolver of the C library: A, AAAA, CNAME, PTR, NS, MX, TXT, SRV) */
#include "aw.h"
#include "ws2_int.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <resolv.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

BOOL WINAPI __aw_kernel32_SetEvent(HANDLE h);

/* ===================================================================== */
/* WSASendTo / WSARecvFrom                                                 */
/* ===================================================================== */
typedef struct {
    ULONG len;
    char *buf;
} WSABUF_L; /* x64: ULONG, 4 bytes padding, pointer */

#define WS_MSG_OOB 1
#define WS_MSG_PEEK 2
#define WS_MSG_DONTROUTE 4
#define WS_MSG_PARTIAL 0x8000

/* OVERLAPPED: Internal +0, InternalHigh +8, hEvent +24 */
static void ov_complete(void *ov, DWORD bytes)
{
    *(uint64_t *)((char *)ov + 0) = 0;
    *(uint64_t *)((char *)ov + 8) = bytes;
    HANDLE ev = *(HANDLE *)((char *)ov + 24);
    if (ev)
        __aw_kernel32_SetEvent((HANDLE)((uintptr_t)ev & ~(uintptr_t)1));
}

static struct iovec *make_iov(const WSABUF_L *b, DWORD n, struct iovec *small, int cap)
{
    struct iovec *iov = n <= (DWORD)cap ? small : malloc(n * sizeof *iov);
    if (!iov)
        return NULL;
    for (DWORD i = 0; i < n; i++) {
        iov[i].iov_base = b[i].buf;
        iov[i].iov_len = b[i].len;
    }
    return iov;
}

API(ws2_32, int, WSASendTo, (SOCKET s, const WSABUF_L *bufs, DWORD count, DWORD *sent, DWORD flags,
                             const void *to, int tolen, void *ov, void *completion))
{
    if (!bufs || !count || (!sent && !ov)) {
        ws_set_error(WSAEFAULT);
        return SOCKET_ERROR;
    }
    if (completion) { /* alertable completion routines are not run by this runtime */
        ws_set_error(WSAEOPNOTSUPP);
        return SOCKET_ERROR;
    }
    struct iovec small[16], *iov = make_iov(bufs, count, small, 16);
    if (!iov) {
        ws_set_error(WSAENOBUFS);
        return SOCKET_ERROR;
    }
    struct sockaddr_storage ss;
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    if (to) {
        if (tolen <= 0 || tolen > (int)sizeof ss) {
            if (iov != small)
                free(iov);
            ws_set_error(WSAEFAULT);
            return SOCKET_ERROR;
        }
        memset(&ss, 0, sizeof ss);
        memcpy(&ss, to, (size_t)tolen);
        if (ss.ss_family == WS2_AF_INET6)
            ss.ss_family = AF_INET6;
        mh.msg_name = &ss;
        mh.msg_namelen = (socklen_t)tolen;
    }
    mh.msg_iov = iov;
    mh.msg_iovlen = count;
    ssize_t r = sendmsg((int)s, &mh, (int)(flags & (WS_MSG_OOB | WS_MSG_DONTROUTE)) | MSG_NOSIGNAL);
    int e = errno;
    if (iov != small)
        free(iov);
    if (r < 0) {
        if (e == EAGAIN)
            ws_async_write_blocked((int)s);
        ws_set_error(ws_errno_wsa(e));
        return SOCKET_ERROR;
    }
    if (sent)
        *sent = (DWORD)r;
    if (ov)
        ov_complete(ov, (DWORD)r);
    return 0;
}

API(ws2_32, int, WSARecvFrom, (SOCKET s, const WSABUF_L *bufs, DWORD count, DWORD *recvd, DWORD *flags, void *from,
                               int *fromlen, void *ov, void *completion))
{
    if (!bufs || !count || (!recvd && !ov) || (from && !fromlen)) {
        ws_set_error(WSAEFAULT);
        return SOCKET_ERROR;
    }
    if (completion) {
        ws_set_error(WSAEOPNOTSUPP);
        return SOCKET_ERROR;
    }
    struct iovec small[16], *iov = make_iov(bufs, count, small, 16);
    if (!iov) {
        ws_set_error(WSAENOBUFS);
        return SOCKET_ERROR;
    }
    struct sockaddr_storage ss;
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    if (from) {
        mh.msg_name = &ss;
        mh.msg_namelen = sizeof ss;
    }
    mh.msg_iov = iov;
    mh.msg_iovlen = count;
    int lf = flags ? (int)(*flags & (WS_MSG_OOB | WS_MSG_PEEK)) : 0;
    ssize_t r = recvmsg((int)s, &mh, lf);
    int e = errno;
    if (iov != small)
        free(iov);
    ws_async_read_done((int)s);
    if (r < 0) {
        ws_set_error(ws_errno_wsa(e));
        return SOCKET_ERROR;
    }
    if (from) {
        int n = (int)mh.msg_namelen < *fromlen ? (int)mh.msg_namelen : *fromlen;
        if (ss.ss_family == AF_INET6)
            ss.ss_family = WS2_AF_INET6;
        memcpy(from, &ss, (size_t)n);
        *fromlen = (int)mh.msg_namelen;
    }
    if (recvd)
        *recvd = (DWORD)r;
    if (flags)
        *flags = 0;
    if (mh.msg_flags & MSG_TRUNC) { /* datagram larger than the buffers: the data is kept, the call fails */
        if (flags)
            *flags = WS_MSG_PARTIAL;
        ws_set_error(WSAEMSGSIZE);
        return SOCKET_ERROR;
    }
    if (ov)
        ov_complete(ov, (DWORD)r);
    return 0;
}

/* ===================================================================== */
/* GetAdaptersAddresses                                                    */
/* ===================================================================== */
#define GAA_FLAG_SKIP_UNICAST 0x1
#define GAA_FLAG_SKIP_FRIENDLY_NAME 0x20
#define ERR_BUFFER_OVERFLOW 111
#define ERR_NO_DATA 232
#define ADAPTER_SIZE 448 /* IP_ADAPTER_ADDRESSES_LH, Vista SP1 and later */
#define UNICAST_SIZE 64  /* IP_ADAPTER_UNICAST_ADDRESS_LH */

struct nic_addr {
    struct nic_addr *next;
    int family; /* Linux AF_INET / AF_INET6 */
    uint8_t sa[28];
    int salen;
    int prefix;
};

struct nic {
    struct nic *next;
    char name[IF_NAMESIZE];
    unsigned index, flags;
    struct nic_addr *addrs, **tail;
    int has4, has6;
};

static int prefix_of(const struct sockaddr *m)
{
    if (!m)
        return 0;
    const uint8_t *p;
    int n;
    if (m->sa_family == AF_INET) {
        p = (const uint8_t *)&((const struct sockaddr_in *)m)->sin_addr;
        n = 4;
    } else if (m->sa_family == AF_INET6) {
        p = ((const struct sockaddr_in6 *)m)->sin6_addr.s6_addr;
        n = 16;
    } else
        return 0;
    int bits = 0;
    for (int i = 0; i < n; i++)
        bits += __builtin_popcount(p[i]);
    return bits;
}

static void free_nics(struct nic *n)
{
    while (n) {
        struct nic *next = n->next;
        for (struct nic_addr *a = n->addrs; a;) {
            struct nic_addr *an = a->next;
            free(a);
            a = an;
        }
        free(n);
        n = next;
    }
}

static struct nic *collect_nics(int family)
{
    struct ifaddrs *ifa, *i;
    struct nic *head = NULL, **tail = &head;
    if (getifaddrs(&ifa) != 0)
        return NULL;
    for (i = ifa; i; i = i->ifa_next) {
        if (!i->ifa_addr || (i->ifa_addr->sa_family != AF_INET && i->ifa_addr->sa_family != AF_INET6))
            continue;
        int af = i->ifa_addr->sa_family;
        if ((family == WS2_AF_INET && af != AF_INET) || (family == WS2_AF_INET6 && af != AF_INET6))
            continue;
        struct nic *n = head;
        while (n && strcmp(n->name, i->ifa_name))
            n = n->next;
        if (!n) {
            n = calloc(1, sizeof *n);
            if (!n)
                break;
            snprintf(n->name, sizeof n->name, "%s", i->ifa_name);
            n->index = if_nametoindex(i->ifa_name);
            n->flags = i->ifa_flags;
            n->tail = &n->addrs;
            *tail = n;
            tail = &n->next;
        }
        struct nic_addr *a = calloc(1, sizeof *a);
        if (!a)
            break;
        a->family = af;
        a->salen = af == AF_INET ? (int)sizeof(struct sockaddr_in) : (int)sizeof(struct sockaddr_in6);
        memcpy(a->sa, i->ifa_addr, (size_t)a->salen);
        if (af == AF_INET6)
            *(uint16_t *)a->sa = WS2_AF_INET6;
        a->prefix = prefix_of(i->ifa_netmask);
        *n->tail = a;
        n->tail = &a->next;
        if (af == AF_INET)
            n->has4 = 1;
        else
            n->has6 = 1;
    }
    freeifaddrs(ifa);
    return head;
}

static int read_sys(const char *name, const char *attr, char *out, size_t cap)
{
    char path[256];
    snprintf(path, sizeof path, "/sys/class/net/%s/%s", name, attr);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    if (!fgets(out, (int)cap, f))
        out[0] = 0;
    fclose(f);
    out[strcspn(out, "\n")] = 0;
    return 1;
}

static int sys_exists(const char *name, const char *attr)
{
    char path[256];
    snprintf(path, sizeof path, "/sys/class/net/%s/%s", name, attr);
    return access(path, F_OK) == 0;
}

/* carves pieces out of a destination buffer; with dst NULL it only counts */
struct arena {
    uint8_t *base;
    size_t off;
};

static void *ar_alloc(struct arena *a, size_t n)
{
    static __thread uint8_t scratch[4096];
    size_t at = (a->off + 7) & ~(size_t)7;
    a->off = at + n;
    if (a->base)
        return a->base + at;
    memset(scratch, 0, n < sizeof scratch ? n : sizeof scratch);
    return scratch; /* sizing pass: the pieces are never larger than the scratch area */
}

static WCHAR *ar_wstr(struct arena *a, const char *s)
{
    size_t n = strlen(s);
    WCHAR *w = ar_alloc(a, (n + 1) * sizeof(WCHAR));
    for (size_t i = 0; i <= n; i++)
        w[i] = (WCHAR)(unsigned char)s[i];
    return w;
}

static void fill_adapters(struct arena *a, struct nic *nics, DWORD flags, uint8_t **first)
{
    uint8_t *prev = NULL;
    *first = NULL;
    for (struct nic *n = nics; n; n = n->next) {
        uint8_t *p = ar_alloc(a, ADAPTER_SIZE);
        if (a->base) {
            if (prev)
                *(void **)(prev + 8) = p;
            else
                *first = p;
        }
        prev = p;
        char buf[128], mac[64];
        int is_lo = (n->flags & IFF_LOOPBACK) != 0;
        int wireless = sys_exists(n->name, "wireless") || sys_exists(n->name, "phy80211");
        int ifindex = (int)n->index;
        DWORD iftype = is_lo ? 24 : wireless ? 71 : sys_exists(n->name, "tun_flags") ? 131 : 6;
        uint32_t h = 2166136261u;
        for (const char *c = n->name; *c; c++)
            h = (h ^ (uint8_t)*c) * 16777619u;
        char guid[48];
        snprintf(guid, sizeof guid, "{%08X-%04X-4000-8000-%012llX}", h, (unsigned)ifindex & 0xFFFF,
                 (unsigned long long)ifindex);
        char *name = ar_alloc(a, strlen(guid) + 1);
        memcpy(name, guid, strlen(guid) + 1);

        *(DWORD *)(p + 0) = ADAPTER_SIZE;
        *(DWORD *)(p + 4) = (DWORD)ifindex;
        *(char **)(p + 16) = name;
        *(WCHAR **)(p + 56) = ar_wstr(a, "");           /* DnsSuffix */
        *(WCHAR **)(p + 64) = ar_wstr(a, n->name);      /* Description */
        *(WCHAR **)(p + 72) = (flags & GAA_FLAG_SKIP_FRIENDLY_NAME) ? NULL : ar_wstr(a, n->name);
        /* PhysicalAddress: [8] at +80, length at +88 */
        memset(p + 80, 0, 8);
        DWORD maclen = 0;
        if (!is_lo && read_sys(n->name, "address", mac, sizeof mac)) {
            unsigned b[8];
            int k = sscanf(mac, "%x:%x:%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &b[6], &b[7]);
            for (int i = 0; i < k && i < 8; i++)
                p[80 + i] = (uint8_t)b[i];
            maclen = (DWORD)(k > 8 ? 8 : k);
        }
        *(DWORD *)(p + 88) = maclen;
        *(DWORD *)(p + 92) = (n->has4 ? 0x80 : 0) | (n->has6 ? 0x100 : 0); /* IPV4_ENABLED / IPV6_ENABLED */
        DWORD mtu = 1500;
        if (read_sys(n->name, "mtu", buf, sizeof buf) && atoi(buf) > 0)
            mtu = (DWORD)atoi(buf);
        *(DWORD *)(p + 96) = mtu;
        *(DWORD *)(p + 100) = iftype;
        *(DWORD *)(p + 104) = (n->flags & IFF_UP) && (n->flags & IFF_RUNNING) ? 1 : 2; /* IfOperStatusUp / Down */
        *(DWORD *)(p + 108) = n->has6 ? (DWORD)ifindex : 0;
        uint64_t speed = 1000000000ull;
        if (read_sys(n->name, "speed", buf, sizeof buf) && atoll(buf) > 0)
            speed = (uint64_t)atoll(buf) * 1000000ull;
        *(uint64_t *)(p + 184) = speed;                 /* TransmitLinkSpeed */
        *(uint64_t *)(p + 192) = speed;                 /* ReceiveLinkSpeed */
        *(DWORD *)(p + 216) = 25;                       /* Ipv4Metric */
        *(DWORD *)(p + 220) = 25;                       /* Ipv6Metric */
        *(uint64_t *)(p + 224) = ((uint64_t)ifindex << 24) | ((uint64_t)iftype << 48); /* NET_LUID */
        *(DWORD *)(p + 248) = 1;                        /* CompartmentId */
        *(DWORD *)(p + 268) = 1;                        /* NET_IF_CONNECTION_DEDICATED */

        if (!(flags & GAA_FLAG_SKIP_UNICAST)) {
            uint8_t *uprev = NULL;
            for (struct nic_addr *ad = n->addrs; ad; ad = ad->next) {
                uint8_t *u = ar_alloc(a, UNICAST_SIZE);
                uint8_t *sa = ar_alloc(a, (size_t)ad->salen);
                memcpy(sa, ad->sa, (size_t)ad->salen);
                if (a->base) {
                    if (uprev)
                        *(void **)(uprev + 8) = u;
                    else
                        *(void **)(p + 24) = u;          /* FirstUnicastAddress */
                }
                uprev = u;
                *(DWORD *)(u + 0) = UNICAST_SIZE;
                *(DWORD *)(u + 4) = is_lo ? 0 : 1;       /* IP_ADAPTER_ADDRESS_DNS_ELIGIBLE */
                *(void **)(u + 16) = sa;                 /* Address.lpSockaddr */
                *(int *)(u + 24) = ad->salen;            /* Address.iSockaddrLength */
                *(DWORD *)(u + 32) = 1;                  /* PrefixOrigin: manual */
                *(DWORD *)(u + 36) = 1;                  /* SuffixOrigin: manual */
                *(DWORD *)(u + 40) = 4;                  /* DadState: preferred */
                *(DWORD *)(u + 44) = 0xFFFFFFFFu;        /* ValidLifetime */
                *(DWORD *)(u + 48) = 0xFFFFFFFFu;        /* PreferredLifetime */
                *(DWORD *)(u + 52) = 0xFFFFFFFFu;        /* LeaseLifetime */
                u[56] = (uint8_t)ad->prefix;             /* OnLinkPrefixLength */
            }
        }
    }
}

API(iphlpapi, ULONG, GetAdaptersAddresses, (ULONG family, ULONG flags, void *reserved, void *addrs, ULONG *size))
{
    (void)reserved;
    if (!size)
        return 87;
    if (AW_X86) /* the records below use the x64 layout; x86 has none yet: no adapters */
        return 232; /* ERROR_NO_DATA */
    if (family != 0 && family != WS2_AF_INET && family != WS2_AF_INET6)
        return 87;
    struct nic *nics = collect_nics((int)family);
    if (!nics)
        return ERR_NO_DATA;
    struct arena measure = {NULL, 0};
    uint8_t *first;
    fill_adapters(&measure, nics, flags, &first);
    size_t need = measure.off;
    DWORD ret = 0;
    if (!addrs || *size < need) {
        *size = (ULONG)need;
        ret = ERR_BUFFER_OVERFLOW;
    } else {
        struct arena a = {addrs, 0};
        memset(addrs, 0, need);
        fill_adapters(&a, nics, flags, &first);
        *size = (ULONG)a.off;
    }
    free_nics(nics);
    return ret;
}

/* ===================================================================== */
/* DnsQuery_W / DnsFree                                                    */
/* ===================================================================== */
#define DNS_ERROR_RCODE_SERVER_FAILURE 9002
#define DNS_ERROR_RCODE_NAME_ERROR 9003
#define DNS_INFO_NO_RECORDS 9501
#define ERR_TIMEOUT 1460

#define DNS_TYPE_A 1
#define DNS_TYPE_NS 2
#define DNS_TYPE_CNAME 5
#define DNS_TYPE_PTR 12
#define DNS_TYPE_MX 15
#define DNS_TYPE_TEXT 16
#define DNS_TYPE_AAAA 28
#define DNS_TYPE_SRV 33

/* DNS_RECORDW (x64): pNext 0, pName 8, wType 16, wDataLength 18, Flags 20, dwTtl 24, Data 32 */
#define REC_HDR 32
#define REC_ANSWER_UNICODE 9 /* DnsSectionAnswer | DnsCharSetUnicode << 3 */

static WCHAR *wide_dup_into(uint8_t **cursor, const char *s)
{
    size_t n = strlen(s);
    WCHAR *w = (WCHAR *)*cursor;
    for (size_t i = 0; i <= n; i++)
        w[i] = (WCHAR)(unsigned char)s[i];
    *cursor += (n + 1) * sizeof(WCHAR);
    return w;
}

/* "x.y." -> "x.y" */
static void trim_dot(char *s)
{
    size_t n = strlen(s);
    if (n > 1 && s[n - 1] == '.')
        s[n - 1] = 0;
}

/* The C library's resolver delivers raw messages (libresolv's parser is not linked), so the
 * message is walked here. dn_name: expands the (possibly compressed) name at p into out;
 * returns the number of bytes the name occupies at p, or -1. */
static int dn_name(const uint8_t *msg, const uint8_t *end, const uint8_t *p, char *out, size_t cap)
{
    size_t o = 0;
    int consumed = -1, jumps = 0;
    const uint8_t *q = p;
    for (;;) {
        if (q >= end)
            return -1;
        unsigned l = *q;
        if ((l & 0xC0) == 0xC0) {
            if (q + 1 >= end || ++jumps > 64)
                return -1;
            if (consumed < 0)
                consumed = (int)(q + 2 - p);
            q = msg + (((l & 0x3F) << 8) | q[1]);
            continue;
        }
        if (l & 0xC0)
            return -1;
        q++;
        if (!l) {
            if (consumed < 0)
                consumed = (int)(q - p);
            break;
        }
        if (q + l > end || o + l + 2 > cap)
            return -1;
        memcpy(out + o, q, l);
        o += l;
        out[o++] = '.';
        q += l;
    }
    out[o] = 0;
    return consumed;
}

/* One record, built in a single allocation (the record, its pointers' targets, its name). */
static uint8_t *build_record(const uint8_t *msgbase, const uint8_t *msgend, const char *name, int type,
                             uint32_t ttl, const uint8_t *rd, int rdlen)
{
    char owner[1025], target[1025];
    snprintf(owner, sizeof owner, "%s", name);
    trim_dot(owner);
    size_t extra = (strlen(owner) + 1) * sizeof(WCHAR), fixed = 0;
    target[0] = 0;
    int nstr = 0;
    switch (type) {
    case DNS_TYPE_A:
        if (rdlen != 4)
            return NULL;
        fixed = 8;
        break;
    case DNS_TYPE_AAAA:
        if (rdlen != 16)
            return NULL;
        fixed = 16;
        break;
    case DNS_TYPE_CNAME:
    case DNS_TYPE_PTR:
    case DNS_TYPE_NS:
        if (dn_name(msgbase, msgend, rd, target, sizeof target) < 0)
            return NULL;
        trim_dot(target);
        fixed = 8;
        extra += (strlen(target) + 1) * sizeof(WCHAR);
        break;
    case DNS_TYPE_MX:
        if (rdlen < 3 || dn_name(msgbase, msgend, rd + 2, target, sizeof target) < 0)
            return NULL;
        trim_dot(target);
        fixed = 16;
        extra += (strlen(target) + 1) * sizeof(WCHAR);
        break;
    case DNS_TYPE_SRV:
        if (rdlen < 7 || dn_name(msgbase, msgend, rd + 6, target, sizeof target) < 0)
            return NULL;
        trim_dot(target);
        fixed = 16;
        extra += (strlen(target) + 1) * sizeof(WCHAR);
        break;
    case DNS_TYPE_TEXT: {
        for (int i = 0; i < rdlen;) {
            int l = rd[i];
            if (i + 1 + l > rdlen)
                return NULL;
            nstr++;
            extra += ((size_t)l + 1) * sizeof(WCHAR);
            i += 1 + l;
        }
        fixed = 8 + 8 * (size_t)(nstr ? nstr : 1); /* dwStringCount (+pad) and the pointer array */
        break;
    }
    default:
        return NULL;
    }
    uint8_t *rec = calloc(1, REC_HDR + fixed + extra + 8);
    if (!rec)
        return NULL;
    uint8_t *cur = rec + REC_HDR + fixed;
    *(WCHAR **)(rec + 8) = wide_dup_into(&cur, owner);
    *(WORD *)(rec + 16) = (WORD)type;
    *(DWORD *)(rec + 20) = REC_ANSWER_UNICODE;
    *(DWORD *)(rec + 24) = ttl;
    uint8_t *d = rec + 32;
    WORD dlen = 0;
    switch (type) {
    case DNS_TYPE_A:
        memcpy(d, rd, 4); /* network byte order, as IP4_ADDRESS */
        dlen = 4;
        break;
    case DNS_TYPE_AAAA:
        memcpy(d, rd, 16);
        dlen = 16;
        break;
    case DNS_TYPE_CNAME:
    case DNS_TYPE_PTR:
    case DNS_TYPE_NS:
        *(WCHAR **)d = wide_dup_into(&cur, target);
        dlen = 8;
        break;
    case DNS_TYPE_MX:
        *(WCHAR **)d = wide_dup_into(&cur, target);
        *(WORD *)(d + 8) = (WORD)(rd[0] << 8 | rd[1]);
        dlen = 16;
        break;
    case DNS_TYPE_SRV:
        *(WCHAR **)d = wide_dup_into(&cur, target);
        *(WORD *)(d + 8) = (WORD)(rd[0] << 8 | rd[1]);  /* priority */
        *(WORD *)(d + 10) = (WORD)(rd[2] << 8 | rd[3]); /* weight */
        *(WORD *)(d + 12) = (WORD)(rd[4] << 8 | rd[5]); /* port */
        dlen = 16;
        break;
    case DNS_TYPE_TEXT: {
        *(DWORD *)d = (DWORD)nstr;
        WCHAR **arr = (WCHAR **)(d + 8);
        int k = 0;
        for (int i = 0; i < rdlen;) {
            int l = rd[i];
            WCHAR *w = (WCHAR *)cur;
            for (int j = 0; j < l; j++)
                w[j] = rd[i + 1 + j];
            w[l] = 0;
            cur += ((size_t)l + 1) * sizeof(WCHAR);
            arr[k++] = w;
            i += 1 + l;
        }
        dlen = (WORD)(8 + 8 * nstr);
        break;
    }
    }
    *(WORD *)(rec + 18) = dlen;
    return rec;
}

API(dnsapi, LONG, DnsQuery_W, (const WCHAR *name, WORD type, DWORD options, void *extra, void **result,
                               void **reserved))
{
    (void)options;
    (void)extra;
    if (AW_X86) /* DNS_RECORD is written in the x64 layout; x86 not yet */
        return 9501; /* DNS_INFO_NO_RECORDS */
    if (reserved)
        *reserved = NULL;
    if (!result)
        return 87;
    *result = NULL;
    if (!name || !*name)
        return 87;
    char *host = aw_w2u(name, -1);
    if (!host)
        return 87;
    struct __res_state st;
    memset(&st, 0, sizeof st);
    if (res_ninit(&st) != 0) {
        free(host);
        return ERR_TIMEOUT;
    }
    unsigned char ans[8192];
    int len = res_nquery(&st, host, 1 /* C_IN */, type, ans, sizeof ans);
    int herr = st.res_h_errno;
    res_nclose(&st);
    free(host);
    if (len < 0) {
        switch (herr) {
        case HOST_NOT_FOUND: return DNS_ERROR_RCODE_NAME_ERROR;
        case NO_DATA: return DNS_INFO_NO_RECORDS;
        case TRY_AGAIN: return ERR_TIMEOUT;
        default: return DNS_ERROR_RCODE_SERVER_FAILURE;
        }
    }
    if (len < 12)
        return DNS_ERROR_RCODE_SERVER_FAILURE;
    const uint8_t *msg = ans, *end = ans + len, *p = ans + 12;
    int qd = msg[4] << 8 | msg[5], an = msg[6] << 8 | msg[7];
    uint8_t *head = NULL, **tail = &head;
    char nm[1025];
    for (int i = 0; i < qd; i++) { /* skip the question section */
        int c = dn_name(msg, end, p, nm, sizeof nm);
        if (c < 0 || p + c + 4 > end)
            return DNS_ERROR_RCODE_SERVER_FAILURE;
        p += c + 4;
    }
    for (int i = 0; i < an; i++) {
        int c = dn_name(msg, end, p, nm, sizeof nm);
        if (c < 0 || p + c + 10 > end)
            break;
        p += c;
        int rt = p[0] << 8 | p[1], cls = p[2] << 8 | p[3];
        uint32_t ttl = (uint32_t)p[4] << 24 | (uint32_t)p[5] << 16 | (uint32_t)p[6] << 8 | p[7];
        int rdlen = p[8] << 8 | p[9];
        p += 10;
        if (p + rdlen > end)
            break;
        const uint8_t *rd = p;
        p += rdlen;
        if (cls != 1 || (rt != type && rt != DNS_TYPE_CNAME)) /* CNAME links of the chain are returned too */
            continue;
        uint8_t *rec = build_record(msg, end, nm, rt, ttl, rd, rdlen);
        if (!rec)
            continue;
        *tail = rec;
        tail = (uint8_t **)rec; /* pNext is the first field */
    }
    if (!head)
        return DNS_INFO_NO_RECORDS;
    *result = head;
    return 0;
}

/* DnsFreeFlat 0, DnsFreeRecordList 1, DnsFreeParsedMessageFields 2 */
API(dnsapi, void, DnsFree, (void *data, int kind))
{
    if (!data)
        return;
    if (kind == 1) {
        for (uint8_t *r = data; r;) {
            uint8_t *next = *(uint8_t **)r;
            free(r);
            r = next;
        }
    } else if (kind == 0)
        free(data);
}
