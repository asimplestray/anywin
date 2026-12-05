/* ncrypt key handles, NCryptSignHash / NCryptVerifySignature / NCryptFreeObject, and
 * CryptAcquireCertificatePrivateKey over a certificate context carrying key properties.
 * The certificate context is built by the probe (the runtime has no certificate parser). */
#include <windows.h>
#include <wincrypt.h>
#include <bcrypt.h>
#include <ncrypt.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c) do { if (c) printf("ok %s\n", #c); else { printf("FAIL %s (line %d)\n", #c, __LINE__); fails++; } } while (0)

#ifndef NTE_BAD_SIGNATURE
#define NTE_BAD_SIGNATURE ((SECURITY_STATUS)0x80090006)
#endif

/* makes an ECDSA key pair with bcrypt and returns its private blob */
static BYTE *gen_blob(LPCWSTR alg, ULONG bits, ULONG *cb)
{
    BCRYPT_ALG_HANDLE a;
    BCRYPT_KEY_HANDLE k;
    BCryptOpenAlgorithmProvider(&a, alg, NULL, 0);
    BCryptGenerateKeyPair(a, &k, bits, 0);
    BCryptFinalizeKeyPair(k, 0);
    BCryptExportKey(k, NULL, BCRYPT_ECCPRIVATE_BLOB, NULL, 0, cb, 0);
    BYTE *b = malloc(*cb);
    BCryptExportKey(k, NULL, BCRYPT_ECCPRIVATE_BLOB, b, *cb, cb, 0);
    BCryptDestroyKey(k);
    BCryptCloseAlgorithmProvider(a, 0);
    return b;
}

static void test_curve(NCRYPT_PROV_HANDLE prov, LPCWSTR alg, ULONG bits, DWORD siglen)
{
    ULONG cb;
    BYTE *blob = gen_blob(alg, bits, &cb);
    NCRYPT_KEY_HANDLE key = 0;
    CHECK(NCryptImportKey(prov, 0, BCRYPT_ECCPRIVATE_BLOB, NULL, &key, blob, cb, 0) == ERROR_SUCCESS && key);
    CHECK(NCryptIsKeyHandle(key));
    BYTE hash[32];
    for (int i = 0; i < 32; i++) hash[i] = (BYTE)(i * 7 + 1);
    DWORD need = 0;
    CHECK(NCryptSignHash(key, NULL, hash, sizeof hash, NULL, 0, &need, 0) == ERROR_SUCCESS && need == siglen);
    BYTE sig[160];
    DWORD got = 0;
    CHECK(NCryptSignHash(key, NULL, hash, sizeof hash, sig, sizeof sig, &got, 0) == ERROR_SUCCESS && got == siglen);
    CHECK(NCryptVerifySignature(key, NULL, hash, sizeof hash, sig, got, 0) == ERROR_SUCCESS);
    hash[0] ^= 1;
    CHECK(NCryptVerifySignature(key, NULL, hash, sizeof hash, sig, got, 0) == NTE_BAD_SIGNATURE);
    hash[0] ^= 1;
    got = 0;
    CHECK(NCryptSignHash(key, NULL, hash, sizeof hash, sig, siglen - 1, &got, 0) == NTE_BUFFER_TOO_SMALL && got == siglen);
    CHECK(NCryptSignHash(key, NULL, hash, sizeof hash, sig, sizeof sig, NULL, 0) == NTE_INVALID_PARAMETER);
    CHECK(NCryptSignHash(key, NULL, NULL, 32, sig, sizeof sig, &got, 0) == NTE_INVALID_PARAMETER);
    CHECK(NCryptSignHash(key, NULL, hash, sizeof hash, sig, sizeof sig, &got, BCRYPT_PAD_PKCS1) == NTE_INVALID_PARAMETER);
    CHECK(NCryptSignHash(key, NULL, hash, sizeof hash, sig, sizeof sig, &got, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS);
    CHECK(NCryptFreeObject(key) == ERROR_SUCCESS);
    CHECK(!NCryptIsKeyHandle(key));
    CHECK(NCryptFreeObject(key) == NTE_INVALID_HANDLE);
    CHECK(NCryptSignHash(key, NULL, hash, sizeof hash, sig, sizeof sig, &got, 0) == NTE_INVALID_HANDLE);
    free(blob);
}

int main(void)
{
    NCRYPT_PROV_HANDLE prov = 0, bad = 0;
    CHECK(NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0) == ERROR_SUCCESS && prov);
    CHECK(NCryptOpenStorageProvider(&bad, L"No Such Provider", 0) != ERROR_SUCCESS);
    CHECK(NCryptFreeObject(0) == NTE_INVALID_HANDLE);
    CHECK(NCryptFreeObject(0x1234) == NTE_INVALID_HANDLE);

    test_curve(prov, BCRYPT_ECDSA_P256_ALGORITHM, 256, 64);
    test_curve(prov, BCRYPT_ECDSA_P384_ALGORITHM, 384, 96);
    test_curve(prov, BCRYPT_ECDSA_P521_ALGORITHM, 521, 132);

    /* import checks */
    NCRYPT_KEY_HANDLE k = 0;
    BYTE junk[8] = {0};
    CHECK(NCryptImportKey(prov, 0, BCRYPT_ECCPRIVATE_BLOB, NULL, &k, junk, sizeof junk, 0) == NTE_INVALID_PARAMETER);
    CHECK(NCryptImportKey(0x99, 0, BCRYPT_ECCPRIVATE_BLOB, NULL, &k, junk, sizeof junk, 0) == NTE_INVALID_HANDLE);

    /* certificate private keys */
    CERT_CONTEXT cert;
    memset(&cert, 0, sizeof cert);
    HCRYPTPROV_OR_NCRYPT_KEY_HANDLE hk = 0;
    DWORD spec = 0;
    BOOL callerfree = TRUE;
    SetLastError(0);
    CHECK(!CryptAcquireCertificatePrivateKey(&cert, CRYPT_ACQUIRE_ONLY_NCRYPT_KEY_FLAG, NULL, &hk, &spec, &callerfree));
    CHECK(GetLastError() == (DWORD)CRYPT_E_NO_KEY_PROPERTY);
    CHECK(!CryptAcquireCertificatePrivateKey(NULL, 0, NULL, &hk, &spec, &callerfree));

    ULONG cb;
    BYTE *blob = gen_blob(BCRYPT_ECDSA_P256_ALGORITHM, 256, &cb);
    NCRYPT_KEY_HANDLE nk = 0;
    CHECK(NCryptImportKey(prov, 0, BCRYPT_ECCPRIVATE_BLOB, NULL, &nk, blob, cb, 0) == ERROR_SUCCESS);
    free(blob);
    CHECK(CertSetCertificateContextProperty(&cert, CERT_NCRYPT_KEY_HANDLE_PROP_ID, 0, (const void *)nk));
    DWORD pcb = 0;
    NCRYPT_KEY_HANDLE back = 0;
    CHECK(CertGetCertificateContextProperty(&cert, CERT_NCRYPT_KEY_HANDLE_PROP_ID, NULL, &pcb) && pcb == sizeof back);
    CHECK(CertGetCertificateContextProperty(&cert, CERT_NCRYPT_KEY_HANDLE_PROP_ID, &back, &pcb) && back == nk);

    CHECK(CryptAcquireCertificatePrivateKey(&cert, CRYPT_ACQUIRE_ONLY_NCRYPT_KEY_FLAG, NULL, &hk, &spec, &callerfree));
    CHECK(hk == nk && spec == CERT_NCRYPT_KEY_SPEC && callerfree == FALSE);
    BYTE hash[32] = {1, 2, 3}, sig[64];
    DWORD got = 0;
    CHECK(NCryptSignHash(hk, NULL, hash, sizeof hash, sig, sizeof sig, &got, 0) == ERROR_SUCCESS && got == 64);
    hk = 0;
    CHECK(CryptAcquireCertificatePrivateKey(&cert, CRYPT_ACQUIRE_PREFER_NCRYPT_KEY_FLAG, NULL, &hk, &spec, &callerfree)
          && hk == nk && spec == CERT_NCRYPT_KEY_SPEC);
    hk = 0;
    SetLastError(0);
    CHECK(!CryptAcquireCertificatePrivateKey(&cert, 0, NULL, &hk, &spec, &callerfree)); /* only a CNG key is attached */
    CHECK(GetLastError() == (DWORD)NTE_BAD_KEYSET);

    /* a CryptoAPI provider attached to another context */
    CERT_CONTEXT cert2;
    memset(&cert2, 0, sizeof cert2);
    HCRYPTPROV hp = 0;
    CHECK(CryptAcquireContextW(&hp, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT));
    CHECK(CertSetCertificateContextProperty(&cert2, CERT_KEY_PROV_HANDLE_PROP_ID, CERT_STORE_NO_CRYPT_RELEASE_FLAG, (const void *)hp));
    CHECK(CryptAcquireCertificatePrivateKey(&cert2, 0, NULL, &hk, &spec, &callerfree) && hk == hp && spec == AT_KEYEXCHANGE
          && callerfree == FALSE);
    SetLastError(0);
    CHECK(!CryptAcquireCertificatePrivateKey(&cert2, CRYPT_ACQUIRE_ONLY_NCRYPT_KEY_FLAG, NULL, &hk, &spec, &callerfree));
    CHECK(GetLastError() == (DWORD)NTE_BAD_KEYSET);
    CHECK(CertSetCertificateContextProperty(&cert2, CERT_KEY_PROV_HANDLE_PROP_ID, 0, NULL)); /* delete */
    SetLastError(0);
    CHECK(!CryptAcquireCertificatePrivateKey(&cert2, 0, NULL, &hk, &spec, &callerfree));
    CHECK(GetLastError() == (DWORD)CRYPT_E_NO_KEY_PROPERTY);
    CryptReleaseContext(hp, 0);

    /* key provider information naming a container: there is no key store to open it from */
    CRYPT_KEY_PROV_INFO pi;
    memset(&pi, 0, sizeof pi);
    pi.pwszContainerName = L"SomeContainer";
    pi.pwszProvName = MS_ENHANCED_PROV_W;
    pi.dwProvType = PROV_RSA_FULL;
    pi.dwKeySpec = AT_SIGNATURE;
    CHECK(CertSetCertificateContextProperty(&cert2, CERT_KEY_PROV_INFO_PROP_ID, 0, &pi));
    BYTE pibuf[512];
    pcb = sizeof pibuf;
    CHECK(CertGetCertificateContextProperty(&cert2, CERT_KEY_PROV_INFO_PROP_ID, pibuf, &pcb));
    CRYPT_KEY_PROV_INFO *gp = (CRYPT_KEY_PROV_INFO *)pibuf;
    CHECK(!wcscmp(gp->pwszContainerName, L"SomeContainer") && !wcscmp(gp->pwszProvName, MS_ENHANCED_PROV_W)
          && gp->dwKeySpec == AT_SIGNATURE && (BYTE *)gp->pwszContainerName >= pibuf
          && (BYTE *)gp->pwszContainerName < pibuf + pcb);
    SetLastError(0);
    CHECK(!CryptAcquireCertificatePrivateKey(&cert2, CRYPT_ACQUIRE_USE_PROV_INFO_FLAG, NULL, &hk, &spec, &callerfree));
    CHECK(GetLastError() == (DWORD)NTE_BAD_KEYSET);

    CHECK(NCryptFreeObject(nk) == ERROR_SUCCESS);
    CHECK(NCryptFreeObject(prov) == ERROR_SUCCESS);
    CHECK(NCryptFreeObject(prov) == NTE_INVALID_HANDLE);
    printf("ncrypt_probe: %s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
