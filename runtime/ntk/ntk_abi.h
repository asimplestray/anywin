/* Shared ABI between a translated driver and the runtime kernel shim
 * (runtime/ntk). The driver was built against the Windows definitions of
 * these structures; the shim defines the same layout in kernel space. One
 * header keeps the two honest.
 *
 * The DRIVER_OBJECT layout below is the real x86-64 WDM layout: a translated
 * driver reaches only the fields its object code touches, and the shim zeroes
 * the rest. Windows x64 pointers are 8 bytes, matching Linux 64-bit. */
#ifndef NTK_ABI_H
#define NTK_ABI_H

#ifdef _WIN32
#define NTKAPI __declspec(dllimport)
#else
/* the shim side: every entry point keeps the Microsoft x64 convention, the
 * translated code calls it with it; the variadic pair (DbgPrint, DbgPrintEx)
 * is implemented in assembly (ntk_ms.S), the rest are ms_abi C */
#define NTKAPI __attribute__((ms_abi))
#endif

/* fixed widths: unsigned long is 8 bytes on Linux and 4 on Windows, and
 * the WDM field offsets below are part of the ABI */
typedef int LONG;
typedef unsigned int ULONG;
typedef unsigned char UCHAR;
typedef unsigned short USHORT;
typedef void *PVOID;
typedef char CHAR_, *PCHAR_;
typedef const char *PCSZ;
typedef unsigned long long ULONG64;
typedef int NTSTATUS;
typedef unsigned short WCHAR_;
typedef WCHAR_ *PWSTR;
typedef const WCHAR_ *PCWSTR;

typedef enum _POOL_TYPE {
    NonPagedPool = 0,
    PagedPool = 1,
    NonPagedPoolNx = 512,
} POOL_TYPE;

typedef struct _UNICODE_STRING {
    USHORT Length;        /* bytes, without the terminator */
    USHORT MaximumLength; /* bytes, including room for the terminator */
    PWSTR Buffer;
} UNICODE_STRING, *PUNICODE_STRING;

typedef struct _ANSI_STRING {
    USHORT Length;        /* bytes, without the terminator */
    USHORT MaximumLength; /* bytes, including room for the terminator */
    char *Buffer;
} ANSI_STRING, *PANSI_STRING;

typedef struct _LARGE_INTEGER {
    union {
        struct { ULONG LowPart; LONG HighPart; };
        long long QuadPart;
    };
} LARGE_INTEGER;

/* the real x86-64 WDM offsets (see the comment above) */
/* the shim calls back into driver code (DriverUnload and the entry point),
 * which is Microsoft x64; the pointer types carry the convention so the shim
 * calls through them with rcx/rdx and the 32-byte shadow space */
#ifdef _WIN32
#define NTWCALL /* mingw's default convention is the Microsoft one */
#else
#define NTWCALL __attribute__((ms_abi))
#endif
typedef NTWCALL void (*PDRIVER_UNLOAD)(void *);
typedef NTWCALL void (*PDRIVER_STARTIO)(void *, void *);
typedef NTWCALL void (*PDRIVER_INIT)(void *, void *);

typedef struct _DRIVER_OBJECT {
    USHORT Type;                  /* +0x00 */
    USHORT Size;                  /* +0x02 */
    void *DeviceObject;           /* +0x08 */
    ULONG Flags;                  /* +0x10 */
    ULONG pad;                    /* +0x14 */
    void *DriverStart;            /* +0x18 */
    ULONG DriverSize;             /* +0x20 */
    void *DriverSection;          /* +0x28 */
    void *DriverExtension;        /* +0x30 */
    UNICODE_STRING DriverName;    /* +0x38 */
    const WCHAR_ *HardwareDatabase; /* +0x48 */
    void *FastIoDispatch;         /* +0x50 */
    PDRIVER_INIT DriverInit;      /* +0x58 */
    PDRIVER_STARTIO DriverStartIo; /* +0x60 */
    PDRIVER_UNLOAD DriverUnload; /* +0x68 */
    /* the dispatch table the driver fills (IRP_MJ_* handlers). It is part
     * of the Windows layout and drivers write it unconditionally: without
     * it those stores run past the object and corrupt shim globals (seen:
     * clang placed awnt_driver_live at +0xe0, gcc did not - same code,
     * different victim). */
    void *MajorFunction[28];      /* +0x70, MS x64 size 0x150 */
} DRIVER_OBJECT, *PDRIVER_OBJECT;

#define STATUS_SUCCESS             ((NTSTATUS)0)
#define STATUS_UNSUCCESSFUL        ((NTSTATUS)0xC0000001L)
#define STATUS_INSUFFICIENT_RES    ((NTSTATUS)0xC000009AL)
#define STATUS_OBJECT_NAME_COLLISION ((NTSTATUS)0xC0000035L)
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xC0000034L)

/* MmMapIoSpace cache types (the ones drivers actually use) */
#define MmNonCached       0
#define MmCached          1
#define MmWriteCombined   0x8

/* BUS_DATA_TYPE: only PCIConfiguration is implemented. The WDK enumerates
 * ConfigurationSpace=0, Cmos, EisaConfiguration, Pos, Cbus, PCIConfiguration=5
 * (the value 2 belongs to EisaConfiguration). */
#define PCIConfiguration  5

/* DEVICE_OBJECT, the fields a translated driver may touch early (create,
 * flags, extension, the back-pointer to its driver). The x86-64 WDM layout:
 * the shim zeroes what it does not initialize. */
typedef struct _DEVICE_OBJECT {
    unsigned short Type;          /* +0x00 */
    unsigned short Size;          /* +0x02 */
    int ReferenceCount;           /* +0x04 */
    PDRIVER_OBJECT DriverObject;  /* +0x08 */
    void *NextDevice;             /* +0x10 */
    void *AttachedDevice;         /* +0x18 */
    void *CurrentIrp;             /* +0x20 */
    void *Timer;                  /* +0x28 */
    ULONG Flags;                  /* +0x30 */
    ULONG Characteristics;        /* +0x34 */
    void *Vpb;                    /* +0x38 */
    void *DeviceExtension;        /* +0x40 */
    int DeviceType;               /* +0x48 */
    int StackSize;                /* +0x4c */
    /* the rest of the Windows x64 layout (the object is 0x1b8 bytes
     * there): drivers clear flags and write state anywhere inside it, so
     * the shim keeps the object MS-sized and every driver write stays
     * inside the allocation instead of running into shim globals */
    unsigned char reserved_ms_tail[0x1b8 - 0x50];
} DEVICE_OBJECT, *PDEVICE_OBJECT;

#define DO_DEVICE_INITIALIZING  0x80UL
#define DO_BUFFERED_IO          0x4UL
#define DO_DIRECT_IO            0x10UL
#define IO_TYPE_DEVICE          3
#define FILE_DEVICE_UNKNOWN     0x00000022

/* the C exception personality the Windows runtime links with everything: the
 * shim binds the name so the module loads; see the implementation for what
 * the kernel side can and cannot deliver for it */
typedef NTWCALL long (*__C_SEH_DISPATCH)(void *);

/* ntoskrnl functions the runtime shim implements. On Windows x64 the calling
 * convention of these is the native one; the shim compiles matching ms_abi
 * wrappers. */
NTKAPI
NTSTATUS DbgPrint(const char *fmt, ...);
NTKAPI
NTSTATUS DbgPrintEx(unsigned long compid, unsigned long level, const char *fmt, ...);
NTKAPI
void *ExAllocatePoolWithTag(int pooltype, unsigned long long nbytes, unsigned long tag);
NTKAPI
void ExFreePoolWithTag(void *p, unsigned long tag);
NTKAPI
void RtlInitUnicodeString(PUNICODE_STRING s, PCWSTR src);
NTKAPI
void RtlInitAnsiString(PANSI_STRING s, const char *src);
NTKAPI
void KeQuerySystemTime(LARGE_INTEGER *out);
NTKAPI
void *MmMapIoSpace(LARGE_INTEGER phys, ULONG64 nbytes, ULONG cache);
NTKAPI
void MmUnmapIoSpace(void *base, ULONG64 nbytes);
NTKAPI
NTSTATUS IoCreateDevice(void *DriverObject, ULONG extsize, PUNICODE_STRING name,
                        int devtype, ULONG devchars, int exclusive, void **out);
NTKAPI
void IoDeleteDevice(void *device);
NTKAPI
NTSTATUS IoCreateSymbolicLink(PUNICODE_STRING link, PUNICODE_STRING target);
NTKAPI
NTSTATUS IoDeleteSymbolicLink(PUNICODE_STRING link);
NTKAPI
void IofCompleteRequest(void *irp, int boost);
NTKAPI
void KeBugCheckEx(ULONG code, ULONG64 a1, ULONG64 a2, ULONG64 a3, ULONG64 a4);
NTKAPI
long __C_specific_handler(void *exception_record, void *frame, void *context,
                          __C_SEH_DISPATCH dispatcher);
NTKAPI
ULONG HalGetBusDataByOffset(int bustype, ULONG bus, ULONG slot, void *buf,
                            ULONG off, ULONG len);
NTKAPI
ULONG HalSetBusDataByOffset(int bustype, ULONG bus, ULONG slot, void *buf,
                            ULONG off, ULONG len);

#endif /* NTK_ABI_H */
