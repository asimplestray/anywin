/* kernel32 CONTEXT and XSTATE helpers: GetEnabledXStateFeatures, InitializeContext, InitializeContext2,
 * Get/SetXStateFeaturesMask and LocateXStateFeature (both architectures).
 *
 * The runtime saves only the legacy x87 and SSE state in a CONTEXT, so the enabled feature set is
 * XSTATE_LEGACY (x87 | SSE, 0x3). A request for CONTEXT_XSTATE (bit 0x40) or for any feature beyond
 * the legacy ones fails with ERROR_NOT_SUPPORTED (50). The CONTEXT layout is the one the runtime
 * already uses: x64 ContextFlags at 0x30, size 0x4d0; x86 ContextFlags at 0, size 0x2cc (seh_x86.c). */
#include "aw.h"

#define XSTATE_LEGACY 0x3ull
#define CONTEXT_XSTATE_BIT 0x40u
#define ERR_INVALID_PARAMETER 87
#define ERR_INSUFFICIENT_BUFFER 122
#define ERR_NOT_SUPPORTED 50

#if AW_X86
#define CTX_SIZE 0x2cc
#define CTX_FLAGS_OFF 0x00
#else
#define CTX_SIZE 0x4d0
#define CTX_FLAGS_OFF 0x30
#endif
/* the length a caller must offer: the context plus room to align its start to 16 bytes */
#define CTX_REQUIRED (CTX_SIZE + 15)

API(kernel32, DWORD64, GetEnabledXStateFeatures, (void))
{
    return XSTATE_LEGACY;
}

/* Shared by InitializeContext and InitializeContext2: the context starts at the first 16-byte boundary
 * of buffer, and *length must cover the padding plus the context. A failed call reports the length
 * that always suffices. */
static BOOL init_context(void *buffer, DWORD flags, void **ctx, DWORD *length)
{
    if (!ctx || !length) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    if (flags & CONTEXT_XSTATE_BIT) {
        aw_set_last_error(ERR_NOT_SUPPORTED);
        return FALSE;
    }
    uintptr_t pad = buffer ? (-(uintptr_t)buffer) & 15 : 0;
    if (!buffer || *length < pad + CTX_SIZE) {
        *length = CTX_REQUIRED;
        aw_set_last_error(ERR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    unsigned char *c = (unsigned char *)buffer + pad;
    memset(c, 0, CTX_SIZE);
    memcpy(c + CTX_FLAGS_OFF, &flags, sizeof flags);
    *ctx = c;
    aw_set_last_error(0);
    return TRUE;
}

API(kernel32, BOOL, InitializeContext, (void *buffer, DWORD flags, void **ctx, DWORD *length))
{
    return init_context(buffer, flags, ctx, length);
}

API(kernel32, BOOL, InitializeContext2, (void *buffer, DWORD flags, void **ctx, DWORD *length, DWORD64 compaction))
{
    if (compaction & ~XSTATE_LEGACY) {
        aw_set_last_error(ERR_NOT_SUPPORTED);
        return FALSE;
    }
    return init_context(buffer, flags, ctx, length);
}

API(kernel32, BOOL, SetXStateFeaturesMask, (void *ctx, DWORD64 mask))
{
    if (!ctx) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    if (mask & ~XSTATE_LEGACY) {
        aw_set_last_error(ERR_NOT_SUPPORTED);
        return FALSE;
    }
    aw_set_last_error(0);
    return TRUE;
}

API(kernel32, BOOL, GetXStateFeaturesMask, (void *ctx, DWORD64 *mask))
{
    if (!ctx || !mask) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    *mask = XSTATE_LEGACY;
    aw_set_last_error(0);
    return TRUE;
}

API(kernel32, void *, LocateXStateFeature, (void *ctx, DWORD feature, DWORD *length))
{
    (void)ctx;
    (void)feature;
    if (length)
        *length = 0;
    aw_set_last_error(ERR_NOT_SUPPORTED); /* no feature beyond the legacy state is stored in a context */
    return NULL;
}
