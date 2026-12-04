/* Probe for the Win32 DLL areas closed for Geometry Dash: advapi32 provider parameters and security
 * descriptors, crypt32 stores/string decoding, dbghelp symbol lookup, GDI font resources, iphlpapi
 * LUID conversion, setupapi device queries, shell drag point, user32 display configuration /
 * SendInput / power notifications, winmm wave messages, Winsock poll and overlapped send/receive,
 * ole32 cross-thread marshaling, secur32 SSPI absence, the locale-name functions and the runtime
 * lookups (FlsGetValue2, RtlVerifyVersionInfo). */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdint.h>
#include <aclapi.h>
#define SECURITY_WIN32
#include <sspi.h>
#include <wincrypt.h>
#include <dbghelp.h>
#include <setupapi.h>
#include <shellapi.h>
#include <mmsystem.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <ole2.h>
#include <stdio.h>

static int fails;
#define CHECK(c, msg)                                                                                      \
    do {                                                                                                   \
        int ok_ = (c) ? 1 : 0;                                                                              \
        if (ok_)                                                                                           \
            printf("ok %s\n", msg);                                                                        \
        else {                                                                                             \
            printf("FAIL %s (err %lu)\n", msg, (unsigned long)GetLastError());                             \
            fails++;                                                                                       \
        }                                                                                                  \
    } while (0)
#define CHECKV(c, msg, v)                                                                                  \
    do {                                                                                                   \
        int ok_ = (c) ? 1 : 0;                                                                              \
        if (ok_)                                                                                           \
            printf("ok %s\n", msg);                                                                        \
        else {                                                                                             \
            printf("FAIL %s (got %llu, err %lu)\n", msg, (unsigned long long)(v),                          \
                   (unsigned long)GetLastError());                                                        \
            fails++;                                                                                       \
        }                                                                                                  \
    } while (0)
#define CHECKHR(c, msg)                                                                                    \
    do {                                                                                                   \
        long hr_ = (long)(c);                                                                              \
        if (hr_ == 0)                                                                                      \
            printf("ok %s\n", msg);                                                                        \
        else {                                                                                             \
            printf("FAIL %s (hr 0x%08lx)\n", msg, (unsigned long)hr_);                                     \
            fails++;                                                                                       \
        }                                                                                                  \
    } while (0)
#define CHECKHRV(c, msg, want)                                                                             \
    do {                                                                                                   \
        long hr_ = (long)(c);                                                                              \
        if (hr_ == (long)(want))                                                                           \
            printf("ok %s\n", msg);                                                                        \
        else {                                                                                             \
            printf("FAIL %s (hr 0x%08lx want 0x%08lx)\n", msg, (unsigned long)hr_,                         \
                   (unsigned long)(want));                                                                 \
            fails++;                                                                                       \
        }                                                                                                  \
    } while (0)

__declspec(dllexport) int exported_probe_function(int x) { return x + 1; }

static void test_advapi(void)
{
    HCRYPTPROV prov = 0;
    CHECK(CryptAcquireContextA(&prov, NULL, NULL, PROV_RSA_AES, CRYPT_VERIFYCONTEXT), "CryptAcquireContextA");
    if (!prov)
        return;
    DWORD type = 0, cch = 0;
    CHECK(CryptEnumProvidersW(0, NULL, 0, &type, NULL, &cch) && cch > 0 &&
              (type == PROV_RSA_FULL || type == PROV_RSA_SCHANNEL || type == PROV_RSA_AES),
          "CryptEnumProvidersW size");
    WCHAR pname[256];
    DWORD cch2 = sizeof pname / sizeof pname[0];
    CHECK(CryptEnumProvidersW(0, NULL, 0, &type, pname, &cch2), "CryptEnumProvidersW name");
    SetLastError(0);
    CHECK(!CryptEnumProvidersW(99, NULL, 0, &type, pname, &cch2) && GetLastError() == ERROR_NO_MORE_ITEMS,
          "CryptEnumProvidersW end");
    DWORD pt = 0, plen = sizeof pt;
    CHECK(CryptGetProvParam(prov, PP_PROVTYPE, (BYTE *)&pt, &plen, 0) && pt == PROV_RSA_AES, "CryptGetProvParam type");
    plen = sizeof pname;
    CHECK(CryptGetProvParam(prov, PP_NAME, (BYTE *)pname, &plen, 0) && pname[0], "CryptGetProvParam name");
    DWORD ver = 0;
    plen = sizeof ver;
    CHECK(CryptGetProvParam(prov, PP_VERSION, (BYTE *)&ver, &plen, 0) && ver == 0x0200, "CryptGetProvParam version");
    HCRYPTKEY userkey = 0;
    SetLastError(0);
    CHECK(!CryptGetUserKey(prov, AT_SIGNATURE, &userkey) && GetLastError() == NTE_NO_KEY, "CryptGetUserKey no key");

    HCRYPTHASH hash = 0;
    CHECK(CryptCreateHash(prov, CALG_SHA1, 0, 0, &hash), "CryptCreateHash");
    BYTE digest[20];
    memset(digest, 0x5A, sizeof digest);
    CHECK(CryptSetHashParam(hash, HP_HASHVAL, digest, 0), "CryptSetHashParam");
    BYTE sig[64];
    DWORD siglen = sizeof sig;
    SetLastError(0);
    CHECK(!CryptSignHashW(hash, AT_SIGNATURE, NULL, 0, sig, &siglen) && GetLastError() == NTE_NO_KEY,
          "CryptSignHashW no key");
    CryptDestroyHash(hash);
    CryptReleaseContext(prov, 0);

    /* security descriptor: owner is the effective user, DACL grants access */
    PSID sid = NULL;
    SID_IDENTIFIER_AUTHORITY nt = {SECURITY_NT_AUTHORITY};
    CHECK(AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_USERS, 0, 0, 0, 0, 0, 0, &sid),
          "AllocateAndInitializeSid");
    EXPLICIT_ACCESS_A ea;
    memset(&ea, 0, sizeof ea);
    ea.grfAccessPermissions = GENERIC_ALL;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.grfInheritance = NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_GROUP;
    ea.Trustee.ptstrName = (LPSTR)sid;
    PACL acl = NULL;
    CHECK(SetEntriesInAclA(1, &ea, NULL, &acl) == ERROR_SUCCESS && acl != NULL, "SetEntriesInAclA");
    if (acl)
        LocalFree(acl);
    PSID owner = NULL, group = NULL;
    PACL dacl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    CHECK(GetSecurityInfo(GetCurrentProcess(), SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION |
                              DACL_SECURITY_INFORMATION,
                          &owner, &group, &dacl, NULL, &sd) == ERROR_SUCCESS && sd != NULL,
          "GetSecurityInfo");
    HANDLE tok = NULL;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        DWORD need = 0;
        GetTokenInformation(tok, TokenUser, NULL, 0, &need);
        BYTE *tu = malloc(need ? need : 64);
        if (tu && GetTokenInformation(tok, TokenUser, tu, need, &need)) {
            PSID tsid = *(PSID *)tu;
            CHECK(owner && EqualSid(owner, tsid), "GetSecurityInfo owner is the user");
        }
        free(tu);
        CloseHandle(tok);
    }
    if (sd)
        LocalFree(sd);
    CHECK(SetSecurityInfo(GetCurrentProcess(), SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, NULL, NULL, NULL, NULL) ==
              ERROR_SUCCESS,
          "SetSecurityInfo");
    if (sid)
        FreeSid(sid);
}

static void test_crypt32(void)
{
    HCERTSTORE st = CertOpenSystemStoreW(0, L"ROOT");
    CHECK(st != NULL, "CertOpenSystemStoreW");
    const CERT_CONTEXT *c = CertEnumCertificatesInStore(st, NULL);
    CHECK(c == NULL && GetLastError() == CRYPT_E_NOT_FOUND, "empty system store");
    if (st)
        CertCloseStore(st, 0);

    const WCHAR *b64 = L"aGVsbG8=";
    BYTE out[64];
    DWORD cb = sizeof out, skip = 0, flags = 0;
    CHECK(CryptStringToBinaryW(b64, (DWORD)-1, CRYPT_STRING_BASE64, out, &cb, &skip, &flags) && cb == 5 &&
              !memcmp(out, "hello", 5),
          "CryptStringToBinaryW base64");
    const WCHAR *hex = L"68 65 6c 6c 6f";
    cb = sizeof out;
    CHECK(CryptStringToBinaryW(hex, (DWORD)-1, CRYPT_STRING_HEX, out, &cb, &skip, &flags) && cb == 5 &&
              !memcmp(out, "hello", 5),
          "CryptStringToBinaryW hex");
    const WCHAR *pem = L"-----BEGIN CERTIFICATE-----\naGVsbG8=\n-----END CERTIFICATE-----\n";
    cb = sizeof out;
    CHECK(CryptStringToBinaryW(pem, (DWORD)-1, CRYPT_STRING_BASE64HEADER, out, &cb, &skip, &flags) && cb == 5 &&
              !memcmp(out, "hello", 5),
          "CryptStringToBinaryW PEM");
    cb = 2;
    CHECK(!CryptStringToBinaryW(b64, (DWORD)-1, CRYPT_STRING_BASE64, out, &cb, &skip, &flags) && cb == 5 &&
              GetLastError() == ERROR_MORE_DATA,
          "CryptStringToBinaryW small buffer");

    CERT_EXTENSION exts[2];
    memset(exts, 0, sizeof exts);
    exts[0].pszObjId = (char *)"1.2.3";
    exts[1].pszObjId = (char *)"2.5.29.15";
    CHECK(CertFindExtension("2.5.29.15", 2, exts) == &exts[1] && CertFindExtension("9.9", 2, exts) == NULL,
          "CertFindExtension");

    HCERTCHAINENGINE eng = NULL;
    CHECK(CertCreateCertificateChainEngine(NULL, &eng) && eng != NULL, "CertCreateCertificateChainEngine");
    CERT_CHAIN_CONTEXT *chain = NULL;
    CERT_CHAIN_PARA para;
    memset(&para, 0, sizeof para);
    para.cbSize = sizeof para;
    CHECK(!CertGetCertificateChain(eng, NULL, NULL, NULL, &para, 0, NULL, (const CERT_CHAIN_CONTEXT **)&chain) && chain == NULL,
          "CertGetCertificateChain without a context");
    CertFreeCertificateChain(chain);
    CertFreeCertificateChainEngine(eng);

    CRYPT_DATA_BLOB pfx;
    memset(&pfx, 0, sizeof pfx);
    CHECK(PFXImportCertStore(&pfx, L"", 0) == NULL, "PFXImportCertStore fails cleanly");
    SetLastError(0);
    DWORD sl = 0;
    CHECK(!CryptDecodeObjectEx(X509_ASN_ENCODING, X509_NAME, (const BYTE *)"\x30\x00", 2, 0, NULL, &sl, NULL),
          "CryptDecodeObjectEx unsupported");
}

static void test_dbghelp(void)
{
    CHECK(SymInitialize(GetCurrentProcess(), NULL, FALSE), "SymInitialize");
    DWORD old = SymSetOptions(SYMOPT_UNDNAME);
    (void)old;
    CHECK((SymGetOptions() & SYMOPT_UNDNAME) != 0, "SymGetOptions/SymSetOptions");
    uint64_t base = SymGetModuleBase64(GetCurrentProcess(), (uint64_t)(uintptr_t)&exported_probe_function);
    CHECK(base == (uint64_t)(uintptr_t)GetModuleHandleW(NULL), "SymGetModuleBase64");
    char buf[sizeof(SYMBOL_INFO) + 512];
    memset(buf, 0, sizeof buf);
    SYMBOL_INFO *si = (SYMBOL_INFO *)buf;
    si->SizeOfStruct = sizeof(SYMBOL_INFO);
    si->MaxNameLen = 512;
    DWORD64 disp = 0;
    CHECK(SymFromAddr(GetCurrentProcess(), (DWORD64)(uintptr_t)&exported_probe_function, &disp, si), "SymFromAddr");
    CHECK(si->Name[0] && si->ModBase == base, "SymFromAddr name");
    char buf2[sizeof(IMAGEHLP_SYMBOL64) + 512];
    memset(buf2, 0, sizeof buf2);
    IMAGEHLP_SYMBOL64 *is = (IMAGEHLP_SYMBOL64 *)buf2;
    is->SizeOfStruct = sizeof(IMAGEHLP_SYMBOL64);
    is->MaxNameLength = 512;
    CHECK(SymGetSymFromAddr64(GetCurrentProcess(), (DWORD64)(uintptr_t)&exported_probe_function, &disp, is) &&
              is->Name[0],
          "SymGetSymFromAddr64");
    CHECK(SymFunctionTableAccess64(GetCurrentProcess(), (DWORD64)(uintptr_t)&exported_probe_function) == NULL,
          "SymFunctionTableAccess64");
    SetLastError(0);
    CHECK(!MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), NULL, MiniDumpNormal, NULL, NULL, NULL) &&
              GetLastError() == ERROR_NOT_SUPPORTED,
          "MiniDumpWriteDump clean failure");
    CHECK(SymCleanup(GetCurrentProcess()), "SymCleanup");
}

static void test_misc_dlls(const char *font)
{
    if (font && *font) {
        WCHAR wpath[1200];
        MultiByteToWideChar(CP_ACP, 0, font, -1, wpath, 1200);
        CHECKV(AddFontResourceW(wpath) == 1, "AddFontResourceW", AddFontResourceW(wpath));
        CHECK(RemoveFontResourceW(wpath), "RemoveFontResourceW");
        CHECK(!RemoveFontResourceW(wpath), "RemoveFontResourceW twice fails");
    }
    NET_LUID luid;
    memset(&luid, 0, sizeof luid);
    DWORD iprc = ConvertInterfaceIndexToLuid(1, &luid);
    CHECK(iprc == 0 && luid.Value != 0, "ConvertInterfaceIndexToLuid");

    HDEVINFO set = SetupDiGetClassDevsW(NULL, NULL, NULL, DIGCF_ALLCLASSES);
    CHECK(set != INVALID_HANDLE_VALUE, "SetupDiGetClassDevsW");
    if (set != INVALID_HANDLE_VALUE) {
        BYTE b[16];
        DWORD type = 0, need = 0;
        CHECK(!SetupDiGetDeviceRegistryPropertyW(set, NULL, SPDRP_DEVICEDESC, &type, b, sizeof b, &need),
              "SetupDiGetDeviceRegistryPropertyW");
        CHECK(SetupDiOpenDeviceInterfaceRegKey(set, NULL, 0, 0) == INVALID_HANDLE_VALUE,
              "SetupDiOpenDeviceInterfaceRegKey");
        CHECK(!SetupDiGetDeviceInterfaceAlias(set, NULL, NULL, NULL), "SetupDiGetDeviceInterfaceAlias");
        SetupDiDestroyDeviceInfoList(set);
    }

    POINT pt = {7, 9};
    CHECK(!DragQueryPoint((HDROP)(uintptr_t)1, &pt) && pt.x == 0 && pt.y == 0, "DragQueryPoint");
}

static void test_user32(void)
{
    UINT32 np = 7, nm = 7;
    /* the buffer-size query reports the API as unsupported (the screen cannot be reconfigured), so
     * programs use EnumDisplaySettings; QueryDisplayConfig still answers with explicit arrays */
    LONG rc = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm);
    CHECK(rc == ERROR_NOT_SUPPORTED && np == 0 && nm == 0, "GetDisplayConfigBufferSizes not supported");
    np = 1;
    nm = 2;
    DISPLAYCONFIG_PATH_INFO *paths = calloc(np, sizeof *paths);
    DISPLAYCONFIG_MODE_INFO *modes = calloc(nm, sizeof *modes);
    UINT32 topo = 0;
    rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths, &nm, modes, &topo);
    CHECK(rc == ERROR_SUCCESS && np >= 1, "QueryDisplayConfig");
    if (rc == ERROR_SUCCESS) {
        CHECK(modes[0].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE, "display mode is a source mode");
        CHECKV(modes[0].sourceMode.width > 0, "display width", modes[0].sourceMode.width);
        CHECK(paths[0].targetInfo.targetAvailable, "display target available");
        DISPLAYCONFIG_SOURCE_DEVICE_NAME sdn;
        memset(&sdn, 0, sizeof sdn);
        sdn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        sdn.header.size = sizeof sdn;
        sdn.header.adapterId = paths[0].sourceInfo.adapterId;
        sdn.header.id = paths[0].sourceInfo.id;
        CHECK(DisplayConfigGetDeviceInfo(&sdn.header) == ERROR_SUCCESS && sdn.viewGdiDeviceName[0],
              "DisplayConfigGetDeviceInfo source name");
        DISPLAYCONFIG_TARGET_DEVICE_NAME tdn;
        memset(&tdn, 0, sizeof tdn);
        tdn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        tdn.header.size = sizeof tdn;
        tdn.header.adapterId = paths[0].targetInfo.adapterId;
        tdn.header.id = paths[0].targetInfo.id;
        CHECK(DisplayConfigGetDeviceInfo(&tdn.header) == ERROR_SUCCESS && tdn.monitorFriendlyDeviceName[0],
              "DisplayConfigGetDeviceInfo target name");
    }
    free(paths);
    free(modes);

    CHECK(MapVirtualKeyExA('A', MAPVK_VK_TO_VSC, NULL) == 0x1E, "MapVirtualKeyExA");

    INPUT in;
    memset(&in, 0, sizeof in);
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = 'A';
    CHECK(SendInput(1, &in, sizeof in) == 1, "SendInput key down");
    CHECK((GetAsyncKeyState('A') & 0x8000) != 0, "SendInput updates key state");
    in.ki.dwFlags = KEYEVENTF_KEYUP;
    CHECK(SendInput(1, &in, sizeof in) == 1, "SendInput key up");
    CHECK((GetAsyncKeyState('A') & 0x8000) == 0, "SendInput key up state");

    GUID power = {0};
    HPOWERNOTIFY pn = RegisterPowerSettingNotification(GetCurrentProcess(), &power, DEVICE_NOTIFY_WINDOW_HANDLE);
    CHECK(pn != NULL, "RegisterPowerSettingNotification");
    CHECK(UnregisterPowerSettingNotification(pn), "UnregisterPowerSettingNotification");
}

static void test_winmm(void)
{
    WCHAR text[128];
    CHECK(waveInGetErrorTextW(WAVERR_BADFORMAT, text, 128) == MMSYSERR_NOERROR && text[0], "waveInGetErrorTextW");
    CHECK(waveOutMessage((HWAVEOUT)WAVE_MAPPER, 0, 0, 0) == MMSYSERR_NOTSUPPORTED, "waveOutMessage");
    CHECK(waveInMessage((HWAVEIN)0, 0, 0, 0) == MMSYSERR_NODRIVER, "waveInMessage");
}

static void test_winsock(void)
{
    WSADATA wd;
    CHECK(WSAStartup(MAKEWORD(2, 2), &wd) == 0, "WSAStartup");
    SOCKET rx = socket(AF_INET, SOCK_DGRAM, 0);
    SOCKET tx = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(rx != INVALID_SOCKET && tx != INVALID_SOCKET, "udp sockets");
    struct sockaddr_in a;
    int alen = sizeof a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    CHECK(bind(rx, (struct sockaddr *)&a, sizeof a) == 0, "bind receiver");
    CHECK(getsockname(rx, (struct sockaddr *)&a, &alen) == 0, "getsockname");
    CHECK(connect(tx, (struct sockaddr *)&a, sizeof a) == 0, "connect sender");

    WCHAR text[64];
    DWORD tlen = 64;
    struct sockaddr_in want;
    memset(&want, 0, sizeof want);
    want.sin_family = AF_INET;
    want.sin_port = htons(8080);
    want.sin_addr.s_addr = htonl(0x7F000001);
    CHECK(WSAAddressToStringW((LPSOCKADDR)&want, sizeof want, NULL, text, &tlen) == 0 &&
              wcscmp(text, L"127.0.0.1:8080") == 0,
          "WSAAddressToStringW");

    WSAPOLLFD pfd;
    pfd.fd = rx;
    pfd.events = POLLRDNORM;
    pfd.revents = 0;
    CHECK(WSAPoll(&pfd, 1, 0) == 0, "WSAPoll no data");
    CHECK(sendto(tx, "a", 1, 0, (struct sockaddr *)&a, sizeof a) == 1, "sendto");
    pfd.revents = 0;
    CHECK(WSAPoll(&pfd, 1, 2000) == 1 && (pfd.revents & POLLRDNORM), "WSAPoll readable");

    char c = 0;
    WSABUF b;
    b.buf = &c;
    b.len = 1;
    DWORD got = 0, flags = 0;
    CHECK(WSARecv(rx, &b, 1, &got, &flags, NULL, NULL) == 0 && got == 1 && c == 'a', "WSARecv");

    /* overlapped receive on a non-blocking socket: STATUS_PENDING then the event and the port packet */
    HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
    CHECK(port != NULL && CreateIoCompletionPort((HANDLE)rx, port, 77, 0) == port,
          "socket associated with a completion port");
    u_long nb = 1;
    ioctlsocket(rx, FIONBIO, &nb);
    char c2 = 0;
    WSABUF b2 = {1, &c2};
    WSAOVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    DWORD got2 = 0, flags2 = 0;
    int r = WSARecv(rx, &b2, 1, &got2, &flags2, &ov, NULL);
    CHECKV(r == SOCKET_ERROR && WSAGetLastError() == WSA_IO_PENDING, "WSARecv pending", (unsigned)WSAGetLastError());
    CHECK(sendto(tx, "b", 1, 0, (struct sockaddr *)&a, sizeof a) == 1, "sendto after pending recv");
    CHECK(WaitForSingleObject(ov.hEvent, 3000) == WAIT_OBJECT_0, "overlapped receive event");
    DWORD got3 = 0, oflags = 0;
    CHECK(WSAGetOverlappedResult(rx, &ov, &got3, FALSE, &oflags) && got3 == 1 && c2 == 'b',
          "WSAGetOverlappedResult");
    DWORD cbytes = 0;
    ULONG_PTR ckey = 0;
    OVERLAPPED *cov = NULL;
    CHECK(GetQueuedCompletionStatus(port, &cbytes, &ckey, &cov, 2000) && cbytes == 1 && ckey == 77 && cov == &ov,
          "overlapped receive completion packet");
    CloseHandle(ov.hEvent);
    CloseHandle(port);

    DWORD sent = 0;
    CHECK(WSASend(tx, &b, 1, &sent, 0, NULL, NULL) == 0 && sent == 1, "WSASend");
    /* drain the byte WSASend put into rx */
    pfd.fd = rx;
    pfd.events = POLLRDNORM;
    pfd.revents = 0;
    CHECK(WSAPoll(&pfd, 1, 2000) == 1, "WSASend data readable");
    got = 0;
    flags = 0;
    CHECK(WSARecv(rx, &b, 1, &got, &flags, NULL, NULL) == 0 && got == 1, "WSASend data received");

    /* WSAPoll writable */
    pfd.fd = tx;
    pfd.events = POLLWRNORM;
    pfd.revents = 0;
    CHECK(WSAPoll(&pfd, 1, 2000) == 1 && (pfd.revents & POLLWRNORM), "WSAPoll writable");
    closesocket(rx);
    closesocket(tx);
    WSACleanup();
}

/* ---- ole32 cross-thread marshal ---- */
typedef struct {
    void **vtbl;
    LONG refs;
} fake_obj;

static HRESULT WINAPI fo_qi(void *This, const IID *iid, void **out)
{
    if (IsEqualIID(iid, &IID_IUnknown)) {
        InterlockedIncrement(&((fake_obj *)This)->refs);
        *out = This;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI fo_addref(void *This) { return (ULONG)InterlockedIncrement(&((fake_obj *)This)->refs); }
static ULONG WINAPI fo_release(void *This) { return (ULONG)InterlockedDecrement(&((fake_obj *)This)->refs); }
static void *const fo_vtbl[3] = {fo_qi, fo_addref, fo_release};

static void test_ole32(void)
{
    fake_obj obj;
    obj.vtbl = (void **)fo_vtbl;
    obj.refs = 1;
    IStream *stm = NULL;
    CHECKHR(CoMarshalInterThreadInterfaceInStream(&IID_IUnknown, (IUnknown *)&obj, (IStream **)&stm), "CoMarshalInterThreadInterfaceInStream");
    CHECK(stm != NULL && obj.refs == 2, "marshal holds a reference");
    void *out = NULL;
    CHECKHR(CoGetInterfaceAndReleaseStream(stm, &IID_IUnknown, &out), "CoGetInterfaceAndReleaseStream");
    CHECK(out == &obj, "unmarshal returns the object");
    if (out)
        fo_release(out);
    CHECK(obj.refs == 1, "references balanced");
}

static void test_secur32(void)
{
    CredHandle cred;
    TimeStamp exp;
    memset(&cred, 0, sizeof cred);
    SECURITY_STATUS st = AcquireCredentialsHandleW(NULL, (WCHAR *)L"Negotiate", SECPKG_CRED_OUTBOUND, NULL, NULL,
                                                   NULL, NULL, &cred, &exp);
    CHECKHRV(st, "AcquireCredentialsHandleW no package", SEC_E_SECPKG_NOT_FOUND);
    PSecPkgInfoW info = NULL;
    CHECKHRV(QuerySecurityPackageInfoW((WCHAR *)L"Negotiate", &info), "QuerySecurityPackageInfoW no package",
             SEC_E_SECPKG_NOT_FOUND);
    /* Schannel is only offered when the program ships an OpenSSL to run it on; this probe bundles
     * none, so the static path must degrade cleanly instead of pretending TLS exists. */
    CHECK(InitSecurityInterfaceW() == NULL, "InitSecurityInterfaceW NULL without OpenSSL");
    CHECKHRV(QuerySecurityPackageInfoW((WCHAR *)L"Microsoft Unified Security Protocol Provider", &info),
             "QuerySecurityPackageInfoW Schannel without OpenSSL", SEC_E_SECPKG_NOT_FOUND);
}

/* ---- locale names ---- */
static int locale_hits;
static BOOL WINAPI locale_cb(WCHAR *name, DWORD flags, LPARAM param)
{
    (void)flags;
    (void)param;
    if (name && name[0])
        locale_hits++;
    return TRUE;
}

static void test_locale(void)
{
    WCHAR name[64];
    CHECK(GetUserDefaultLocaleName(name, 64) > 0 && wcscmp(name, L"en-US") == 0, "GetUserDefaultLocaleName");
    CHECK(LocaleNameToLCID(L"en-US", 0) == 0x0409, "LocaleNameToLCID en-US");
    CHECK(IsValidLocaleName(L"en-US") && !IsValidLocaleName(L"xx-YY"), "IsValidLocaleName");
    CHECK(LCIDToLocaleName(0x0409, name, 64, 0) > 0 && wcscmp(name, L"en-US") == 0, "LCIDToLocaleName");
    locale_hits = 0;
    CHECK(EnumSystemLocalesEx(locale_cb, LOCALE_WINDOWS, 0, NULL) && locale_hits == 1, "EnumSystemLocalesEx");
    SYSTEMTIME st;
    GetLocalTime(&st);
    CHECK(GetDateFormatEx(L"en-US", 0, &st, NULL, name, 64, NULL) > 0, "GetDateFormatEx");
    CHECK(GetTimeFormatEx(L"en-US", 0, &st, NULL, name, 64) > 0, "GetTimeFormatEx");
}

static void test_runtime_lookups(void)
{
    DWORD idx = FlsAlloc(NULL);
    CHECK(idx != FLS_OUT_OF_INDEXES, "FlsAlloc");
    CHECK(FlsSetValue(idx, (void *)(uintptr_t)0xCAFE), "FlsSetValue");
    typedef void *(WINAPI *FlsGet2)(DWORD);
    FlsGet2 g2 = (FlsGet2)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "FlsGetValue2");
    CHECK(g2 && g2(idx) == (void *)(uintptr_t)0xCAFE, "FlsGetValue2");
    FlsFree(idx);

    typedef LONG(WINAPI *AppPolicyFn)(HANDLE, DWORD *);
    AppPolicyFn app = (AppPolicyFn)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"),
                                                          "AppPolicyGetThreadInitializationType");
    DWORD policy = 99;
    CHECK(app && app(GetCurrentProcess(), &policy) == 0 && policy == 0, "AppPolicyGetThreadInitializationType");
    typedef LONG(WINAPI *PkgNameFn)(UINT *, WCHAR *);
    PkgNameFn pkg = (PkgNameFn)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"),
                                                      "GetCurrentPackageFullName");
    UINT pkg_len = 0;
    CHECK(pkg && pkg(&pkg_len, NULL) == 15700, "GetCurrentPackageFullName no package");

    typedef LONG(WINAPI *RtlVVI)(void *, ULONG, ULONGLONG);
    RtlVVI rtl = (RtlVVI)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlVerifyVersionInfo");
    CHECK(rtl != NULL, "RtlVerifyVersionInfo exported");
    if (rtl) {
        OSVERSIONINFOEXW vi;
        memset(&vi, 0, sizeof vi);
        vi.dwOSVersionInfoSize = sizeof vi;
        vi.dwMajorVersion = 1;
        ULONGLONG mask = VerSetConditionMask(0, VER_MAJORVERSION, VER_GREATER_EQUAL);
        CHECK(rtl(&vi, VER_MAJORVERSION, mask) == 0, "RtlVerifyVersionInfo success");
        vi.dwMajorVersion = 999;
        mask = VerSetConditionMask(0, VER_MAJORVERSION, VER_GREATER_EQUAL);
        CHECK(rtl(&vi, VER_MAJORVERSION, mask) == (LONG)0xC0000059, "RtlVerifyVersionInfo mismatch");
    }
}

int main(int argc, char **argv)
{
    const char *font = argc > 1 ? argv[1] : NULL;
    test_advapi();
    test_crypt32();
    test_dbghelp();
    test_misc_dlls(font);
    test_user32();
    test_winmm();
    test_winsock();
    test_ole32();
    test_secur32();
    test_locale();
    test_runtime_lookups();
    printf("dll_gaps_probe: %s (%d failures)\n", fails ? "FAIL" : "ok", fails);
    return fails ? 1 : 0;
}
