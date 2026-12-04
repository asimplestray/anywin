/* Steam client bridge probe, used by tests/steam_api.sh. Built with MinGW.
 *
 * It plays the game: it imports a steam_api64.dll (tests/steam_api_fake.c, which finds and loads
 * the client like Valve's DLL) and calls the interfaces the client returns through their MSVC
 * vtables, by slot number, the way code compiled by MSVC against the Steamworks SDK does:
 *   - `this` in rcx, a returned struct (CSteamID) through a hidden pointer after `this`;
 *   - overloads in reverse declaration order: GetStat(float *) is slot 0, GetStat(int32 *) slot 1;
 *   - float arguments in the register of their position (SetStat's float is in xmm2);
 *   - callback structs packed to 8 bytes (LobbyCreated_t is 16 bytes, the lobby at offset 8).
 * The native side (tests/steamclient_fake.cpp) has the GCC layout and the Linux packing.
 *
 * Usage: steam_api_probe steam        the client must load and every check must pass
 *        steam_api_probe nosteam      the client must not load (no --steam, or Steam not running)
 */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

__declspec(dllimport) int SteamFake_Init(char *why, int len);
__declspec(dllimport) void *SteamFake_Proc(const char *name);

#define FAKE_APPID 424242u
#define FAKE_STEAMID 76561190000000001ull
#define FAKE_CALL 0xC0FFEEull
#define FAKE_LOBBY 0x0186000000001234ull

static int failures;
#define CHECK(c, ...)                                                                              \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            printf("FAIL: " __VA_ARGS__);                                                          \
            printf("\n");                                                                          \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

/* method `slot` of an interface */
#define M(obj, slot) ((*(void ***)(obj))[slot])

typedef struct {
    int32_t user;
    int32_t id;
    uint8_t *param;
    int32_t size;
} CallbackMsg_t; /* 24 bytes: packed to 8 */

typedef struct {
    int32_t result;
    uint64_t lobby;
} LobbyCreated_t; /* 16 bytes: the lobby at offset 8 */

typedef struct {
    uint64_t call;
    int32_t id;
    uint32_t size;
} SteamAPICallCompleted_t;

static int hook_severity = -1;
static char hook_text[64];
static void warning_hook(int severity, const char *text)
{
    hook_severity = severity;
    snprintf(hook_text, sizeof hook_text, "%s", text ? text : "(null)");
}

static void *get_iface(void *client, int slot, int user, int pipe, const char *version)
{
    void *r = ((void *(*)(void *, int, int, const char *))M(client, slot))(client, user, pipe, version);
    CHECK(r != NULL, "%s: not returned", version);
    return r;
}

static int run_steam(void)
{
    void *(*create)(const char *, int *) = (void *(*)(const char *, int *))SteamFake_Proc("CreateInterface");
    BOOL (*bget)(int, CallbackMsg_t *, int *) = (BOOL (*)(int, CallbackMsg_t *, int *))SteamFake_Proc("Steam_BGetCallback");
    BOOL (*bfree)(int) = (BOOL (*)(int))SteamFake_Proc("Steam_FreeLastCallback");
    BOOL (*callres)(int, uint64_t, void *, int, int, BOOL *) =
        (BOOL (*)(int, uint64_t, void *, int, int, BOOL *))SteamFake_Proc("Steam_GetAPICallResult");
    if (!create || !bget || !bfree || !callres) {
        printf("FAIL: steamclient64 exports missing\n");
        return 1;
    }
    void *client = create("SteamClient023", NULL);
    if (!client) {
        printf("FAIL: CreateInterface(SteamClient023)\n");
        return 1;
    }
    int pipe = ((int (*)(void *))M(client, 0))(client);
    int user = ((int (*)(void *, int))M(client, 2))(client, pipe);
    CHECK(pipe == 7 && user == 9, "pipe %d user %d", pipe, user);

    void *suser = get_iface(client, 5, user, pipe, "SteamUser023");
    void *sfriends = get_iface(client, 8, user, pipe, "SteamFriends018");
    void *sutils = ((void *(*)(void *, int, const char *))M(client, 9))(client, pipe, "SteamUtils011");
    CHECK(sutils != NULL, "SteamUtils011: not returned");
    void *smm = get_iface(client, 10, user, pipe, "SteamMatchMaking009");
    void *sstats = get_iface(client, 13, user, pipe, "STEAMUSERSTATS_INTERFACE_VERSION013");
    void *sapps = get_iface(client, 15, user, pipe, "STEAMAPPS_INTERFACE_VERSION009");
    if (failures)
        return 1;

    /* struct returns through the hidden pointer */
    uint64_t id = 0;
    void *r = ((void *(*)(void *, uint64_t *))M(suser, 2))(suser, &id);
    CHECK(id == FAKE_STEAMID && r == &id, "GetSteamID %llu", (unsigned long long)id);
    id = 0;
    ((void *(*)(void *, uint64_t *, int, int))M(sfriends, 3))(sfriends, &id, 2, 4);
    CHECK(id == FAKE_STEAMID + 102, "GetFriendByIndex %llu", (unsigned long long)id);
    CHECK(((int (*)(void *, int))M(sfriends, 2))(sfriends, 4) == 3, "GetFriendCount");
    const char *persona = ((const char *(*)(void *))M(sfriends, 0))(sfriends);
    CHECK(persona && !strcmp(persona, "fake-persona"), "GetPersonaName");
    CHECK(((BOOL (*)(void *))M(suser, 1))(suser) & 0xff, "BLoggedOn");

    /* CGameID by value */
    ((void (*)(void *, uint64_t, int, const char *))M(suser, 5))(suser, 0x0102030405060708ull, 7, "extra");

    /* overloads in MSVC order, floats by position */
    float f = 0;
    int32_t i32 = 0;
    CHECK(((BOOL (*)(void *, const char *, float *))M(sstats, 0))(sstats, "floats", &f) & 0xff, "GetStat(float)");
    CHECK(f == 2.5f, "GetStat(float) value %f", f);
    CHECK(((BOOL (*)(void *, const char *, int32_t *))M(sstats, 1))(sstats, "ints", &i32) & 0xff, "GetStat(int32)");
    CHECK(i32 == 7, "GetStat(int32) value %d", (int)i32);
    CHECK(((BOOL (*)(void *, const char *, float))M(sstats, 2))(sstats, "floats", 4.25f) & 0xff, "SetStat(float)");
    CHECK(((BOOL (*)(void *, const char *, int32_t))M(sstats, 3))(sstats, "ints", 11) & 0xff, "SetStat(int32)");
    CHECK(((BOOL (*)(void *, const char *, float, double))M(sstats, 4))(sstats, "rate", 1.5f, 3.0) & 0xff,
          "UpdateAvgRateStat");

    /* function pointers the client calls back */
    ((void (*)(void *, void (*)(int, const char *)))M(client, 21))(client, warning_hook);
    CHECK(hook_severity == 1 && !strcmp(hook_text, "fake warning"), "warning hook: %d '%s'", hook_severity,
          hook_text);

    /* RunFrame moved between interface versions: slot 19 in SteamClient023, 20 in SteamClient020 */
    ((void (*)(void *))M(client, 19))(client);
    ((void (*)(void *))M(client, 19))(client);
    unsigned frames = ((unsigned (*)(void *))M(client, 20))(client);
    CHECK(frames == 2, "SteamClient023 RunFrame count %u", frames);
    void *client020 = create("SteamClient020", NULL);
    CHECK(client020 != NULL, "CreateInterface(SteamClient020)");
    if (client020) {
        ((void (*)(void *))M(client020, 20))(client020);
        frames = ((unsigned (*)(void *))M(client020, 21))(client020);
        CHECK(frames == 1001, "SteamClient020 RunFrame count %u", frames);
    }

    /* paths: the game sees Windows paths */
    char path[260] = "";
    unsigned n = ((unsigned (*)(void *, unsigned, char *, unsigned))M(sapps, 18))(sapps, FAKE_APPID, path, sizeof path);
    CHECK(!strcmp(path, "Z:\\opt\\fake-steam\\common\\Fake Game"), "GetAppInstallDir '%s'", path);
    CHECK(n == strlen(path) + 1, "GetAppInstallDir length %u for '%s'", n, path);
    path[0] = 0;
    CHECK(((BOOL (*)(void *, char *, int))M(suser, 6))(suser, path, sizeof path) & 0xff, "GetUserDataFolder");
    CHECK(!strcmp(path, "Z:\\opt\\fake-steam\\userdata\\42\\424242\\local"), "GetUserDataFolder '%s'", path);

    CHECK(((unsigned (*)(void *))M(sutils, 8))(sutils) == FAKE_APPID, "GetAppID");

    /* a call result and its callbacks, in the Windows layout */
    uint64_t call = ((uint64_t (*)(void *, int, int))M(smm, 13))(smm, 2, 4);
    CHECK(call == FAKE_CALL, "CreateLobby %llx", (unsigned long long)call);
    CallbackMsg_t msg;
    int unused;
    CHECK(bget(pipe, &msg, &unused) & 0xff, "no LobbyCreated_t callback");
    CHECK(msg.id == 513 && msg.size == (int)sizeof(LobbyCreated_t), "callback %d size %d", (int)msg.id, (int)msg.size);
    if (msg.id == 513 && msg.param) {
        LobbyCreated_t *l = (LobbyCreated_t *)msg.param;
        CHECK(l->result == 1 && l->lobby == FAKE_LOBBY, "LobbyCreated_t %d %llx", (int)l->result,
              (unsigned long long)l->lobby);
    }
    bfree(pipe);
    CHECK(bget(pipe, &msg, &unused) & 0xff, "no SteamAPICallCompleted_t callback");
    CHECK(msg.id == 703 && msg.size == (int)sizeof(SteamAPICallCompleted_t), "callback %d size %d", (int)msg.id,
          (int)msg.size);
    if (msg.id == 703 && msg.param) {
        SteamAPICallCompleted_t *c = (SteamAPICallCompleted_t *)msg.param;
        CHECK(c->call == FAKE_CALL && c->id == 513 && c->size == sizeof(LobbyCreated_t),
              "SteamAPICallCompleted_t %llx %d size %u (the game's layout is %u)", (unsigned long long)c->call,
              (int)c->id, (unsigned)c->size, (unsigned)sizeof(LobbyCreated_t));
    }
    LobbyCreated_t res;
    BOOL failed = TRUE;
    memset(&res, 0xcc, sizeof res);
    CHECK(callres(pipe, FAKE_CALL, &res, sizeof res, 513, &failed) & 0xff, "Steam_GetAPICallResult");
    CHECK(res.result == 1 && res.lobby == FAKE_LOBBY && !(failed & 0xff), "Steam_GetAPICallResult %d %llx",
          (int)res.result, (unsigned long long)res.lobby);
    bfree(pipe);
    CHECK(!(bget(pipe, &msg, &unused) & 0xff), "unexpected callback %d", (int)msg.id);

    memset(&res, 0xcc, sizeof res);
    failed = TRUE;
    CHECK(((BOOL (*)(void *, uint64_t, void *, int, int, BOOL *))M(sutils, 12))(sutils, FAKE_CALL, &res, sizeof res,
                                                                               513, &failed) & 0xff,
          "ISteamUtils::GetAPICallResult");
    CHECK(res.result == 1 && res.lobby == FAKE_LOBBY && !(failed & 0xff), "ISteamUtils::GetAPICallResult %d %llx",
          (int)res.result, (unsigned long long)res.lobby);

    if (failures)
        return 1;
    printf("steam ok\n");
    return 0;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "steam";
    char why[512];
    int ok = SteamFake_Init(why, sizeof why);
    printf("steam_api64: %s (%s)\n", ok ? "client loaded" : "no client", why);
    fflush(stdout);
    if (!strcmp(mode, "nosteam")) {
        if (ok) {
            printf("FAIL: the Steam client loaded\n");
            return 1;
        }
        printf("nosteam ok\n");
        return 0;
    }
    if (!ok)
        return 1;
    int rc = run_steam();
    fflush(stdout);
    return rc;
}
