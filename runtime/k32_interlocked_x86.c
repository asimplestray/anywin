/* anywin runtime - kernel32 Interlocked functions for x86 (32-bit) programs.
 *
 * On x86 Windows these are real stdcall exports of kernel32 that an x86 program imports by name.
 * On x86-64 they are compiler intrinsics and kernel32 exports none of them, so this file is only in
 * the 32-bit runtime (SCOPED_SRCS32). Every operation is sequentially consistent. The functions return
 * the value Windows returns: the new value for Increment/Decrement, the initial value for Exchange,
 * ExchangeAdd and CompareExchange (the CompareExchange initial value is returned on success and on
 * failure alike). */
#include "aw.h"

#if !AW_X86
#error "k32_interlocked_x86.c is the 32-bit runtime's; the x86-64 runtime uses the compiler intrinsics"
#endif

API(kernel32, LONG, InterlockedIncrement, (LONG volatile *addend)) { return __atomic_add_fetch(addend, 1, __ATOMIC_SEQ_CST); }

API(kernel32, LONG, InterlockedDecrement, (LONG volatile *addend)) { return __atomic_sub_fetch(addend, 1, __ATOMIC_SEQ_CST); }

API(kernel32, LONG, InterlockedExchange, (LONG volatile *target, LONG value))
{
    return __atomic_exchange_n(target, value, __ATOMIC_SEQ_CST);
}

API(kernel32, LONG, InterlockedExchangeAdd, (LONG volatile *addend, LONG value))
{
    return __atomic_fetch_add(addend, value, __ATOMIC_SEQ_CST);
}

/* On failure the builtin stores the current value into `cmp`, so `cmp` is the initial value either way */
API(kernel32, LONG, InterlockedCompareExchange, (LONG volatile *dest, LONG exchange, LONG comperand))
{
    __atomic_compare_exchange_n(dest, &comperand, exchange, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return comperand;
}

API(kernel32, LONGLONG, InterlockedCompareExchange64, (LONGLONG volatile *dest, LONGLONG exchange, LONGLONG comperand))
{
    __atomic_compare_exchange_n(dest, &comperand, exchange, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return comperand;
}
