/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef KM_ASSERT_H
#define KM_ASSERT_H
#include <stdlib.h>
#undef assert
#define assert(c) ((c) ? (void)0 : abort())
#ifndef static_assert
#define static_assert _Static_assert
#endif
#endif
