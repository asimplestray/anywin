/* advapi32: security identifiers and security descriptors (self-contained, in-memory structures
 * with the x64 layouts), the current user name, and RegEnumKeyA over RegEnumKeyExA.
 * There is no access-check model: descriptors record owner and DACL for the program to read back,
 * which is what programs that create their own pipes or mutexes rely on. */
#include "aw.h"
#include "k32.h"
#include "net_resolv.h"
#include <errno.h>
#include <unistd.h>

#define ERR_INVALID_PARAMETER 87
#define ERR_INSUFFICIENT_BUFFER 122
#define SID_REVISION 1
#define SID_MAX_SUB_AUTHORITIES 15
#define SECURITY_DESCRIPTOR_REVISION 1
#define SE_OWNER_DEFAULTED 0x0002
#define SE_DACL_PRESENT 0x0004
#define SE_DACL_DEFAULTED 0x0008

LONG WINAPI __aw_advapi32_RegEnumKeyExA(HKEY hkey, DWORD index, LPSTR name, DWORD *cch_name, DWORD *reserved,
                                        LPSTR cls, DWORD *cch_cls, FILETIME *ft);

typedef struct {
    BYTE Revision, SubAuthorityCount;
    BYTE IdentifierAuthority[6];
    DWORD SubAuthority[]; /* SubAuthorityCount entries */
} SID_L;

/* SECURITY_DESCRIPTOR, x64: 40 bytes */
typedef struct {
    BYTE Revision, Sbz1;
    WORD Control;
    void *Owner, *Group, *Sacl, *Dacl;
} SD_L;

static DWORD fail(DWORD e)
{
    aw_set_last_error(e);
    return 0;
}

static DWORD sid_length(const SID_L *s)
{
    return s ? 8u + 4u * s->SubAuthorityCount : 0;
}

API(advapi32, BOOL, AllocateAndInitializeSid, (const BYTE *auth, BYTE count, DWORD s0, DWORD s1, DWORD s2, DWORD s3,
                                              DWORD s4, DWORD s5, DWORD s6, DWORD s7, void **out))
{
    if (!auth || !out || count > 8) {
        fail(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    SID_L *s = calloc(1, 8 + 4 * (size_t)(count ? count : 1));
    if (!s) {
        fail(8);
        return FALSE;
    }
    DWORD subs[8] = {s0, s1, s2, s3, s4, s5, s6, s7};
    s->Revision = SID_REVISION;
    s->SubAuthorityCount = count;
    memcpy(s->IdentifierAuthority, auth, 6);
    for (int i = 0; i < count; i++)
        s->SubAuthority[i] = subs[i];
    *out = s;
    return TRUE;
}

API(advapi32, void *, FreeSid, (void *sid))
{
    free(sid);
    return NULL;
}

API(advapi32, DWORD, GetLengthSid, (const void *sid)) { return sid_length(sid); }

API(advapi32, DWORD, GetSidLengthRequired, (BYTE count)) { return 8u + 4u * count; }

API(advapi32, BOOL, IsValidSid, (const void *sid))
{
    const SID_L *s = sid;
    return s && s->Revision == SID_REVISION && s->SubAuthorityCount <= SID_MAX_SUB_AUTHORITIES;
}

API(advapi32, DWORD *, GetSidSubAuthority, (void *sid, DWORD index))
{
    SID_L *s = sid;
    if (!s || index >= s->SubAuthorityCount)
        return NULL;
    return &s->SubAuthority[index];
}

API(advapi32, BYTE *, GetSidSubAuthorityCount, (void *sid)) { return sid ? &((SID_L *)sid)->SubAuthorityCount : NULL; }

API(advapi32, BYTE *, GetSidIdentifierAuthority, (void *sid))
{
    return sid ? ((SID_L *)sid)->IdentifierAuthority : NULL;
}

API(advapi32, BOOL, CopySid, (DWORD len, void *dst, const void *src))
{
    DWORD n = sid_length(src);
    if (!dst || !n)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    if (len < n)
        return fail(ERR_INSUFFICIENT_BUFFER), FALSE;
    memcpy(dst, src, n);
    return TRUE;
}

API(advapi32, BOOL, EqualSid, (const void *a, const void *b))
{
    DWORD n = sid_length(a);
    if (!n || n != sid_length(b))
        return FALSE;
    return memcmp(a, b, n) == 0;
}

API(advapi32, BOOL, InitializeSecurityDescriptor, (void *sd, DWORD rev))
{
    if (!sd || rev != SECURITY_DESCRIPTOR_REVISION)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    memset(sd, 0, sizeof(SD_L));
    ((SD_L *)sd)->Revision = SECURITY_DESCRIPTOR_REVISION;
    return TRUE;
}

API(advapi32, BOOL, SetSecurityDescriptorDacl, (void *sd, BOOL present, void *dacl, BOOL defaulted))
{
    SD_L *d = sd;
    if (!d || d->Revision != SECURITY_DESCRIPTOR_REVISION)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    d->Dacl = present ? dacl : NULL;
    d->Control = (WORD)((d->Control & ~(SE_DACL_PRESENT | SE_DACL_DEFAULTED)) |
                        (present ? SE_DACL_PRESENT : 0) | (defaulted ? SE_DACL_DEFAULTED : 0));
    return TRUE;
}

API(advapi32, BOOL, SetSecurityDescriptorOwner, (void *sd, void *owner, BOOL defaulted))
{
    SD_L *d = sd;
    if (!d || d->Revision != SECURITY_DESCRIPTOR_REVISION)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    d->Owner = owner;
    d->Control = (WORD)((d->Control & ~SE_OWNER_DEFAULTED) | (defaulted ? SE_OWNER_DEFAULTED : 0));
    return TRUE;
}

API(advapi32, BOOL, GetUserNameA, (char *buf, DWORD *size))
{
    if (!buf || !size)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    aw_passwd pw;
    const char *name = aw_getpwuid(getuid(), &pw) == 0 ? pw.name : getenv("USER");
    if (!name)
        name = getenv("LOGNAME");
    if (!name)
        name = "";
    DWORD need = (DWORD)strlen(name) + 1;
    if (*size < need) {
        *size = need;
        return fail(ERR_INSUFFICIENT_BUFFER), FALSE;
    }
    memcpy(buf, name, need);
    *size = need;
    return TRUE;
}

static char *sid_to_string(const SID_L *sid)
{
    if (!sid || sid->Revision != SID_REVISION || sid->SubAuthorityCount > SID_MAX_SUB_AUTHORITIES)
        return NULL;
    char *out = malloc(64 + 12 * (size_t)sid->SubAuthorityCount);
    if (!out)
        return NULL;
    uint64_t auth = 0;
    for (int i = 0; i < 6; i++)
        auth = (auth << 8) | sid->IdentifierAuthority[i];
    int n = sprintf(out, "S-%u-%llu", sid->Revision, (unsigned long long)auth);
    for (int i = 0; i < sid->SubAuthorityCount; i++)
        n += sprintf(out + n, "-%lu", (unsigned long)sid->SubAuthority[i]);
    return out;
}

API(advapi32, BOOL, ConvertSidToStringSidA, (const void *sid, char **out))
{
    if (!sid || !out)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    char *s = sid_to_string(sid);
    if (!s)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    *out = s;
    return TRUE;
}

API(advapi32, BOOL, ConvertSidToStringSidW, (const void *sid, WCHAR **out))
{
    if (!sid || !out)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    char *s = sid_to_string(sid);
    if (!s) {
        fail(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    *out = aw_u2w(s, -1);
    free(s);
    return *out != NULL;
}

API(advapi32, BOOL, OpenThreadToken, (void *thread, DWORD access, BOOL open_as_self, void **token))
{
    (void)thread;
    (void)access;
    (void)open_as_self;
    if (token)
        *token = NULL;
    aw_set_last_error(1008); /* ERROR_NO_TOKEN: no impersonation token on this thread */
    return FALSE;
}

API(advapi32, LONG, RegEnumKeyA, (HKEY hkey, DWORD index, LPSTR name, DWORD cch))
{
    DWORD n = cch;
    return __aw_advapi32_RegEnumKeyExA(hkey, index, name, &n, NULL, NULL, NULL, NULL);
}

/* ---- security descriptors of kernel objects ------------------------------------------------
 * There is no access-check model, as the file note says; a descriptor is a record the program can
 * read back. GetSecurityInfo builds a self-relative descriptor whose owner and group are the
 * effective user and whose DACL grants that user full access, so a caller that checks "may I use
 * this object/file" sees the same answer it would get for a file it created. SetSecurityInfo
 * accepts a descriptor and records nothing (there is nothing to enforce it with). */
#define ERROR_SUCCESS 0
#define ERR_INVALID_HANDLE 6
#define SE_SELF_RELATIVE 0x8000
#define SE_DACL_AUTO_INHERITED 0x0400
#define GENERIC_ALL 0x10000000u
#define FILE_ALL_ACCESS 0x001F01FFu
#define ACL_REVISION 2
#define ACCESS_ALLOWED_ACE_TYPE 0
#define ACCESS_DENIED_ACE_TYPE 1

static const SID_L *effective_user_sid(void)
{
    static struct {
        BYTE Revision, SubAuthorityCount;
        BYTE IdentifierAuthority[6];
        DWORD SubAuthority[4];
    } sid;
    static int ready;
    if (!ready) {
        sid.Revision = SID_REVISION;
        sid.SubAuthorityCount = 4;
        sid.IdentifierAuthority[5] = 5; /* SECURITY_NT_AUTHORITY */
        sid.SubAuthority[0] = 21;       /* SECURITY_NT_NON_UNIQUE */
        sid.SubAuthority[1] = (DWORD)geteuid();
        sid.SubAuthority[2] = (DWORD)getegid();
        sid.SubAuthority[3] = 1000;
        ready = 1;
    }
    return (const SID_L *)&sid;
}

/* One ACCESS_ALLOWED ACE for the user, in a 40-byte ACL. */
static void put_dacl(uint8_t *acl, const SID_L *sid, DWORD sidlen)
{
    acl[0] = ACL_REVISION;
    acl[1] = 0;
    *(WORD *)(acl + 2) = (WORD)(8 + 8 + sidlen);
    *(WORD *)(acl + 4) = 1;
    *(WORD *)(acl + 6) = 0;
    acl[8] = ACCESS_ALLOWED_ACE_TYPE;
    acl[9] = 0;
    *(WORD *)(acl + 10) = (WORD)(8 + sidlen);
    *(DWORD *)(acl + 12) = GENERIC_ALL | FILE_ALL_ACCESS;
    memcpy(acl + 16, sid, sidlen);
}

API(advapi32, DWORD, GetSecurityInfo,
    (HANDLE handle, int object_type, DWORD info, void **owner, void **group, void **dacl, void **sacl,
     void **sd_out))
{
    (void)object_type;
    if (!sd_out)
        return ERR_INVALID_PARAMETER;
    *sd_out = NULL;
    if (owner)
        *owner = NULL;
    if (group)
        *group = NULL;
    if (dacl)
        *dacl = NULL;
    if (sacl)
        *sacl = NULL;
    if (handle != (HANDLE)(intptr_t)-1 && handle != INVALID_HANDLE_VALUE && !aw_handle_object(handle))
        return ERR_INVALID_HANDLE;
    const SID_L *sid = effective_user_sid();
    DWORD sidlen = 8 + 4 * (DWORD)sid->SubAuthorityCount;
    DWORD aclsize = 8 + 8 + sidlen;
    DWORD size = 20 + sidlen + sidlen + aclsize;
    uint8_t *sd = calloc(1, size);
    if (!sd)
        return 8; /* ERROR_NOT_ENOUGH_MEMORY */
    sd[0] = SECURITY_DESCRIPTOR_REVISION;
    sd[1] = 0;
    WORD control = SE_SELF_RELATIVE | SE_DACL_PRESENT | SE_DACL_AUTO_INHERITED;
    memcpy(sd + 2, &control, 2);
    DWORD off_owner = 20, off_group = 20 + sidlen, off_dacl = 20 + sidlen + sidlen;
    memcpy(sd + 4, &off_owner, 4);
    memcpy(sd + 8, &off_group, 4);
    DWORD off_sacl = 0;
    memcpy(sd + 12, &off_sacl, 4);
    memcpy(sd + 16, &off_dacl, 4);
    memcpy(sd + off_owner, sid, sidlen);
    memcpy(sd + off_group, sid, sidlen);
    put_dacl(sd + off_dacl, sid, sidlen);
    if (owner && (info & 1))
        *owner = sd + off_owner;
    if (group && (info & 2))
        *group = sd + off_group;
    if (dacl && (info & 4))
        *dacl = sd + off_dacl;
    *sd_out = sd;
    return ERROR_SUCCESS;
}

API(advapi32, DWORD, SetSecurityInfo,
    (HANDLE handle, int object_type, DWORD info, const void *owner, const void *group, const void *dacl,
     const void *sacl))
{
    (void)object_type;
    (void)info;
    (void)owner;
    (void)group;
    (void)dacl;
    (void)sacl;
    if (handle != (HANDLE)(intptr_t)-1 && handle != INVALID_HANDLE_VALUE && !aw_handle_object(handle))
        return ERR_INVALID_HANDLE;
    return ERROR_SUCCESS;
}

/* EXPLICIT_ACCESS_A (x64): access mask, access mode, inheritance, then a TRUSTEE_A (pMultipleTrustee,
 * operation, form, type, ptstrName). The ACL is one block: header plus one ACE per entry. */
typedef struct {
    DWORD access, mode, inheritance;
    AW_PAD64(pad)
    void *multiple;
    DWORD operation, form, type;
    AW_PAD64(pad2)
    void *name;
} EXPLICIT_ACCESS_A_L;
_Static_assert(sizeof(EXPLICIT_ACCESS_A_L) == (AW_X86 ? 32 : 48), "EXPLICIT_ACCESS_A layout");

API(advapi32, DWORD, SetEntriesInAclA,
    (DWORD count, const EXPLICIT_ACCESS_A_L *entries, const void *old_acl, void **new_acl))
{
    (void)old_acl;
    if (!new_acl || (count && !entries))
        return ERR_INVALID_PARAMETER;
    *new_acl = NULL;
    DWORD size = 8, naces = 0;
    for (DWORD i = 0; i < count; i++) {
        const EXPLICIT_ACCESS_A_L *e = &entries[i];
        if (e->multiple || e->operation || e->form != 0 /* TRUSTEE_IS_SID */ || !e->name)
            return ERR_INVALID_PARAMETER;
        if (e->mode == 4) /* REVOKE_ACCESS: nothing to revoke from an ACL this function builds */
            continue;
        if (e->mode != 1 && e->mode != 2 && e->mode != 3) /* GRANT / SET / DENY */
            return ERR_INVALID_PARAMETER;
        const SID_L *sid = e->name;
        if (sid->Revision != SID_REVISION || sid->SubAuthorityCount > SID_MAX_SUB_AUTHORITIES)
            return 1337; /* ERROR_INVALID_SID */
        size += 8 + sid_length(sid);
        naces++;
    }
    if (size > 0xFFFF)
        return 1336; /* ERROR_INVALID_ACL */
    uint8_t *acl = calloc(1, size);
    if (!acl)
        return 8;
    acl[0] = ACL_REVISION;
    *(WORD *)(acl + 2) = (WORD)size;
    *(WORD *)(acl + 4) = (WORD)naces;
    DWORD off = 8;
    for (DWORD i = 0; i < count; i++) {
        const EXPLICIT_ACCESS_A_L *e = &entries[i];
        if (e->mode == 4)
            continue;
        const SID_L *sid = e->name;
        DWORD sidlen = sid_length(sid);
        acl[off + 0] = (uint8_t)(e->mode == 3 ? ACCESS_DENIED_ACE_TYPE : ACCESS_ALLOWED_ACE_TYPE);
        acl[off + 1] = (uint8_t)e->inheritance;
        *(WORD *)(acl + off + 2) = (WORD)(8 + sidlen);
        *(DWORD *)(acl + off + 4) = e->access;
        memcpy(acl + off + 8, sid, sidlen);
        off += 8 + sidlen;
    }
    *new_acl = acl;
    return ERROR_SUCCESS;
}
