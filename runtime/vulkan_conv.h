/* Win32 x86 <-> host i386 Vulkan structure conversion: descriptors (generated into vulkan_thunks.c by
 * tools/gen_vk_thunks.py) and the engine that interprets them (vulkan_conv32.c).  x86 only.
 *
 * A Win32 program lays out 64-bit members (uint64_t, VkDeviceSize, non-dispatchable handles, ...) on 8-byte
 * boundaries, the host's i386 libvulkan on 4.  Structures that hold such a member behind a 4-byte one, and
 * everything that embeds or points to them, differ in layout; the engine copies them between the two
 * layouts.  Direction 0 is Win32 -> host (arguments), direction 1 host -> Win32 (callback data); results
 * are copied back by vkc_out_post.  Structures whose layout and contents need no change are never copied:
 * the program's pointer goes to the host as it is. */
#ifndef VULKAN_CONV_H
#define VULKAN_CONV_H
#include <stdint.h>
#include <stddef.h>

enum { VKC_COPY, VKC_STRUCT, VKC_PTR, VKC_CHAIN };
#define VKC_F_CONST 1 /* PTR: the data it points to is read-only: never copied back */
#define VKC_NOLEN 0xffff

/* One member (or run of members) of a structure.  In a D structure the fields cover all of it; in a
 * structure that is only walked (same layout, but it holds pointers/pNext chains that may need
 * conversion) they are the walk members only and everything else is copied as it is. */
struct vkc_field {
    uint16_t woff, hoff; /* offset in the Win32 / host layout */
    uint16_t sub;        /* STRUCT, PTR: descriptor of the structure */
    uint16_t n;          /* COPY: bytes; STRUCT: array elements */
    uint16_t lenw, lenh; /* PTR: offset of the 32-bit element count member, or VKC_NOLEN for one element */
    uint8_t kind, flags;
    uint8_t cond;        /* PTR: 1 + index into vkc_conds, 0: always */
    uint8_t pad;
};
/* a pointer member that is only read when a selector member has one of the values */
struct vkc_cond {
    uint16_t woff, hoff; /* the 32-bit selector member */
    uint16_t n;
    int32_t vals[8];
};
#define VKC_D 1   /* the layouts differ (or contain something that does): convert member by member */
#define VKC_W 2   /* has pointers or a pNext chain that may need conversion */
#define VKC_BAD 4 /* cannot be converted: dropped from pNext chains */
#define VKC_CB 8  /* holds a callback: vkc_cb_fixup replaces it with a host-callable wrapper */
struct vkc_desc {
    uint16_t wsize, hsize;
    uint16_t first, nfields;
    uint8_t flags;
};

extern const struct vkc_desc vkc_descs[];
extern const struct vkc_field vkc_fields[];
extern const struct vkc_cond vkc_conds[];
extern const uint32_t vkc_stypes[]; /* sorted; vkc_descs[i] describes vkc_stypes[i] */
extern const int vkc_nstypes;

/* per-call scratch memory: a small inline block, then malloc'd blocks, all freed by vkc_done.  Data the host
 * writes through a writable pointer inside a read-only argument (VkPipelineCreationFeedback behind
 * VkPipelineCreationFeedbackCreateInfo) is copied back by vkc_done. */
struct vkc_arena {
    char *cur, *end;
    void *blocks;
    void *writeback; /* list of struct wb */
    int collect;
    uint64_t buf[512];
};
void vkc_init(struct vkc_arena *a);
void vkc_done(struct vkc_arena *a); /* after the host call: copies back what was recorded, frees */

/* input: n structures (descriptor index di) of the program -> host layout; the program's pointer when
 * nothing needs to change */
const void *vkc_in(struct vkc_arena *a, unsigned di, const void *win, size_t n);
/* output: the host structures to pass (the program's pointer when nothing needs to change) ... */
void *vkc_out_pre(struct vkc_arena *a, unsigned di, void *win, size_t n);
/* ... and, after the call, their results copied back */
void vkc_out_post(unsigned di, void *host, void *win, size_t n);
/* host layout -> Win32 layout (data the host hands to a callback) */
const void *vkc_to_win(struct vkc_arena *a, unsigned di, const void *host, size_t n);

/* called with the converted copy (direction 0) of a structure with VKC_CB; vulkan_x86.c */
void vkc_cb_fixup(uint32_t stype, void *host);

/* the descriptor of a structure type by sType (NULL when unknown) */
const struct vkc_desc *vkc_find(uint32_t stype);

/* VkAllocationCallbacks: the host-callable (cdecl) version of the program's (stdcall) callbacks; NULL
 * for NULL.  The result lives for the rest of the process. */
const void *aw_vk_alloc_conv(const void *win);
#endif
