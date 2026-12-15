/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Find out how long a clock switch really took, from the RTC.
 *
 * Copyright (C) 2026 Michael "Techflash" Garofalo
 */
#ifndef __WII_RTCPHASE_H
#define __WII_RTCPHASE_H

#include <linux/types.h>

#ifdef CONFIG_RTC_CLASS
/* get the phase of the RTC's seconds, and its drift, ready for the first switch */
void wii_rtcphase_start(void);
/* wait for the correction of the last switch to finish, before another is started */
void wii_rtcphase_flush(void);
/* before the switch: find the phase of the RTC's seconds against our clock */
void wii_rtcphase_before(void);
/*
 * after it, where @est_lost_ns is what was added for the time it took: find
 * out how far off that was, and if the clock is behind, bring it forward, a
 * little later
 */
void wii_rtcphase_correct(u64 est_lost_ns);
#else
static inline void wii_rtcphase_start(void) { }
static inline void wii_rtcphase_flush(void) { }
static inline void wii_rtcphase_before(void) { }
static inline void wii_rtcphase_correct(u64 est_lost_ns) { }
#endif

#endif /* __WII_RTCPHASE_H */
