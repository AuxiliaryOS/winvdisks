; SPDX-License-Identifier: GPL-2.0-only
; void UkeUfsSmc(void *ctx, const uint64_t a[8], uint64_t r[4]);
; SMCCC 1.1: x0..x7 in, x0..x3 out. The secure world may change x4..x17, so r waits on the stack.
#include "ksarm64.h"

        TEXTAREA

        NESTED_ENTRY UkeUfsSmc
        PROLOG_SAVE_REG_PAIR fp, lr, #-32!
        str     x2, [sp, #16]
        mov     x9, x1
        ldp     x0, x1, [x9]
        ldp     x2, x3, [x9, #16]
        ldp     x4, x5, [x9, #32]
        ldp     x6, x7, [x9, #48]
        smc     #0
        ldr     x9, [sp, #16]
        stp     x0, x1, [x9]
        stp     x2, x3, [x9, #16]
        EPILOG_RESTORE_REG_PAIR fp, lr, #32!
        EPILOG_RETURN
        NESTED_END UkeUfsSmc

        END
