/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Nintendo Wii power management using the "MINI" Starlet firmware
 *
 * Copyright (C) 2026 Michael "Techflash" Garofalo
 */
#ifndef _ASM_POWERPC_WII_PM_H
#define _ASM_POWERPC_WII_PM_H

#include <linux/errno.h>
#include <linux/types.h>

/* the clocks that the system clock can be switched between, in Hz */
struct wii_pm_clk_caps {
	u32 stock_hz;
	u32 low_fxdiv;	/* IPC_MINI_PM_DIV_*, what wii_pm_clk_switch() takes */
	u32 low_hz;
};

#ifdef CONFIG_WII_PM
/* false if the system clock can't be changed */
bool wii_pm_clk_caps(struct wii_pm_clk_caps *caps);

/* the system clock now, in Hz */
u32 wii_pm_clk_hz(void);

/*
 * Switch the system clock live, to the stock clock if fxdiv is 0, or else the
 * low one from wii_pm_clk_caps().  Broadway is stopped for a good part of a
 * second, and nothing may write to MEM1 meanwhile, so this is only for the
 * cpufreq driver, which tells everything that cares first.  Can sleep.
 */
int wii_pm_clk_switch(u32 fxdiv);

/* while anything needs MEM1 to be untouched for good, switching is refused */
void wii_pm_clk_inhibit_get(void);
void wii_pm_clk_inhibit_put(void);
#else
static inline bool wii_pm_clk_caps(struct wii_pm_clk_caps *caps) { return false; }
static inline u32 wii_pm_clk_hz(void) { return 0; }
static inline int wii_pm_clk_switch(u32 fxdiv) { return -ENODEV; }
static inline void wii_pm_clk_inhibit_get(void) { }
static inline void wii_pm_clk_inhibit_put(void) { }
#endif

#endif /* _ASM_POWERPC_WII_PM_H */
