/* iphlpapi: IP-level tables and notifications.
 *   - the unicast address table (GetUnicastIpAddressTable / GetUnicastIpAddressEntry, Vista+)
 *   - change notifications (NotifyUnicastIpAddressChange, NotifyIpInterfaceChange,
 *     NotifyRouteChange2, CancelMibChangeNotify2): the initial notification is delivered
 *     asynchronously on a thread of its own, as Windows does from its thread pool; later address
 *     changes are not monitored, so no further callbacks come
 *   - the IPv4 legacy tables: GetAdaptersInfo, GetIpAddrTable, GetIfEntry, GetBestRoute,
 *     GetBestInterface (routes from /proc/net/route)
 * Addresses come from getifaddrs(), interface data from /sys/class/net, with the interface
 * index, NET_LUID and GUID encodings of iphlpapi_if.c. */
#include "aw.h"
#include "k32.h"
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#define ERR_INVALID_PARAMETER 87
#define ERR_NOT_ENOUGH_MEMORY 8
#define ERR_INVALID_DATA 13
#define ERR_INSUFFICIENT_BUFFER 122
#define ERR_BUFFER_OVERFLOW 111
#define ERR_NO_DATA 232
#define ERR_CAN_NOT_COMPLETE 1003
#define ERR_NOT_FOUND 1168
#define W_AF_UNSPEC 0
#define W_AF_INET 2
#define W_AF_INET6 23

extern DWORD WINAPI __aw_iphlpapi_ConvertInterfaceIndexToLuid(UINT index, uint64_t *luid);
extern HANDLE aw_create_thread(THREADPROC proc, void *arg, size_t stack, DWORD flags, DWORD *tid);
extern DWORD WINAPI __aw_kernel32_WaitForSingleObject(HANDLE h, DWORD ms);
extern BOOL WINAPI __aw_kernel32_CloseHandle(HANDLE h);

/* ---- addresses ------------------------------------------------------------------------------ */
typedef struct {
    unsigned index, flags;
    int family;       /* Windows AF_INET / AF_INET6 */
    uint8_t sa[28];   /* SOCKADDR_INET: sockaddr_in or sockaddr_in6 with the Windows family */
    int prefix;
    uint32_t mask4, bcast4;
    char name[IF_NAMESIZE];
} ADDR;

static int prefix_len(const struct sockaddr *m)
{
    if (!m)
        return 0;
    const uint8_t *p = m->sa_family == AF_INET ? (const uint8_t *)&((const struct sockaddr_in *)m)->sin_addr
                                               : ((const struct sockaddr_in6 *)m)->sin6_addr.s6_addr;
    int n = m->sa_family == AF_INET ? 4 : 16, bits = 0;
    for (int i = 0; i < n; i++)
        bits += __builtin_popcount(p[i]);
    return bits;
}

/* The addresses of a family (W_AF_UNSPEC: both). Returns a malloc'ed array, *n entries. */
static ADDR *collect(int family, int *n)
{
    struct ifaddrs *ifa;
    *n = 0;
    if (getifaddrs(&ifa) != 0)
        return NULL;
    int cap = 0;
    for (struct ifaddrs *i = ifa; i; i = i->ifa_next)
        cap++;
    ADDR *v = calloc((size_t)(cap ? cap : 1), sizeof *v);
    if (!v) {
        freeifaddrs(ifa);
        return NULL;
    }
    for (struct ifaddrs *i = ifa; i; i = i->ifa_next) {
        if (!i->ifa_addr)
            continue;
        int af = i->ifa_addr->sa_family;
        int waf = af == AF_INET ? W_AF_INET : af == AF_INET6 ? W_AF_INET6 : 0;
        if (!waf || (family != W_AF_UNSPEC && family != waf))
            continue;
        ADDR *a = &v[(*n)++];
        a->index = if_nametoindex(i->ifa_name);
        a->flags = i->ifa_flags;
        a->family = waf;
        snprintf(a->name, sizeof a->name, "%s", i->ifa_name);
        memcpy(a->sa, i->ifa_addr, af == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6));
        *(uint16_t *)a->sa = (uint16_t)waf;
        a->prefix = prefix_len(i->ifa_netmask);
        if (af == AF_INET) {
            a->mask4 = i->ifa_netmask ? ((struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr : 0;
            a->bcast4 = (i->ifa_flags & IFF_BROADCAST) && i->ifa_broadaddr
                            ? ((struct sockaddr_in *)i->ifa_broadaddr)->sin_addr.s_addr
                            : 0;
        }
    }
    freeifaddrs(ifa);
    return v;
}

static uint32_t addr4(const ADDR *a) { return ((const struct sockaddr_in *)a->sa)->sin_addr.s_addr; }

static int link_local6(const ADDR *a)
{
    const uint8_t *p = a->sa + 8;
    return a->family == W_AF_INET6 && p[0] == 0xfe && (p[1] & 0xc0) == 0x80;
}

/* MIB_UNICASTIPADDRESS_ROW (80 bytes) */
static void fill_unicast(uint8_t *row, const ADDR *a)
{
    memset(row, 0, 80);
    memcpy(row, a->sa, a->family == W_AF_INET ? 16 : 28);
    uint64_t luid = 0;
    __aw_iphlpapi_ConvertInterfaceIndexToLuid(a->index, &luid);
    int loop = (a->flags & IFF_LOOPBACK) != 0, ll = link_local6(a);
    *(uint64_t *)(row + 32) = luid;
    *(uint32_t *)(row + 40) = a->index;
    *(uint32_t *)(row + 44) = loop || ll ? 2 : a->family == W_AF_INET ? 3 : 4; /* prefix origin */
    *(uint32_t *)(row + 48) = loop ? 2 : a->family == W_AF_INET ? 3 : 4;       /* suffix origin */
    *(uint32_t *)(row + 52) = 0xffffffffu;                                     /* valid lifetime */
    *(uint32_t *)(row + 56) = 0xffffffffu;                                     /* preferred lifetime */
    row[60] = (uint8_t)a->prefix;
    *(uint32_t *)(row + 64) = 4; /* IpDadStatePreferred */
    *(uint32_t *)(row + 68) = ll ? a->index : 0;
}

static int valid_family(int f) { return f == W_AF_UNSPEC || f == W_AF_INET || f == W_AF_INET6; }

API(iphlpapi, DWORD, GetUnicastIpAddressTable, (USHORT family, void **table))
{
    if (!table || !valid_family(family))
        return ERR_INVALID_PARAMETER;
    int n;
    ADDR *v = collect(family, &n);
    if (!v)
        return ERR_NOT_ENOUGH_MEMORY;
    uint8_t *t = calloc(1, 8 + (size_t)(n ? n : 1) * 80);
    if (!t) {
        free(v);
        return ERR_NOT_ENOUGH_MEMORY;
    }
    *(uint32_t *)t = (uint32_t)n;
    for (int i = 0; i < n; i++)
        fill_unicast(t + 8 + (size_t)i * 80, &v[i]);
    free(v);
    *table = t;
    return n ? 0 : ERR_NOT_FOUND;
}

/* Row in: Address, and InterfaceLuid or InterfaceIndex; out: the whole row. */
API(iphlpapi, DWORD, GetUnicastIpAddressEntry, (uint8_t *row))
{
    if (!row)
        return ERR_INVALID_PARAMETER;
    int family = *(uint16_t *)row;
    if (family != W_AF_INET && family != W_AF_INET6)
        return ERR_INVALID_PARAMETER;
    uint64_t luid = *(uint64_t *)(row + 32);
    uint32_t index = luid ? (uint32_t)((luid >> 24) & 0xffffff) : *(uint32_t *)(row + 40);
    int n;
    ADDR *v = collect(family, &n);
    if (!v)
        return ERR_NOT_ENOUGH_MEMORY;
    DWORD r = ERR_NOT_FOUND;
    for (int i = 0; i < n; i++) {
        int same = family == W_AF_INET ? !memcmp(v[i].sa + 4, row + 4, 4) : !memcmp(v[i].sa + 8, row + 8, 16);
        if (same && (!index || v[i].index == index)) {
            fill_unicast(row, &v[i]);
            r = 0;
            break;
        }
    }
    free(v);
    return r;
}

/* ---- change notifications ---------------------------------------------------------------------- */
typedef void(WINAPI *notify_cb)(void *ctx, void *row, int type);
typedef struct {
    notify_cb cb;
    void *ctx;
    HANDLE initial; /* thread delivering the initial notification, or NULL */
} NOTIFY;

static DWORD WINAPI initial_notification(void *p)
{
    NOTIFY *k = p;
    k->cb(k->ctx, NULL, 3); /* MibInitialNotification, no row */
    return 0;
}

static DWORD notify_register(USHORT family, void *cb, void *ctx, uint8_t initial, HANDLE *handle)
{
    if (!cb || !handle || !valid_family(family))
        return ERR_INVALID_PARAMETER;
    NOTIFY *k = calloc(1, sizeof *k);
    if (!k)
        return ERR_NOT_ENOUGH_MEMORY;
    k->cb = (notify_cb)cb;
    k->ctx = ctx;
    if (initial)
        k->initial = aw_create_thread(initial_notification, k, 0, 0, NULL);
    *handle = k;
    return 0;
}

API(iphlpapi, DWORD, NotifyUnicastIpAddressChange, (USHORT family, void *cb, void *ctx, uint8_t initial, HANDLE *h))
{
    return notify_register(family, cb, ctx, initial, h);
}

API(iphlpapi, DWORD, NotifyIpInterfaceChange, (USHORT family, void *cb, void *ctx, uint8_t initial, HANDLE *h))
{
    return notify_register(family, cb, ctx, initial, h);
}

API(iphlpapi, DWORD, NotifyRouteChange2, (USHORT family, void *cb, void *ctx, uint8_t initial, HANDLE *h))
{
    return notify_register(family, cb, ctx, initial, h);
}

/* Returns once no callback of the registration is running or will run. */
API(iphlpapi, DWORD, CancelMibChangeNotify2, (HANDLE h))
{
    NOTIFY *k = h;
    if (!k)
        return ERR_INVALID_PARAMETER;
    if (k->initial) {
        __aw_kernel32_WaitForSingleObject(k->initial, 0xffffffffu);
        __aw_kernel32_CloseHandle(k->initial);
    }
    free(k);
    return 0;
}

/* ---- interfaces ------------------------------------------------------------------------------------ */
static int sysread(const char *ifname, const char *file, char *out, size_t cap)
{
    char path[256];
    snprintf(path, sizeof path, "/sys/class/net/%s/%s", ifname, file);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    size_t n = fread(out, 1, cap - 1, f);
    fclose(f);
    while (n && (out[n - 1] == '\n' || out[n - 1] == ' '))
        n--;
    out[n] = 0;
    return 1;
}

static uint64_t sysu64(const char *ifname, const char *file, uint64_t dflt)
{
    char b[64];
    if (!sysread(ifname, file, b, sizeof b))
        return dflt;
    char *e;
    long long v = strtoll(b, &e, 0);
    return e == b || v < 0 ? dflt : (uint64_t)v;
}

static int mac_of(const char *ifname, uint8_t mac[6])
{
    char b[64];
    unsigned m[6];
    if (!sysread(ifname, "address", b, sizeof b) ||
        sscanf(b, "%x:%x:%x:%x:%x:%x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6)
        return 0;
    for (int i = 0; i < 6; i++)
        mac[i] = (uint8_t)m[i];
    return 1;
}

static uint32_t iftype_of(const char *ifname)
{
    char b[16];
    if (sysu64(ifname, "type", 1) == 772)
        return 24; /* IF_TYPE_SOFTWARE_LOOPBACK */
    if (sysread(ifname, "wireless/status", b, sizeof b) || sysread(ifname, "phy80211/name", b, sizeof b))
        return 71; /* IF_TYPE_IEEE80211 */
    return 6;      /* IF_TYPE_ETHERNET_CSMACD */
}

static int if_up(const char *ifname)
{
    char b[32];
    if (!sysread(ifname, "operstate", b, sizeof b))
        return 1;
    return strcmp(b, "down") && strcmp(b, "lowerlayerdown") && strcmp(b, "notpresent");
}

/* the adapter name Windows gives an interface: its GUID (as GetIfTable2 reports it) */
static void guid_name(char *out, size_t cap, unsigned index)
{
    snprintf(out, cap, "{41574E49-0000-0000-0000-%012X}", index);
}

/* ---- IPv4 routes (/proc/net/route: values are the raw network-order words) ------------------------ */
typedef struct {
    char ifname[IF_NAMESIZE];
    uint32_t dest, gw, mask, metric;
} ROUTE;

/* the best route to dest (network order); 0 if none */
static int best_route(uint32_t dest, ROUTE *out)
{
    FILE *f = fopen("/proc/net/route", "r");
    if (!f)
        return 0;
    char line[256];
    int found = 0, best_bits = -1;
    uint32_t best_metric = 0;
    if (!fgets(line, sizeof line, f)) { /* header */
        fclose(f);
        return 0;
    }
    while (fgets(line, sizeof line, f)) {
        ROUTE r;
        unsigned flags, refcnt, use;
        if (sscanf(line, "%15s %x %x %x %u %u %u %x", r.ifname, &r.dest, &r.gw, &flags, &refcnt, &use, &r.metric,
                   &r.mask) != 8 ||
            !(flags & 1)) /* RTF_UP */
            continue;
        if ((dest & r.mask) != r.dest)
            continue;
        int bits = __builtin_popcount(r.mask);
        if (bits > best_bits || (bits == best_bits && r.metric < best_metric)) {
            *out = r;
            best_bits = bits;
            best_metric = r.metric;
            found = 1;
        }
    }
    fclose(f);
    return found;
}

/* gateway of the default route through an interface (network order), 0 if none */
static uint32_t gateway_of(const char *ifname)
{
    ROUTE r;
    FILE *f = fopen("/proc/net/route", "r");
    if (!f)
        return 0;
    char line[256];
    uint32_t gw = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned flags, refcnt, use;
        if (sscanf(line, "%15s %x %x %x %u %u %u %x", r.ifname, &r.dest, &r.gw, &flags, &refcnt, &use, &r.metric,
                   &r.mask) == 8 &&
            !strcmp(r.ifname, ifname) && r.dest == 0 && r.mask == 0 && (flags & 2)) { /* RTF_GATEWAY */
            gw = r.gw;
            break;
        }
    }
    fclose(f);
    return gw;
}

/* MIB_IPFORWARDROW: 14 DWORDs */
API(iphlpapi, DWORD, GetBestRoute, (DWORD dest, DWORD src, DWORD *row))
{
    (void)src;
    if (!row)
        return ERR_INVALID_PARAMETER;
    memset(row, 0, 56);
    for (int i = 9; i < 14; i++)
        row[i] = 0xffffffffu; /* Metric2..5 unused */
    if ((ntohl(dest) >> 24) == 127) { /* loopback: the local table, not in /proc/net/route */
        row[0] = htonl(0x7f000000u);
        row[1] = htonl(0xff000000u);
        row[3] = htonl(0x7f000001u);
        row[4] = if_nametoindex("lo");
        row[5] = 3; /* MIB_IPROUTE_TYPE_DIRECT */
        row[6] = 2; /* MIB_IPPROTO_LOCAL */
        row[9] = 0;
        row[8] = 0;
        return row[4] ? 0 : ERR_CAN_NOT_COMPLETE;
    }
    ROUTE r;
    if (!best_route(dest, &r))
        return ERR_CAN_NOT_COMPLETE;
    row[0] = r.dest;
    row[1] = r.mask;
    row[3] = r.gw;
    row[4] = if_nametoindex(r.ifname);
    if (!r.gw) { /* on-link: the next hop is the local address of the interface */
        int n;
        ADDR *v = collect(W_AF_INET, &n);
        for (int i = 0; v && i < n; i++)
            if (v[i].index == row[4]) {
                row[3] = addr4(&v[i]);
                break;
            }
        free(v);
    }
    row[5] = r.gw ? 4 : 3; /* MIB_IPROUTE_TYPE_INDIRECT / DIRECT */
    row[6] = 3;            /* MIB_IPPROTO_NETMGMT */
    row[9] = r.metric;
    return 0;
}

API(iphlpapi, DWORD, GetBestInterface, (DWORD dest, DWORD *index))
{
    if (!index)
        return ERR_INVALID_PARAMETER;
    DWORD row[14];
    DWORD r = __aw_iphlpapi_GetBestRoute(dest, 0, row);
    if (!r)
        *index = row[4];
    return r;
}

/* ---- IP_ADAPTER_INFO (704 bytes): IPv4 adapters, loopback excluded ---------------------------------- */
#define AI_SIZE 704

static void addr_string(uint8_t *ias, uint32_t ip, uint32_t mask)
{
    struct in_addr a = {ip}, m = {mask};
    snprintf((char *)ias + 8, 16, "%s", inet_ntoa(a));
    snprintf((char *)ias + 24, 16, "%s", inet_ntoa(m));
}

API(iphlpapi, DWORD, GetAdaptersInfo, (uint8_t *info, ULONG *size))
{
    if (!size)
        return ERR_INVALID_PARAMETER;
    if (AW_X86) /* IP_ADAPTER_INFO is written in the x64 layout; x86 has none yet: no adapters */
        return 232; /* ERROR_NO_DATA */
    int n;
    ADDR *v = collect(W_AF_INET, &n);
    if (!v)
        return ERR_NOT_ENOUGH_MEMORY;
    /* one adapter per interface: its first IPv4 address */
    int count = 0;
    for (int i = 0; i < n; i++) {
        int dup = 0;
        for (int j = 0; j < i; j++)
            dup |= v[j].index == v[i].index;
        if ((v[i].flags & IFF_LOOPBACK) || dup)
            v[i].index = 0;
        else
            count++;
    }
    if (!count) {
        free(v);
        return ERR_NO_DATA;
    }
    ULONG need = (ULONG)count * AI_SIZE;
    if (!info || *size < need) {
        *size = need;
        free(v);
        return ERR_BUFFER_OVERFLOW;
    }
    memset(info, 0, need);
    uint8_t *p = info, *prev = NULL;
    for (int i = 0; i < n; i++) {
        const ADDR *a = &v[i];
        if (!a->index)
            continue;
        if (prev)
            *(uint8_t **)prev = p;
        *(uint32_t *)(p + 8) = a->index; /* ComboIndex */
        guid_name((char *)p + 12, 260, a->index);
        snprintf((char *)p + 272, 132, "%s", a->name);
        uint8_t mac[6];
        if (mac_of(a->name, mac)) {
            *(uint32_t *)(p + 404) = 6;
            memcpy(p + 408, mac, 6);
        }
        *(uint32_t *)(p + 416) = a->index;
        *(uint32_t *)(p + 420) = iftype_of(a->name);
        *(uint32_t *)(p + 424) = 1; /* DhcpEnabled */
        addr_string(p + 440, addr4(a), a->mask4);
        addr_string(p + 488, gateway_of(a->name), 0);
        addr_string(p + 536, 0, 0);
        addr_string(p + 592, 0, 0);
        addr_string(p + 640, 0, 0);
        prev = p;
        p += AI_SIZE;
    }
    free(v);
    return 0;
}

/* ---- MIB_IPADDRTABLE: DWORD dwNumEntries, then MIB_IPADDRROW (24 bytes) from offset 4 -------------- */
static int cmp_row(const void *a, const void *b)
{
    uint32_t x = ntohl(*(const uint32_t *)a), y = ntohl(*(const uint32_t *)b);
    return x < y ? -1 : x > y;
}

API(iphlpapi, DWORD, GetIpAddrTable, (uint8_t *table, ULONG *size, BOOL order))
{
    if (!size)
        return ERR_INVALID_PARAMETER;
    int n;
    ADDR *v = collect(W_AF_INET, &n);
    if (!v)
        return ERR_NOT_ENOUGH_MEMORY;
    ULONG need = 4 + (ULONG)n * 24;
    if (!table || *size < need) {
        *size = need;
        free(v);
        return ERR_INSUFFICIENT_BUFFER;
    }
    memset(table, 0, need);
    *(uint32_t *)table = (uint32_t)n;
    for (int i = 0; i < n; i++) {
        uint8_t *r = table + 4 + i * 24;
        *(uint32_t *)(r + 0) = addr4(&v[i]);
        *(uint32_t *)(r + 4) = v[i].index;
        *(uint32_t *)(r + 8) = v[i].mask4;
        *(uint32_t *)(r + 12) = 1;     /* dwBCastAddr: the broadcast bit */
        *(uint32_t *)(r + 16) = 65535; /* dwReasmSize */
        *(uint16_t *)(r + 22) = 1;     /* MIB_IPADDR_PRIMARY */
    }
    if (order && n > 1)
        qsort(table + 4, (size_t)n, 24, cmp_row);
    free(v);
    return 0;
}

/* ---- MIB_IFROW (860 bytes), selected by dwIndex ------------------------------------------------------ */
API(iphlpapi, DWORD, GetIfEntry, (uint8_t *row))
{
    if (!row)
        return ERR_INVALID_PARAMETER;
    uint32_t index = *(uint32_t *)(row + 512);
    char name[IF_NAMESIZE];
    if (!index || !if_indextoname(index, name))
        return ERR_INVALID_DATA;
    memset(row, 0, 860);
    char guid[64], dev[96];
    guid_name(guid, sizeof guid, index);
    snprintf(dev, sizeof dev, "\\DEVICE\\TCPIP_%s", guid);
    int k = aw_u2w_buf(dev, -1, (WCHAR *)row, 256);
    ((WCHAR *)row)[k < 0 ? 0 : k] = 0;
    uint32_t type = iftype_of(name);
    int up = if_up(name);
    *(uint32_t *)(row + 512) = index;
    *(uint32_t *)(row + 516) = type;
    *(uint32_t *)(row + 520) = (uint32_t)sysu64(name, "mtu", 1500);
    uint64_t mbit = sysu64(name, "speed", 0);
    uint64_t bps = mbit > 0 && mbit < 1000000 ? mbit * 1000000ull : type == 24 ? 1000000000ull : 0;
    *(uint32_t *)(row + 524) = bps > 0xffffffffull ? 0xffffffffu : (uint32_t)bps;
    uint8_t mac[6];
    if (type != 24 && mac_of(name, mac)) {
        *(uint32_t *)(row + 528) = 6;
        memcpy(row + 532, mac, 6);
    }
    *(uint32_t *)(row + 540) = (sysu64(name, "flags", 1) & 1) ? 1 : 2; /* admin up / down */
    *(uint32_t *)(row + 544) = up ? 5 : 2; /* MIB_IF_OPER_STATUS_OPERATIONAL / DISCONNECTED */
    *(uint32_t *)(row + 552) = (uint32_t)sysu64(name, "statistics/rx_bytes", 0);
    *(uint32_t *)(row + 556) = (uint32_t)sysu64(name, "statistics/rx_packets", 0);
    *(uint32_t *)(row + 564) = (uint32_t)sysu64(name, "statistics/rx_dropped", 0);
    *(uint32_t *)(row + 568) = (uint32_t)sysu64(name, "statistics/rx_errors", 0);
    *(uint32_t *)(row + 576) = (uint32_t)sysu64(name, "statistics/tx_bytes", 0);
    *(uint32_t *)(row + 580) = (uint32_t)sysu64(name, "statistics/tx_packets", 0);
    *(uint32_t *)(row + 588) = (uint32_t)sysu64(name, "statistics/tx_dropped", 0);
    *(uint32_t *)(row + 592) = (uint32_t)sysu64(name, "statistics/tx_errors", 0);
    size_t dl = strlen(name);
    *(uint32_t *)(row + 600) = (uint32_t)dl + 1;
    memcpy(row + 604, name, dl + 1);
    return 0;
}
