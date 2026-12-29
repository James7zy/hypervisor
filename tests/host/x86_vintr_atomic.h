/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_TEST_X86_VINTR_ATOMIC_H
#define HV_TEST_X86_VINTR_ATOMIC_H

/* x86_vintr_test.c, included first in every file it links: before each
 * atomic access to what two pCPUs share there, the other pCPU may run
 * (vt_point), and a store that is not SEQ_CST stays in its pCPU's store
 * buffer until that pCPU's next locked instruction, as TSO allows. */
#include <types.h>

void vt_point(const volatile void *p, const char *file);
bool vt_defer(volatile void *p, u64 v, u32 size, const char *file);
void vt_flush(void);
bool vt_own(const volatile void *p, u64 *v);

#define __atomic_load_n(p, o) __extension__ ({ \
    u64 own_; \
    vt_point((p), __FILE__); \
    vt_own((p), &own_) ? (__typeof__(*(p)))own_ : __atomic_load_n(p, o); })
#define __atomic_store_n(p, v, o) __extension__ ({ \
    __typeof__(*(p)) new_ = (v); \
    vt_point((p), __FILE__); \
    if ((o) == __ATOMIC_SEQ_CST || !vt_defer((p), (u64)new_, sizeof(*(p)), __FILE__)) { \
        vt_flush(); \
        __atomic_store_n(p, new_, o); \
    } })
#define __atomic_exchange_n(p, v, o) __extension__ ({ \
    vt_point((p), __FILE__); \
    vt_flush(); \
    __atomic_exchange_n(p, v, o); })
#define __atomic_compare_exchange_n(p, e, v, w, s, f) __extension__ ({ \
    vt_point((p), __FILE__); \
    vt_flush(); \
    __atomic_compare_exchange_n(p, e, v, w, s, f); })

#endif /* HV_TEST_X86_VINTR_ATOMIC_H */
