/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef KM_TIME_H
#define KM_TIME_H
#include <sys/types.h>
struct timespec { time_t tv_sec; long long tv_nsec; };
#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC 1       /* from the start of the system: a change of the time does not move it */
#endif
