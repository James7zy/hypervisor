/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_TEST_ATOMIC_HOOK_H
#define HV_TEST_ATOMIC_HOOK_H

#include <types.h>

/* Set by a directed case: another pCPU's step, run once, right after the
 * next atomic load of the word at host_load_at. */
extern const volatile void *host_load_at;
void host_load_hook(void);
#define __atomic_load_n(p, order) __extension__ ({ \
    __typeof__(*(p)) val_ = __atomic_load_n(p, order); \
    if ((const volatile void *)(p) == host_load_at) { \
        host_load_at = NULL; \
        host_load_hook(); \
    } \
    val_; })

#endif /* HV_TEST_ATOMIC_HOOK_H */
