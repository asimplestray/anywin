// A stand-in for the native Linux Steam client (steamclient.so), used by tests/steam_api.sh.
//
// The interfaces are real C++ classes built with g++, so their vtables have the GCC layout of the
// Steamworks SDK: virtual methods in declaration order, overloads included. The Windows side
// (tests/steam_api_probe.c) calls the MSVC layout, which differs for overloads (GetStat, SetStat)
// and returns structs differently (CSteamID), and the callbacks here use the Linux packing
// (4 bytes) where Windows uses 8. Methods the test does not use are fillers that fail the test
// when called, so a call that lands in the wrong slot is caught. Every method checks that it was
// called on the native object, not on the bridge's shim.
//
// Build: g++ -shared -fPIC -o steamclient.so tests/steamclient_fake.cpp
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

#define FAKE_APPID 424242u
#define FAKE_STEAMID 76561190000000001ull
#define FAKE_PIPE 7
#define FAKE_USER 9
#define FAKE_CALL 0xC0FFEEull
#define FAKE_LOBBY 0x0186000000001234ull
#define LOBBY_CREATED 513
#define CALL_COMPLETED 703

static void check(bool ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "fake steamclient: FAIL: %s\n", what);
        _exit(1);
    }
}

#define PAD(n)                                                                                     \
    virtual void pad##n()                                                                          \
    {                                                                                              \
        check(false, "a filler method was called: wrong vtable slot");                             \
    }

struct Native {
    unsigned magic = 0x5eed5eed;
    void me() const { check(magic == 0x5eed5eed, "called with a `this` that is not the native object"); }
};

struct CSteamID { // trivially copyable: returned in rax by GCC
    uint64_t v;
};
struct CGameID { // a user-declared copy constructor: GCC passes it by invisible reference
    uint64_t v;
    CGameID(const CGameID &o) : v(o.v) {}
};

#pragma pack(push, 4) // VALVE_CALLBACK_PACK_SMALL
struct LobbyCreated_t {
    int32_t result;
    uint64_t lobby;
};
struct SteamAPICallCompleted_t {
    uint64_t call;
    int32_t id;
    uint32_t size;
};
struct CallbackMsg_t {
    int32_t user;
    int32_t id;
    uint8_t *param;
    int32_t size;
};
#pragma pack(pop)
static_assert(sizeof(LobbyCreated_t) == 12, "Linux packing");

// ---- callbacks
static struct {
    int id;
    int size;
    uint8_t data[64];
} queue[8];
static int queued;

static void post(int id, const void *data, int size)
{
    check(queued < 8, "callback queue full");
    queue[queued].id = id;
    queue[queued].size = size;
    memcpy(queue[queued].data, data, size);
    queued++;
}

static void fill_lobby_created(void *buf)
{
    LobbyCreated_t l = {1 /* k_EResultOK */, FAKE_LOBBY};
    memcpy(buf, &l, sizeof l);
}

static bool call_result(uint64_t call, void *buf, int len, int id, bool *failed)
{
    check(call == FAKE_CALL, "call result: unknown call");
    check(id == LOBBY_CREATED, "call result: wrong callback id");
    check(len == (int)sizeof(LobbyCreated_t), "call result: the buffer is not in the Linux layout (12 bytes)");
    fill_lobby_created(buf);
    if (failed)
        *failed = false;
    return true;
}

// ---- ISteamUser (SteamUser023)
struct User : Native {
    virtual int GetHSteamUser() { me(); return FAKE_USER; }
    virtual bool BLoggedOn() { me(); return true; }
    virtual CSteamID GetSteamID() { me(); return CSteamID{FAKE_STEAMID}; }
    PAD(3) PAD(4)
    virtual void TrackAppUsageEvent(CGameID game, int event, const char *extra)
    {
        me();
        check(game.v == 0x0102030405060708ull, "TrackAppUsageEvent: CGameID");
        check(event == 7, "TrackAppUsageEvent: event");
        check(extra && !strcmp(extra, "extra"), "TrackAppUsageEvent: string");
    }
    virtual bool GetUserDataFolder(char *buf, int len)
    {
        me();
        snprintf(buf, len, "/opt/fake-steam/userdata/42/%u/local", FAKE_APPID);
        return true;
    }
} user;

// ---- ISteamFriends (SteamFriends018)
struct Friends : Native {
    virtual const char *GetPersonaName() { me(); return "fake-persona"; }
    PAD(1)
    virtual int GetFriendCount(int flags) { me(); return flags == 4 ? 3 : -1; }
    virtual CSteamID GetFriendByIndex(int i, int flags)
    {
        me();
        check(flags == 4, "GetFriendByIndex: flags");
        return CSteamID{FAKE_STEAMID + 100 + (uint64_t)i};
    }
} friends;

// ---- ISteamUserStats (STEAMUSERSTATS_INTERFACE_VERSION013): declaration order, as GCC lays it out
struct UserStats : Native {
    virtual bool GetStat(const char *name, int32_t *v) { me(); *v = 7; return !strcmp(name, "ints"); }
    virtual bool GetStat(const char *name, float *v) { me(); *v = 2.5f; return !strcmp(name, "floats"); }
    virtual bool SetStat(const char *name, int32_t v)
    {
        me();
        check(!strcmp(name, "ints") && v == 11, "SetStat(int32)");
        return true;
    }
    virtual bool SetStat(const char *name, float v)
    {
        me();
        check(!strcmp(name, "floats") && v == 4.25f, "SetStat(float)");
        return true;
    }
    virtual bool UpdateAvgRateStat(const char *name, float count, double length)
    {
        me();
        check(!strcmp(name, "rate") && count == 1.5f && length == 3.0, "UpdateAvgRateStat");
        return true;
    }
} stats;

// ---- ISteamMatchmaking (SteamMatchMaking009)
struct Matchmaking : Native {
    PAD(0) PAD(1) PAD(2) PAD(3) PAD(4) PAD(5) PAD(6) PAD(7) PAD(8) PAD(9) PAD(10) PAD(11) PAD(12)
    virtual uint64_t CreateLobby(int type, int max)
    {
        me();
        check(type == 2 && max == 4, "CreateLobby arguments");
        LobbyCreated_t l;
        fill_lobby_created(&l);
        post(LOBBY_CREATED, &l, sizeof l);
        SteamAPICallCompleted_t c = {FAKE_CALL, LOBBY_CREATED, (uint32_t)sizeof(LobbyCreated_t)};
        post(CALL_COMPLETED, &c, sizeof c);
        return FAKE_CALL;
    }
} matchmaking;

typedef void (*WarningHook)(int, const char *);

// ---- ISteamUtils (SteamUtils011)
struct Utils : Native {
    PAD(0) PAD(1) PAD(2) PAD(3) PAD(4) PAD(5) PAD(6) PAD(7)
    virtual uint32_t GetAppID() { me(); return FAKE_APPID; }
    PAD(9) PAD(10) PAD(11)
    virtual bool GetAPICallResult(uint64_t call, void *buf, int len, int id, bool *failed)
    {
        me();
        return call_result(call, buf, len, id, failed);
    }
} utils;

// ---- ISteamApps (STEAMAPPS_INTERFACE_VERSION009)
struct Apps : Native {
    PAD(0) PAD(1) PAD(2) PAD(3) PAD(4) PAD(5) PAD(6) PAD(7) PAD(8) PAD(9) PAD(10) PAD(11) PAD(12)
    PAD(13) PAD(14) PAD(15) PAD(16) PAD(17)
    virtual uint32_t GetAppInstallDir(uint32_t app, char *buf, uint32_t len)
    {
        me();
        check(app == FAKE_APPID, "GetAppInstallDir: app id");
        int n = snprintf(buf, len, "/opt/fake-steam/common/Fake Game");
        return (uint32_t)n + 1;
    }
} apps;

// ---- ISteamClient: slots 0-18 are the same in SteamClient020 and SteamClient023
struct ClientBase : Native {
    unsigned frames = 0;
    virtual int CreateSteamPipe() { me(); return FAKE_PIPE; }
    virtual bool BReleaseSteamPipe(int pipe) { me(); return pipe == FAKE_PIPE; }
    virtual int ConnectToGlobalUser(int pipe) { me(); check(pipe == FAKE_PIPE, "ConnectToGlobalUser"); return FAKE_USER; }
    PAD(3)
    virtual void ReleaseUser(int, int) { me(); }
    virtual void *GetISteamUser(int u, int p, const char *v) { return iface(u, p, v, "SteamUser023", &user); }
    PAD(6) PAD(7)
    virtual void *GetISteamFriends(int u, int p, const char *v) { return iface(u, p, v, "SteamFriends018", &friends); }
    virtual void *GetISteamUtils(int p, const char *v) { return iface(FAKE_USER, p, v, "SteamUtils011", &utils); }
    virtual void *GetISteamMatchmaking(int u, int p, const char *v) { return iface(u, p, v, "SteamMatchMaking009", &matchmaking); }
    PAD(11) PAD(12)
    virtual void *GetISteamUserStats(int u, int p, const char *v)
    {
        return iface(u, p, v, "STEAMUSERSTATS_INTERFACE_VERSION013", &stats);
    }
    PAD(14)
    virtual void *GetISteamApps(int u, int p, const char *v) { return iface(u, p, v, "STEAMAPPS_INTERFACE_VERSION009", &apps); }
    PAD(16) PAD(17) PAD(18)

    void *iface(int u, int p, const char *v, const char *want, void *obj)
    {
        me();
        check(u == FAKE_USER && p == FAKE_PIPE, "GetISteam*: user or pipe");
        return v && !strcmp(v, want) ? obj : nullptr;
    }
};

struct Client023 : ClientBase {
    virtual void RunFrame() { me(); frames++; }                         // 19
    virtual uint32_t GetIPCCallCount() { me(); return frames; }         // 20
    virtual void SetWarningMessageHook(WarningHook hook) { me(); hook(1, "fake warning"); } // 21
} client023;

struct Client020 : ClientBase {
    PAD(19) // GetISteamGameSearch
    virtual void RunFrame() { me(); frames++; }                         // 20
    virtual uint32_t GetIPCCallCount() { me(); return frames + 1000; }  // 21
} client020;

extern "C" {
__attribute__((visibility("default"))) void *CreateInterface(const char *name, int *rc)
{
    void *r = nullptr;
    if (!strcmp(name, "SteamClient023"))
        r = &client023;
    else if (!strcmp(name, "SteamClient020"))
        r = &client020;
    if (rc)
        *rc = r ? 0 : 1;
    return r;
}

__attribute__((visibility("default"))) bool Steam_BGetCallback(int pipe, CallbackMsg_t *msg, int32_t *call)
{
    (void)call;
    check(pipe == FAKE_PIPE, "Steam_BGetCallback: pipe");
    if (!queued)
        return false;
    msg->user = FAKE_USER;
    msg->id = queue[0].id;
    msg->param = queue[0].data;
    msg->size = queue[0].size;
    return true;
}

__attribute__((visibility("default"))) bool Steam_FreeLastCallback(int pipe)
{
    check(pipe == FAKE_PIPE && queued > 0, "Steam_FreeLastCallback");
    memmove(&queue[0], &queue[1], sizeof queue[0] * (size_t)(--queued));
    return true;
}

__attribute__((visibility("default"))) bool Steam_GetAPICallResult(int pipe, uint64_t call, void *buf, int len,
                                                                   int id, bool *failed)
{
    check(pipe == FAKE_PIPE, "Steam_GetAPICallResult: pipe");
    return call_result(call, buf, len, id, failed);
}

__attribute__((visibility("default"))) void Steam_ReleaseThreadLocalMemory(int) {}
__attribute__((visibility("default"))) bool Steam_IsKnownInterface(const char *v)
{
    return !strcmp(v, "SteamClient023") || !strcmp(v, "SteamClient020");
}
__attribute__((visibility("default"))) void Steam_NotifyMissingInterface(int, const char *) {}
}
