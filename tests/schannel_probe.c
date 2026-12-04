/* Schannel regression probe: drives the SSPI surface runtime/secur32.c exposes to libcurl and checks
 * the buffer contract a TLS program depends on. It is relinked with a stub OpenSSL
 * (tests/schannel_fake_openssl.c) so the token loop and the header/data/trailer split are observable
 * without real crypto or a network. The bug this guards: EncryptMessage must report the plaintext
 * length in the DATA buffer, not the ciphertext record length. */
#define SECURITY_WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <sspi.h>
#include <stdio.h>
#include <string.h>

/* libcurl's Schannel backend asks for this package by name; Mingw headers do not define it. */
#define UNISP_NAME_W L"Microsoft Unified Security Protocol Provider"

static int fails;
#define CHECK(c, msg)                                                                                      \
    do {                                                                                                   \
        if (c)                                                                                             \
            printf("ok   %s\n", msg);                                                                      \
        else {                                                                                             \
            printf("FAIL %s\n", msg);                                                                      \
            fails++;                                                                                       \
        }                                                                                                  \
    } while (0)

#define CHECKHR(x, want, msg)                                                                              \
    do {                                                                                                   \
        SECURITY_STATUS st_ = (x);                                                                         \
        if (st_ == (want))                                                                                 \
            printf("ok   %s\n", msg);                                                                      \
        else {                                                                                             \
            printf("FAIL %s (hr 0x%08lx want 0x%08lx)\n", msg, (unsigned long)st_, (unsigned long)(want));  \
            fails++;                                                                                       \
        }                                                                                                  \
    } while (0)

static void set_buf(SecBuffer *b, DWORD type, void *p, DWORD n)
{
    b->BufferType = type;
    b->pvBuffer = p;
    b->cbBuffer = n;
}

int main(void)
{
    /* Loaded before the credential tests so their verify-mode assertions can read the stub. */
    HMODULE ssl_lib = LoadLibraryA("libssl-3-x64.dll");
    int *fake_verify = ssl_lib ? (int *)(void *)GetProcAddress(ssl_lib, "fake_ctx_verify") : NULL;
    int *fake_verify_calls =
        ssl_lib ? (int *)(void *)GetProcAddress(ssl_lib, "fake_verify_calls") : NULL;
    char *fake_last_host =
        ssl_lib ? (char *)(void *)GetProcAddress(ssl_lib, "fake_last_host") : NULL;
    /* X509_VERIFY_PARAM_set1_ip_asc is loaded from libcrypto, a separate module with its own copy
     * of the stub's globals, so the observation is read from there. */
    HMODULE crypto_lib = LoadLibraryA("libcrypto-3-x64.dll");
    char *fake_last_ip =
        crypto_lib ? (char *)(void *)GetProcAddress(crypto_lib, "fake_last_ip") : NULL;
    PSecurityFunctionTableW t = InitSecurityInterfaceW();
    CHECK(t != NULL, "InitSecurityInterfaceW returns a table");
    if (!t)
        return 1;
    CHECK(t->dwVersion == SECURITY_SUPPORT_PROVIDER_INTERFACE_VERSION, "table version");

    PSecPkgInfoW pkg = NULL;
    CHECKHR(t->QuerySecurityPackageInfoW((SEC_WCHAR *)UNISP_NAME_W, &pkg), SEC_E_OK,
            "QuerySecurityPackageInfoW UNISP");
    CHECK(pkg && pkg->fCapabilities != 0 && pkg->cbMaxToken > 0 && pkg->Name &&
              !wcscmp(pkg->Name, L"Schannel"),
          "package info filled");
    t->FreeContextBuffer(pkg);

    CredHandle cred;
    TimeStamp exp;
    memset(&cred, 0, sizeof cred);
    CHECKHR(t->AcquireCredentialsHandleW(NULL, (SEC_WCHAR *)UNISP_NAME_W, SECPKG_CRED_OUTBOUND, NULL, NULL,
                                        NULL, NULL, &cred, &exp),
            SEC_E_OK, "AcquireCredentialsHandleW UNISP");
    CHECK(fake_verify && *fake_verify == 1, "the default credential verifies the peer certificate");

    /* SCHANNEL_CRED: x64 offsets are dwVersion 0, ..., grbitEnabledProtocols 56, dwFlags 72. */
    struct {
        DWORD dwVersion, cCreds;
        void *paCred, *hRootStore;
        DWORD cMappers;
        void *aphMappers;
        DWORD cSupportedAlgs;
        void *palgSupportedAlgs;
        DWORD grbitEnabledProtocols;
        DWORD dwMinimumCipherStrength, dwMaximumCipherStrength, dwSessionLifespan;
        DWORD dwFlags, dwCredFormat;
    } sc;

    /* SCH_CRED_MANUAL_CRED_VALIDATION says the caller validates the peer, so Schannel does not. curl
     * asks for this (with SCH_CRED_NO_SERVERNAME_CHECK) when CURLOPT_SSL_VERIFYPEER and
     * CURLOPT_SSL_VERIFYHOST are off; refusing it made every such HTTPS request fail before the
     * handshake -- the bug that left Geometry Dash's online features dead. The credential must be
     * accepted with OpenSSL's own peer verification off. */
    memset(&sc, 0, sizeof sc);
    sc.dwVersion = 4; /* SCHANNEL_CRED_VERSION */
    sc.dwFlags = 0x00000008; /* SCH_CRED_MANUAL_CRED_VALIDATION */
    CredHandle bad;
    memset(&bad, 0, sizeof bad);
    CHECKHR(t->AcquireCredentialsHandleW(NULL, (SEC_WCHAR *)UNISP_NAME_W, SECPKG_CRED_OUTBOUND, NULL, &sc,
                                         NULL, NULL, &bad, &exp),
            SEC_E_OK, "a manual-validation credential is accepted");
    CHECK(fake_verify && *fake_verify == 0, "manual validation leaves OpenSSL peer verification off");
    t->FreeCredentialsHandle(&bad);

    /* The exact SCH_CREDENTIALS (version 5) libcurl builds with verifypeer=0: dwFlags 0x40181c is
     * SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_SERVERNAME_CHECK |
     * SCH_CRED_IGNORE_NO_REVOCATION_CHECK | SCH_CRED_IGNORE_REVOCATION_OFFLINE | SCH_USE_STRONG_CRYPTO
     * | SCH_CRED_NO_DEFAULT_CREDS, with one TLS_PARAMETERS carrying the ALPN list. Geometry Dash hands
     * the provider precisely this, so it must be accepted. */
    struct {
        DWORD dwVersion, dwCredFormat, cCreds;
        void *paCred, *hRootStore;
        DWORD cMappers;
        void *aphMappers;
        DWORD dwSessionLifespan, dwFlags, cTlsParameters;
        void *pTlsParameters;
    } v5;
    struct {
        DWORD cAlpnIds;
        void *rgstrAlpnIds;
        DWORD grbitDisabledProtocols, cDisabledCrypto;
        void *pDisabledCrypto;
        DWORD dwFlags;
    } tls_params;
    /* The ALPN IDs this TLS_PARAMETERS entry is scoped to. Lengths are in bytes, excluding the NUL. */
    UNICODE_STRING alpn_ids[2];
    alpn_ids[0].Length = 4;
    alpn_ids[0].MaximumLength = 6;
    alpn_ids[0].Buffer = (PWSTR)L"h2";
    alpn_ids[1].Length = 16;
    alpn_ids[1].MaximumLength = 18;
    alpn_ids[1].Buffer = (PWSTR)L"http/1.1";
    CHECK(sizeof v5 == 72 && sizeof tls_params == 40, "the version-5 credential layout is MSVC x64's");
    memset(&v5, 0, sizeof v5);
    memset(&tls_params, 0, sizeof tls_params);
    v5.dwVersion = 5; /* SCH_CREDENTIALS_VERSION */
    v5.dwFlags = 0x40181c;
    v5.cTlsParameters = 1;
    v5.pTlsParameters = &tls_params;
    tls_params.cAlpnIds = 2;
    tls_params.rgstrAlpnIds = alpn_ids;
    CredHandle v5cred;
    memset(&v5cred, 0, sizeof v5cred);
    int calls_before = fake_verify_calls ? *fake_verify_calls : -1;
    CHECKHR(t->AcquireCredentialsHandleW(NULL, (SEC_WCHAR *)UNISP_NAME_W, SECPKG_CRED_OUTBOUND, NULL, &v5,
                                         NULL, NULL, &v5cred, &exp),
            SEC_E_OK, "the version-5 credential libcurl builds with verifypeer=0 is accepted");
    CHECK(fake_verify_calls && *fake_verify_calls > calls_before,
          "the version-5 credential installs a fresh peer-verification mode");
    CHECK(fake_verify && *fake_verify == 0, "the version-5 credential also skips peer verification");
    t->FreeCredentialsHandle(&v5cred);

    /* cDisabledCrypto names CNG algorithms the provider cannot map to OpenSSL ciphers. A credential
     * carrying such a restriction is refused rather than accepted with it silently ignored. */
    tls_params.cDisabledCrypto = 1;
    CredHandle v5bad;
    memset(&v5bad, 0, sizeof v5bad);
    CHECKHR(t->AcquireCredentialsHandleW(NULL, (SEC_WCHAR *)UNISP_NAME_W, SECPKG_CRED_OUTBOUND, NULL, &v5,
                                         NULL, NULL, &v5bad, &exp),
            SEC_E_UNSUPPORTED_FUNCTION, "a version-5 credential with a cipher restriction is refused");
    tls_params.cDisabledCrypto = 0;

    /* grbitEnabledProtocols restricts the versions the credential may use. TLS 1.0/1.1 only is not
     * something this provider can honour. */
    memset(&sc, 0, sizeof sc);
    sc.dwVersion = 4;
    sc.grbitEnabledProtocols = 0x00000010; /* SP_PROT_TLS1_CLIENT */
    memset(&bad, 0, sizeof bad);
    CHECKHR(t->AcquireCredentialsHandleW(NULL, (SEC_WCHAR *)UNISP_NAME_W, SECPKG_CRED_OUTBOUND, NULL, &sc,
                                         NULL, NULL, &bad, &exp),
            SEC_E_UNSUPPORTED_FUNCTION, "a credential that excludes TLS 1.2 and 1.3 is refused");

    /* A TLS 1.2-only credential is honoured, and pins the version range it asked for. */
    memset(&sc, 0, sizeof sc);
    sc.dwVersion = 4;
    sc.grbitEnabledProtocols = 0x00000800; /* SP_PROT_TLS1_2_CLIENT */
    CredHandle t12;
    memset(&t12, 0, sizeof t12);
    CHECKHR(t->AcquireCredentialsHandleW(NULL, (SEC_WCHAR *)UNISP_NAME_W, SECPKG_CRED_OUTBOUND, NULL, &sc,
                                         NULL, NULL, &t12, &exp),
            SEC_E_OK, "a TLS 1.2-only credential is accepted");
    long *fmin = ssl_lib ? (long *)(void *)GetProcAddress(ssl_lib, "fake_min_version") : NULL;
    long *fmax = ssl_lib ? (long *)(void *)GetProcAddress(ssl_lib, "fake_max_version") : NULL;
    CHECK(fmin && fmax && *fmin == 0x0303 && *fmax == 0x0303,
          "a TLS 1.2-only credential pins min and max to TLS 1.2");
    t->FreeCredentialsHandle(&t12);

    /* SECBUFFER_APPLICATION_PROTOCOLS input for the first context. The runtime reads a DWORD
     * ProtocolListsSize, then one list entry: DWORD ExtensionType (2 = ALPN), WORD ProtocolListSize,
     * and the protocol list. It hands that list straight to SSL_set_alpn_protos, so it is in the TLS
     * wire format: a 1-byte length followed by the name ("\x08http/1.1"). */
    unsigned char alpn_fixture[] = {
        15, 0, 0, 0, /* ProtocolListsSize: ExtensionType + ProtocolListSize + the list */
        2,  0, 0, 0, /* ExtensionType: SecApplicationProtocolNegotiationExt_ALPN */
        9,  0,       /* ProtocolListSize: the wire-format list below */
        8,  'h', 't', 't', 'p', '/', '1', '.', '1',
    };
    SecBuffer alpn_in;
    SecBufferDesc alpn_desc;
    set_buf(&alpn_in, SECBUFFER_APPLICATION_PROTOCOLS, alpn_fixture, sizeof alpn_fixture);
    alpn_desc.ulVersion = SECBUFFER_VERSION;
    alpn_desc.cBuffers = 1;
    alpn_desc.pBuffers = &alpn_in;

    /* First call: produce the ClientHello, offering http/1.1 over ALPN. */
    SecBuffer tok;
    SecBufferDesc out;
    set_buf(&tok, SECBUFFER_EMPTY, NULL, 0);
    out.ulVersion = SECBUFFER_VERSION;
    out.cBuffers = 1;
    out.pBuffers = &tok;
    CtxtHandle ctx;
    ULONG attrs = 0;
    TimeStamp exp2;
    memset(&ctx, 0, sizeof ctx);
    CHECKHR(t->InitializeSecurityContextW(&cred, NULL, (SEC_WCHAR *)L"example.com", ISC_REQ_ALLOCATE_MEMORY, 0,
                                          SECURITY_NATIVE_DREP, &alpn_desc, 0, &ctx, &out, &attrs, &exp2),
            SEC_I_CONTINUE_NEEDED, "ISC first call needs more data");
    CHECK(tok.BufferType == SECBUFFER_TOKEN && tok.cbBuffer == 12, "ISC wrote the ClientHello token");
    void *hello = tok.pvBuffer;
    if (hello)
        t->FreeContextBuffer(hello);

    /* Second call: feed the server token, handshake completes. */
    /* A complete TLS record: the runtime refuses to feed a truncated one to OpenSSL. */
    unsigned char server[] = {0x16, 0x03, 0x03, 0x00, 0x04, 'S', 'R', 'V', 'H'};
    SecBuffer in;
    SecBufferDesc in_desc;
    set_buf(&in, SECBUFFER_TOKEN, server, sizeof server);
    in_desc.ulVersion = SECBUFFER_VERSION;
    in_desc.cBuffers = 1;
    in_desc.pBuffers = &in;
    set_buf(&tok, SECBUFFER_EMPTY, NULL, 0);
    out.pBuffers = &tok;
    CHECKHR(t->InitializeSecurityContextW(&cred, &ctx, (SEC_WCHAR *)L"example.com", ISC_REQ_ALLOCATE_MEMORY, 0,
                                          SECURITY_NATIVE_DREP, &in_desc, 0, &ctx, &out, &attrs, &exp2),
            SEC_E_OK, "ISC second call completes the handshake");
    if (tok.pvBuffer)
        t->FreeContextBuffer(tok.pvBuffer);
    CHECK(attrs == ISC_REQ_ALLOCATE_MEMORY, "ISC reports the requested flags");

    SecPkgContext_ApplicationProtocol alpn;
    memset(&alpn, 0, sizeof alpn);
    CHECKHR(t->QueryContextAttributesW(&ctx, SECPKG_ATTR_APPLICATION_PROTOCOL, &alpn), SEC_E_OK,
            "QueryContextAttributes APPLICATION_PROTOCOL");
    CHECK(alpn.ProtoNegoStatus == SecApplicationProtocolNegotiationStatus_Success &&
              alpn.ProtoNegoExt == SecApplicationProtocolNegotiationExt_ALPN && alpn.ProtocolIdSize == 8 &&
              !memcmp(alpn.ProtocolId, "http/1.1", 8),
          "ALPN reports http/1.1");

    /* Schannel allows phCredential to be NULL on a continuation call: the provider must reuse the
     * credential the context was created with. A NULL credential with no context is still refused. */
    CtxtHandle nctx;
    memset(&nctx, 0, sizeof nctx);
    set_buf(&tok, SECBUFFER_EMPTY, NULL, 0);
    out.pBuffers = &tok;
    CHECKHR(t->InitializeSecurityContextW(&cred, NULL, (SEC_WCHAR *)L"example.com",
                                          ISC_REQ_ALLOCATE_MEMORY, 0, SECURITY_NATIVE_DREP, NULL, 0, &nctx,
                                          &out, &attrs, &exp2),
            SEC_I_CONTINUE_NEEDED, "ISC opens a context for the null-credential continuation");
    if (tok.pvBuffer)
        t->FreeContextBuffer(tok.pvBuffer);
    set_buf(&tok, SECBUFFER_EMPTY, NULL, 0);
    out.pBuffers = &tok;
    CHECKHR(t->InitializeSecurityContextW(NULL, &nctx, (SEC_WCHAR *)L"example.com",
                                          ISC_REQ_ALLOCATE_MEMORY, 0, SECURITY_NATIVE_DREP, &in_desc, 0, &nctx,
                                          &out, &attrs, &exp2),
            SEC_E_OK, "ISC continues the handshake with a NULL credential");
    if (tok.pvBuffer)
        t->FreeContextBuffer(tok.pvBuffer);
    CtxtHandle nullctx;
    memset(&nullctx, 0, sizeof nullctx);
    CHECKHR(t->InitializeSecurityContextW(NULL, NULL, (SEC_WCHAR *)L"example.com",
                                          ISC_REQ_ALLOCATE_MEMORY, 0, SECURITY_NATIVE_DREP, NULL, 0, &nullctx,
                                          &out, &attrs, &exp2),
            SEC_E_INVALID_HANDLE, "a NULL credential with no context is refused");
    CHECKHR(t->DeleteSecurityContext(&nctx), SEC_E_OK, "DeleteSecurityContext (null continuation)");

    int (*alpn_offered)(void) = (int (*)(void))(void *)GetProcAddress(ssl_lib, "fake_alpn_offered");
    CHECK(alpn_offered && alpn_offered() == 1, "the fake recorded one http/1.1 ALPN offer");

    /* A context created without an ALPN offer selects no protocol. */
    CtxtHandle ctx2;
    memset(&ctx2, 0, sizeof ctx2);
    set_buf(&tok, SECBUFFER_EMPTY, NULL, 0);
    out.pBuffers = &tok;
    CHECKHR(t->InitializeSecurityContextW(&cred, NULL, (SEC_WCHAR *)L"example.com", ISC_REQ_ALLOCATE_MEMORY, 0,
                                          SECURITY_NATIVE_DREP, NULL, 0, &ctx2, &out, &attrs, &exp2),
            SEC_I_CONTINUE_NEEDED, "ISC opens a second context with no ALPN offer");
    if (tok.pvBuffer)
        t->FreeContextBuffer(tok.pvBuffer);
    set_buf(&tok, SECBUFFER_EMPTY, NULL, 0);
    out.pBuffers = &tok;
    CHECKHR(t->InitializeSecurityContextW(&cred, &ctx2, (SEC_WCHAR *)L"example.com", ISC_REQ_ALLOCATE_MEMORY, 0,
                                          SECURITY_NATIVE_DREP, &in_desc, 0, &ctx2, &out, &attrs, &exp2),
            SEC_E_OK, "the no-offer context completes the handshake");
    if (tok.pvBuffer)
        t->FreeContextBuffer(tok.pvBuffer);
    memset(&alpn, 0xAA, sizeof alpn);
    CHECKHR(t->QueryContextAttributesW(&ctx2, SECPKG_ATTR_APPLICATION_PROTOCOL, &alpn), SEC_E_OK,
            "QueryContextAttributes APPLICATION_PROTOCOL on the no-offer context");
    CHECK(alpn.ProtoNegoStatus == SecApplicationProtocolNegotiationStatus_None && alpn.ProtoNegoExt == 0 &&
              alpn.ProtocolIdSize == 0,
          "no ALPN protocol is selected without an offer");
    CHECK(alpn_offered && alpn_offered() == 1, "no new ALPN offer was recorded");
    CHECKHR(t->DeleteSecurityContext(&ctx2), SEC_E_OK, "DeleteSecurityContext (second)");

    /* Two ALPN-scoped entries: h2 disables TLS 1.2, http/1.1 disables TLS 1.3. A connection that
     * offers only http/1.1 keeps TLS 1.2 and drops TLS 1.3, resolved on the SSL object. */
    UNICODE_STRING h2_id, h11_id;
    h2_id.Length = 4;
    h2_id.MaximumLength = 6;
    h2_id.Buffer = (PWSTR)L"h2";
    h11_id.Length = 16;
    h11_id.MaximumLength = 18;
    h11_id.Buffer = (PWSTR)L"http/1.1";
    struct {
        DWORD cAlpnIds;
        void *rgstrAlpnIds;
        DWORD grbitDisabledProtocols, cDisabledCrypto;
        void *pDisabledCrypto;
        DWORD dwFlags;
    } alpn_entry[2];
    memset(alpn_entry, 0, sizeof alpn_entry);
    alpn_entry[0].cAlpnIds = 1;
    alpn_entry[0].rgstrAlpnIds = &h2_id;
    alpn_entry[0].grbitDisabledProtocols = 0x00000800; /* SP_PROT_TLS1_2_CLIENT */
    alpn_entry[1].cAlpnIds = 1;
    alpn_entry[1].rgstrAlpnIds = &h11_id;
    alpn_entry[1].grbitDisabledProtocols = 0x00002000; /* SP_PROT_TLS1_3_CLIENT */
    memset(&v5, 0, sizeof v5);
    v5.dwVersion = 5;
    v5.cTlsParameters = 2;
    v5.pTlsParameters = alpn_entry;
    CredHandle alpn_cred;
    memset(&alpn_cred, 0, sizeof alpn_cred);
    CHECKHR(t->AcquireCredentialsHandleW(NULL, (SEC_WCHAR *)UNISP_NAME_W, SECPKG_CRED_OUTBOUND, NULL, &v5,
                                         NULL, NULL, &alpn_cred, &exp),
            SEC_E_OK, "a credential with per-ALPN version restrictions is accepted");
    CtxtHandle actx;
    memset(&actx, 0, sizeof actx);
    set_buf(&tok, SECBUFFER_EMPTY, NULL, 0);
    out.pBuffers = &tok;
    CHECKHR(t->InitializeSecurityContextW(&alpn_cred, NULL, (SEC_WCHAR *)L"example.com",
                                          ISC_REQ_ALLOCATE_MEMORY, 0, SECURITY_NATIVE_DREP, &alpn_desc, 0,
                                          &actx, &out, &attrs, &exp2),
            SEC_I_CONTINUE_NEEDED, "ISC opens a context offering only http/1.1");
    CHECK(fmin && fmax && *fmin == 0x0303 && *fmax == 0x0303,
          "the http/1.1-only connection keeps TLS 1.2 and drops TLS 1.3");
    if (tok.pvBuffer)
        t->FreeContextBuffer(tok.pvBuffer);
    t->DeleteSecurityContext(&actx);
    t->FreeCredentialsHandle(&alpn_cred);

    /* A global entry (cAlpnIds 0) disabling both versions is accepted at credential time but leaves
     * no version for a connection, so context creation is refused. */
    struct {
        DWORD cAlpnIds;
        void *rgstrAlpnIds;
        DWORD grbitDisabledProtocols, cDisabledCrypto;
        void *pDisabledCrypto;
        DWORD dwFlags;
    } global_entry;
    memset(&global_entry, 0, sizeof global_entry);
    global_entry.grbitDisabledProtocols = 0x00002800; /* TLS 1.2 | TLS 1.3 */
    memset(&v5, 0, sizeof v5);
    v5.dwVersion = 5;
    v5.cTlsParameters = 1;
    v5.pTlsParameters = &global_entry;
    CredHandle global_cred;
    memset(&global_cred, 0, sizeof global_cred);
    CHECKHR(t->AcquireCredentialsHandleW(NULL, (SEC_WCHAR *)UNISP_NAME_W, SECPKG_CRED_OUTBOUND, NULL, &v5,
                                         NULL, NULL, &global_cred, &exp),
            SEC_E_OK, "a global version restriction is accepted at credential time");
    CtxtHandle gctx;
    memset(&gctx, 0, sizeof gctx);
    set_buf(&tok, SECBUFFER_EMPTY, NULL, 0);
    out.pBuffers = &tok;
    CHECKHR(t->InitializeSecurityContextW(&global_cred, NULL, (SEC_WCHAR *)L"example.com",
                                          ISC_REQ_ALLOCATE_MEMORY, 0, SECURITY_NATIVE_DREP, NULL, 0, &gctx,
                                          &out, &attrs, &exp2),
            SEC_E_UNSUPPORTED_FUNCTION,
            "a global entry that disables both versions refuses context creation");
    t->FreeCredentialsHandle(&global_cred);

    /* An IP-literal target skips SNI and takes the identity check through the verification
     * parameter (X509_VERIFY_PARAM_set1_ip_asc), not SSL_set1_host. IPv6 takes the same path. */
    CtxtHandle ipctx;
    memset(&ipctx, 0, sizeof ipctx);
    set_buf(&tok, SECBUFFER_EMPTY, NULL, 0);
    out.pBuffers = &tok;
    /* Cleared before the call so the assertion measures this call's setter use, not an earlier one. */
    if (fake_last_host)
        fake_last_host[0] = 0;
    CHECKHR(t->InitializeSecurityContextW(&cred, NULL, (SEC_WCHAR *)L"127.0.0.1",
                                          ISC_REQ_ALLOCATE_MEMORY, 0, SECURITY_NATIVE_DREP, NULL, 0,
                                          &ipctx, &out, &attrs, &exp2),
            SEC_I_CONTINUE_NEEDED, "ISC opens a context with an IPv4-literal target");
    CHECK(fake_last_ip && !strcmp(fake_last_ip, "127.0.0.1"),
          "the IPv4-literal target goes through X509_VERIFY_PARAM_set1_ip_asc");
    CHECK(fake_last_host && fake_last_host[0] == 0,
          "the IPv4-literal target is not passed to SSL_set1_host");
    if (tok.pvBuffer)
        t->FreeContextBuffer(tok.pvBuffer);
    t->DeleteSecurityContext(&ipctx);
    CtxtHandle ip6ctx;
    memset(&ip6ctx, 0, sizeof ip6ctx);
    set_buf(&tok, SECBUFFER_EMPTY, NULL, 0);
    out.pBuffers = &tok;
    CHECKHR(t->InitializeSecurityContextW(&cred, NULL, (SEC_WCHAR *)L"::1",
                                          ISC_REQ_ALLOCATE_MEMORY, 0, SECURITY_NATIVE_DREP, NULL, 0,
                                          &ip6ctx, &out, &attrs, &exp2),
            SEC_I_CONTINUE_NEEDED, "ISC opens an SNI-less context with an IPv6-literal target");
    CHECK(fake_last_ip && !strcmp(fake_last_ip, "::1"),
          "the IPv6-literal target goes through X509_VERIFY_PARAM_set1_ip_asc");
    if (tok.pvBuffer)
        t->FreeContextBuffer(tok.pvBuffer);
    t->DeleteSecurityContext(&ip6ctx);

    /* Without ISC_REQ_ALLOCATE_MEMORY the token goes into the caller's own SECBUFFER_TOKEN buffer,
     * which the provider must keep, not replace with NULL. */
    CtxtHandle bctx;
    unsigned char own[256];
    memset(&bctx, 0, sizeof bctx);
    memset(own, 0, sizeof own);
    set_buf(&tok, SECBUFFER_TOKEN, own, sizeof own);
    out.pBuffers = &tok;
    CHECKHR(t->InitializeSecurityContextW(&cred, NULL, (SEC_WCHAR *)L"example.com", 0, 0, SECURITY_NATIVE_DREP,
                                          NULL, 0, &bctx, &out, &attrs, &exp2),
            SEC_I_CONTINUE_NEEDED, "ISC writes the ClientHello into the caller's buffer");
    CHECK(tok.pvBuffer == own && tok.BufferType == SECBUFFER_TOKEN && tok.cbBuffer > 0 && tok.cbBuffer <= sizeof own,
          "the token is in the caller's buffer");
    t->DeleteSecurityContext(&bctx);

    SecPkgContext_StreamSizes sizes;
    memset(&sizes, 0, sizeof sizes);
    CHECKHR(t->QueryContextAttributesW(&ctx, SECPKG_ATTR_STREAM_SIZES, &sizes), SEC_E_OK, "STREAM_SIZES");
    CHECK(sizes.cbHeader == 5 && sizes.cbMaximumMessage >= 16384, "stream sizes usable");

    const char req[] = "GET / HTTP/1.1\r\nHost: example.com\r\n\r\n";
    DWORD n = (DWORD)sizeof req - 1;
    DWORD cap = sizes.cbHeader + n + sizes.cbTrailer;
    unsigned char *rec = calloc(1, cap);
    CHECK(rec != NULL, "the record buffer is allocated");
    if (!rec)
        return 1;
    SecBuffer sb[4];
    SecBufferDesc msg;
    set_buf(&sb[0], SECBUFFER_STREAM_HEADER, rec, sizes.cbHeader);
    set_buf(&sb[1], SECBUFFER_DATA, rec + sizes.cbHeader, n);
    set_buf(&sb[2], SECBUFFER_STREAM_TRAILER, rec + sizes.cbHeader + n, sizes.cbTrailer);
    set_buf(&sb[3], SECBUFFER_EMPTY, NULL, 0);
    msg.ulVersion = SECBUFFER_VERSION;
    msg.cBuffers = 4;
    msg.pBuffers = sb;
    memcpy(sb[1].pvBuffer, req, n);

    CHECKHR(t->EncryptMessage(&ctx, 0, &msg, 0), SEC_E_OK, "EncryptMessage");
    CHECK(sb[1].cbBuffer == n, "DATA keeps the plaintext length");
    CHECK(sb[0].cbBuffer == 5, "header is 5 bytes");
    CHECK(sb[2].cbBuffer == 17, "trailer holds the AEAD tag");
    CHECK(sb[0].cbBuffer + sb[1].cbBuffer + sb[2].cbBuffer == 5 + n + 17, "header + plain + trailer == record");
    CHECK(sb[1].pvBuffer == rec + 5, "DATA points after the header");

    /* Separate header/data/trailer buffers: each segment is written where the caller put it. */
    unsigned char hdr2[5], body2[sizeof req - 1], trl2[64];
    memcpy(body2, req, n);
    SecBuffer sb2[3];
    SecBufferDesc msg2;
    set_buf(&sb2[0], SECBUFFER_STREAM_HEADER, hdr2, sizeof hdr2);
    set_buf(&sb2[1], SECBUFFER_DATA, body2, n);
    set_buf(&sb2[2], SECBUFFER_STREAM_TRAILER, trl2, sizeof trl2);
    msg2.ulVersion = SECBUFFER_VERSION;
    msg2.cBuffers = 3;
    msg2.pBuffers = sb2;
    CHECKHR(t->EncryptMessage(&ctx, 0, &msg2, 0), SEC_E_OK, "EncryptMessage with separate buffers");
    CHECK(sb2[0].cbBuffer == 5 && sb2[1].cbBuffer == n && sb2[2].cbBuffer == 17,
          "each segment is written into its own buffer");
    unsigned char rec2[5 + sizeof req - 1 + 17];
    memcpy(rec2, hdr2, 5);
    memcpy(rec2 + 5, body2, n);
    memcpy(rec2 + 5 + n, trl2, 17);
    SecBuffer db2[4];
    SecBufferDesc dm2;
    set_buf(&db2[0], SECBUFFER_DATA, rec2, sizeof rec2);
    set_buf(&db2[1], SECBUFFER_EMPTY, NULL, 0);
    set_buf(&db2[2], SECBUFFER_EMPTY, NULL, 0);
    set_buf(&db2[3], SECBUFFER_EMPTY, NULL, 0);
    dm2.ulVersion = SECBUFFER_VERSION;
    dm2.cBuffers = 4;
    dm2.pBuffers = db2;
    DWORD qop2 = 0;
    CHECKHR(t->DecryptMessage(&ctx, &dm2, 0, &qop2), SEC_E_OK, "separate-buffer record decrypts");
    CHECK(db2[1].cbBuffer == n && !memcmp(db2[1].pvBuffer, req, n), "separate-buffer plaintext matches");

    /* Decrypt the record the way libcurl does and get the request back. */
    unsigned char *copy = malloc(5 + n + 17);
    memcpy(copy, rec, 5 + n + 17);
    SecBuffer db[4];
    SecBufferDesc dm;
    set_buf(&db[0], SECBUFFER_DATA, copy, 5 + n + 17);
    set_buf(&db[1], SECBUFFER_EMPTY, NULL, 0);
    set_buf(&db[2], SECBUFFER_EMPTY, NULL, 0);
    set_buf(&db[3], SECBUFFER_EMPTY, NULL, 0);
    dm.ulVersion = SECBUFFER_VERSION;
    dm.cBuffers = 4;
    dm.pBuffers = db;
    DWORD qop = 0xdeadbeef;
    CHECKHR(t->DecryptMessage(&ctx, &dm, 0, &qop), SEC_E_OK, "DecryptMessage");
    CHECK(db[1].BufferType == SECBUFFER_DATA && db[1].cbBuffer == n && !memcmp(db[1].pvBuffer, req, n),
          "decrypted DATA is the request");
    CHECK(qop == 0, "qop cleared");
    free(copy);

    /* A split record must come back INCOMPLETE_MESSAGE and then still complete. cbBuffer is in/out,
     * so the descriptor's sizes are restored first, exactly as libcurl builds a fresh descriptor for
     * every message. */
    sb[0].cbBuffer = sizes.cbHeader;
    sb[1].cbBuffer = n;
    sb[2].cbBuffer = sizes.cbTrailer;
    CHECKHR(t->EncryptMessage(&ctx, 0, &msg, 0), SEC_E_OK, "EncryptMessage (second record)");
    DWORD rec_len = 5 + n + 17;
    copy = malloc(rec_len);
    memcpy(copy, rec, rec_len);
    set_buf(&db[0], SECBUFFER_DATA, copy, rec_len / 2);
    set_buf(&db[1], SECBUFFER_EMPTY, NULL, 0);
    set_buf(&db[2], SECBUFFER_EMPTY, NULL, 0);
    set_buf(&db[3], SECBUFFER_EMPTY, NULL, 0);
    CHECKHR(t->DecryptMessage(&ctx, &dm, 0, &qop), SEC_E_INCOMPLETE_MESSAGE, "split record is incomplete");
    set_buf(&db[0], SECBUFFER_DATA, copy, rec_len);
    set_buf(&db[1], SECBUFFER_EMPTY, NULL, 0);
    CHECKHR(t->DecryptMessage(&ctx, &dm, 0, &qop), SEC_E_OK, "rest of the split record completes it");
    CHECK(db[1].BufferType == SECBUFFER_DATA && db[1].cbBuffer == n && !memcmp(db[1].pvBuffer, req, n),
          "split record decrypts to the request");
    free(copy);
    free(rec);

    /* Two complete records in one input buffer: the provider decrypts the first and reports the
     * second through SECBUFFER_EXTRA, which the caller resubmits. */
    const char req2[] = "GET /second HTTP/1.1\r\n\r\n";
    DWORD n2 = (DWORD)sizeof req2 - 1;
    unsigned char *r1 = calloc(1, sizes.cbHeader + n + sizes.cbTrailer);
    unsigned char *r2 = calloc(1, sizes.cbHeader + n2 + sizes.cbTrailer);
    CHECK(r1 && r2, "the two record buffers are allocated");
    if (!r1 || !r2) {
        free(r1);
        free(r2);
        return 1;
    }
    SecBuffer e1[3], e2[3];
    SecBufferDesc ed1, ed2;
    set_buf(&e1[0], SECBUFFER_STREAM_HEADER, r1, sizes.cbHeader);
    set_buf(&e1[1], SECBUFFER_DATA, r1 + sizes.cbHeader, n);
    set_buf(&e1[2], SECBUFFER_STREAM_TRAILER, r1 + sizes.cbHeader + n, sizes.cbTrailer);
    ed1.ulVersion = SECBUFFER_VERSION;
    ed1.cBuffers = 3;
    ed1.pBuffers = e1;
    memcpy(e1[1].pvBuffer, req, n);
    CHECKHR(t->EncryptMessage(&ctx, 0, &ed1, 0), SEC_E_OK, "EncryptMessage (record one)");
    set_buf(&e2[0], SECBUFFER_STREAM_HEADER, r2, sizes.cbHeader);
    set_buf(&e2[1], SECBUFFER_DATA, r2 + sizes.cbHeader, n2);
    set_buf(&e2[2], SECBUFFER_STREAM_TRAILER, r2 + sizes.cbHeader + n2, sizes.cbTrailer);
    ed2.ulVersion = SECBUFFER_VERSION;
    ed2.cBuffers = 3;
    ed2.pBuffers = e2;
    memcpy(e2[1].pvBuffer, req2, n2);
    CHECKHR(t->EncryptMessage(&ctx, 0, &ed2, 0), SEC_E_OK, "EncryptMessage (record two)");
    DWORD r1_len = e1[0].cbBuffer + e1[1].cbBuffer + e1[2].cbBuffer;
    DWORD r2_len = e2[0].cbBuffer + e2[1].cbBuffer + e2[2].cbBuffer;
    unsigned char *both = malloc(r1_len + r2_len);
    CHECK(both != NULL, "the combined two-record buffer is allocated");
    if (!both) {
        free(r1);
        free(r2);
        return 1;
    }
    memcpy(both, r1, r1_len);
    memcpy(both + r1_len, r2, r2_len);
    set_buf(&db[0], SECBUFFER_DATA, both, r1_len + r2_len);
    set_buf(&db[1], SECBUFFER_EMPTY, NULL, 0);
    set_buf(&db[2], SECBUFFER_EMPTY, NULL, 0);
    set_buf(&db[3], SECBUFFER_EMPTY, NULL, 0);
    CHECKHR(t->DecryptMessage(&ctx, &dm, 0, &qop), SEC_E_OK, "two records in one buffer: the first decrypts");
    CHECK(db[1].cbBuffer == n && !memcmp(db[1].pvBuffer, req, n), "the first record is the first request");
    CHECK(db[3].BufferType == SECBUFFER_EXTRA && db[3].cbBuffer == r2_len,
          "EXTRA reports exactly the second record");
    if (db[3].BufferType == SECBUFFER_EXTRA && db[3].cbBuffer == r2_len) {
        unsigned char *suffix = malloc(r2_len);
        CHECK(suffix != NULL, "the reported-suffix buffer is allocated");
        if (suffix) {
            memcpy(suffix, both + r1_len, r2_len);
            set_buf(&db[0], SECBUFFER_DATA, suffix, r2_len);
            set_buf(&db[1], SECBUFFER_EMPTY, NULL, 0);
            set_buf(&db[2], SECBUFFER_EMPTY, NULL, 0);
            set_buf(&db[3], SECBUFFER_EMPTY, NULL, 0);
            CHECKHR(t->DecryptMessage(&ctx, &dm, 0, &qop), SEC_E_OK, "the reported suffix decrypts");
            CHECK(db[1].cbBuffer == n2 && !memcmp(db[1].pvBuffer, req2, n2),
                  "the suffix is the second request");
            free(suffix);
        }
    }
    free(both);
    free(r1);
    free(r2);

    int *fwrites = (int *)(void *)GetProcAddress(ssl_lib, "fake_writes");
    CHECK(fwrites != NULL, "the fake exports its record counter");
    int writes_before = fwrites ? *fwrites : -1;

    unsigned char small[5 + 8];
    SecBuffer ssb[3];
    SecBufferDesc smsg;
    set_buf(&ssb[0], SECBUFFER_STREAM_HEADER, small, 5);
    set_buf(&ssb[1], SECBUFFER_DATA, small + 5, 8);
    set_buf(&ssb[2], SECBUFFER_STREAM_TRAILER, NULL, 0);
    smsg.ulVersion = SECBUFFER_VERSION;
    smsg.cBuffers = 3;
    smsg.pBuffers = ssb;
    memcpy(ssb[1].pvBuffer, "12345678", 8);
    CHECKHR(t->EncryptMessage(&ctx, 0, &smsg, 0), SEC_E_BUFFER_TOO_SMALL, "trailer-less message refused");
    CHECK(fwrites && *fwrites == writes_before, "the refused message committed no record");

    /* The same context and message with room for the trailer succeeds, and its record decrypts. */
    unsigned char hdr3[5], body3[8], trl3[64];
    memcpy(body3, "12345678", sizeof body3);
    SecBuffer ssb3[3];
    SecBufferDesc smsg3;
    set_buf(&ssb3[0], SECBUFFER_STREAM_HEADER, hdr3, sizeof hdr3);
    set_buf(&ssb3[1], SECBUFFER_DATA, body3, sizeof body3);
    set_buf(&ssb3[2], SECBUFFER_STREAM_TRAILER, trl3, sizeof trl3);
    smsg3.ulVersion = SECBUFFER_VERSION;
    smsg3.cBuffers = 3;
    smsg3.pBuffers = ssb3;
    CHECKHR(t->EncryptMessage(&ctx, 0, &smsg3, 0), SEC_E_OK, "the retry with trailer space succeeds");
    CHECK(fwrites && *fwrites == writes_before + 1, "the successful message committed one record");
    DWORD rec3_len = ssb3[0].cbBuffer + ssb3[1].cbBuffer + ssb3[2].cbBuffer;
    unsigned char *rec3 = malloc(rec3_len);
    CHECK(rec3 != NULL, "the retried record buffer is allocated");
    if (rec3) {
        memcpy(rec3, hdr3, ssb3[0].cbBuffer);
        memcpy(rec3 + ssb3[0].cbBuffer, body3, ssb3[1].cbBuffer);
        memcpy(rec3 + ssb3[0].cbBuffer + ssb3[1].cbBuffer, trl3, ssb3[2].cbBuffer);
        set_buf(&db[0], SECBUFFER_DATA, rec3, rec3_len);
        set_buf(&db[1], SECBUFFER_EMPTY, NULL, 0);
        set_buf(&db[2], SECBUFFER_EMPTY, NULL, 0);
        set_buf(&db[3], SECBUFFER_EMPTY, NULL, 0);
        CHECKHR(t->DecryptMessage(&ctx, &dm, 0, &qop), SEC_E_OK, "the retried record decrypts");
        CHECK(db[1].cbBuffer == sizeof body3 && !memcmp(db[1].pvBuffer, body3, sizeof body3),
              "the retried record decrypts to the retried plaintext");
        free(rec3);
    }

    /* A descriptor without the EXTRA slot must be refused, not written past. */
    unsigned char junk[64] = {0};
    SecBuffer few[3];
    SecBufferDesc fdesc;
    set_buf(&few[0], SECBUFFER_DATA, junk, sizeof junk);
    set_buf(&few[1], SECBUFFER_EMPTY, NULL, 0);
    set_buf(&few[2], SECBUFFER_EMPTY, NULL, 0);
    fdesc.ulVersion = SECBUFFER_VERSION;
    fdesc.cBuffers = 3;
    fdesc.pBuffers = few;
    CHECKHR(t->DecryptMessage(&ctx, &fdesc, 0, &qop), SEC_E_INVALID_PARAMETER,
            "3-buffer descriptor refused");

    CHECKHR(t->DeleteSecurityContext(&ctx), SEC_E_OK, "DeleteSecurityContext");
    CHECKHR(t->FreeCredentialsHandle(&cred), SEC_E_OK, "FreeCredentialsHandle");

    if (fails) {
        printf("schannel_probe: FAIL (%d)\n", fails);
        return 1;
    }
    printf("schannel_probe: ok\n");
    return 0;
}