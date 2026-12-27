// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Nintendo Wii system clock scaling
 *
 * Copyright (C) 2026 Michael "Techflash" Garofalo
 *
 * The Broadway core runs at three times the system clock, so changing the
 * system clock (live, through MINI) is the only way to change the CPU
 * frequency.  Besides the stock clock, there are 162 MHz, and with newer MINI
 * 194.4 and 138.9 MHz.  Switching stops the CPU for a few dozen milliseconds,
 * so governors shouldn't do it more often than needed.
 */

#define pr_fmt(fmt)	"wii-cpufreq: " fmt

#include <linux/cpufreq.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/time64.h>
#include <linux/workqueue.h>

#include <asm/topology.h>
#include <asm/wii-pm.h>

/* the core runs at this multiple of the system clock */
#define WII_CPU_MULT	3

/* filled in at probe, the stock clock first, driver_data being the FX divider */
static struct cpufreq_frequency_table wii_freqs[WII_PM_CLK_MAX + 1];

static unsigned int wii_hz_to_khz(u32 sysclk_hz)
{
	return sysclk_hz / 1000 * WII_CPU_MULT;
}

static unsigned int wii_cpufreq_get(unsigned int cpu)
{
	return wii_hz_to_khz(wii_pm_clk_hz());
}

static u32 switch_fxdiv;
static int switch_ret;

static void wii_cpufreq_switch(struct work_struct *work)
{
	switch_ret = wii_pm_clk_switch(switch_fxdiv);
}
static DECLARE_WORK(switch_work, wii_cpufreq_switch);

/*
 * schedutil's thread is a deadline task, and the utilization of those doesn't
 * fade while idle, so the time spent here must not be counted as its own.
 */
static int wii_cpufreq_target(struct cpufreq_policy *policy, unsigned int index)
{
	switch_fxdiv = wii_freqs[index].driver_data;
	schedule_work(&switch_work);
	flush_work(&switch_work);
	return switch_ret;
}

static int wii_cpufreq_init(struct cpufreq_policy *policy)
{
	policy->cur = wii_cpufreq_get(policy->cpu);
	/*
	 * The switch stops everything for about 50 ms, and leaves the caches
	 * and branch predictors empty, which takes about as long to make up for.
	 */
	cpufreq_generic_init(policy, wii_freqs, 100 * NSEC_PER_MSEC);
	policy->transition_delay_us = 500 * USEC_PER_MSEC;
	return 0;
}

/* the platform's suspend can only be done at the stock clock */
static int wii_cpufreq_suspend(struct cpufreq_policy *policy)
{
	struct cpufreq_freqs freqs = {
		.policy = policy,
		.old = policy->cur,
		.new = wii_freqs[0].frequency,
	};
	int ret;

	if (freqs.old == freqs.new)
		return 0;

	cpufreq_freq_transition_begin(policy, &freqs);
	ret = wii_pm_clk_switch(0);
	cpufreq_freq_transition_end(policy, &freqs, ret);
	return ret;
}

static struct cpufreq_driver wii_cpufreq_driver = {
	.name		= "wii",
	.flags		= CPUFREQ_CONST_LOOPS,
	.verify		= cpufreq_generic_frequency_table_verify,
	.target_index	= wii_cpufreq_target,
	.get		= wii_cpufreq_get,
	.init		= wii_cpufreq_init,
	.suspend	= wii_cpufreq_suspend,
};

static int wii_cpufreq_probe(struct platform_device *pdev)
{
	struct wii_pm_clk_caps caps;
	unsigned int i;

	if (!wii_pm_clk_caps(&caps))
		return -ENODEV;

	for (i = 0; i < caps.num; i++) {
		wii_freqs[i].driver_data = caps.clk[i].fxdiv;
		wii_freqs[i].frequency = wii_hz_to_khz(caps.clk[i].hz);
	}
	wii_freqs[i].frequency = CPUFREQ_TABLE_END;

	/* utilization is measured in time, so the scheduler has to scale it */
	ppc_freq_ref = wii_freqs[0].frequency;

	return cpufreq_register_driver(&wii_cpufreq_driver);
}

static void wii_cpufreq_remove(struct platform_device *pdev)
{
	cpufreq_unregister_driver(&wii_cpufreq_driver);
}

static struct platform_driver wii_cpufreq_platform_driver = {
	.probe	= wii_cpufreq_probe,
	.remove	= wii_cpufreq_remove,
	.driver	= {
		.name = "wii-cpufreq",
	},
};
module_platform_driver(wii_cpufreq_platform_driver);

MODULE_DESCRIPTION("Nintendo Wii system clock scaling");
MODULE_AUTHOR("Michael Garofalo");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:wii-cpufreq");
