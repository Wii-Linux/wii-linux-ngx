// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Nintendo Wii power management using the "MINI" Starlet firmware
 *
 * Copyright (C) 2026 Michael "Techflash" Garofalo
 *
 * To suspend, Broadway asks Starlet over IPC to put the system into its idle
 * state.  Starlet holds Broadway (and most of the rest of the system) in
 * reset/clock-gated/power-gated, keeps the memory alive, waits for a wake
 * event, and then restarts Broadway at a physical address that is part of the
 * request.  That address is the PowerPC cpuoff resume code, which restores
 * everything that Linux expects, and execution continues as if the suspend
 * call just returned.
 *
 * Changing the system clock live works the same way, except that only
 * Broadway is held, and it is restarted right away at the new clock.
 */

#define pr_fmt(fmt)	"wii-pm: " fmt

#include <linux/atomic.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/platform_device.h>
#include <linux/suspend.h>
#include <linux/timekeeping.h>

#include <asm/cpuoff.h>
#include <asm/hlwd-ipc.h>
#include <asm/hlwd-ipc-mini.h>
#include <asm/machdep.h>
#include <asm/time.h>
#include <asm/wii-pm.h>

#include "flipper-pic.h"
#include "hlwd-pic.h"
#include "wii-rtcphase.h"

#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX	"wii_pm."

/*
 * The fan GPIO is switched off by MINI during suspend unless asked otherwise.
 * Left in suspend for long without the fan, the console can be damaged by
 * heat (same as what hapened with the official IOS standby code), so ask MINI
 * to keep the fan on unless the user explicitly says not to.
 */
static bool fan_on_suspend = true;
module_param(fan_on_suspend, bool, 0644);
MODULE_PARM_DESC(fan_on_suspend, "Keep the fan running while suspended (default: Y)");

/* MINI hashes MEM1 either side of a clock switch, and panics if it changed */
static bool verify_mem1;
module_param(verify_mem1, bool, 0644);
MODULE_PARM_DESC(verify_mem1, "Have MINI verify MEM1 around a clock switch (default: N)");

/* how long to wait for Starlet to take us down once it has the request */
#define PM_ENTER_WAIT_MS	5000

/*
 * MAJOR bumps are ABI-breaking for some existing functionality, MINOR bumps
 * only introduce new functionality, fix bugs, or have otherwise non-breaking
 * changes to existing functionality.  We can still use the firmware on a
 * yet-unsupported minor revision, but not on a yet-unsupported major revision.
 */
#define PM_MAX_SUPPORTED_VER_MAJOR 1
#define PM_MAX_SUPPORTED_VER_MINOR 7
/* first minor version that knows IPC_MINI_PM_WAKE_USB */
#define PM_USB_WAKE_VER_MINOR 5
/* first minor version that knows IPC_MINI_CODE_PM_CLK_SWITCH */
#define PM_CLK_SWITCH_VER_MINOR 6
/*
 * first minor version that can switch to more than 162 MHz, and which wants each
 * clock trained, and says which ones are
 */
#define PM_CLK_TRAINED_VER_MINOR 7

#define PM_STOCK_SYSCLK_HZ	243000000
/* the timebase runs at a quarter of the system clock */
#define PM_SYSCLK_TO_TB(hz)	((hz) / 4)
/* what MINI's estimate of the time a clock switch takes can be at most */
#define PM_CLK_LOST_MAX_US	5000000

#define HW_AIPPROT 0x0d800070
/*
 * If 0, DI, SI, EXI, and AI appear in their legacy Flipper positions, but
 * Broadway is able to boot from EXI.  As such, MINI clears this bit during
 * boot, including resume.
 *
 * If 1, these blocks appear in their modern Hollywood positions, but Broadway
 * is unable to boot from EXI.  We don't care about the ability to boot from
 * EXI after we've already booted, so we set this after resume.  MINI will
 * clear it once again if we go to suspend again.
 */
#define AIPPROT_ENAHBIOPI BIT(0)

static bool pm_supported;
static bool downclock_supported;
static bool usb_wake_supported;
static bool clk_switch_supported;
static u16 cur_ver_major, cur_ver_minor;
/* the clock now, 0 for stock */
static u32 cur_fxdiv;
/* what MINI knows of, older ones only the first two */
static const u32 all_fxdivs[WII_PM_CLK_MAX] = {
	IPC_MINI_PM_DIV_STOCK, IPC_MINI_PM_DIV_162MHZ,
	IPC_MINI_PM_DIV_194MHZ, IPC_MINI_PM_DIV_138MHZ,
};
/* what can be switched between here, the stock clock first */
static u32 clk_fxdivs[WII_PM_CLK_MAX];
static unsigned int num_clks;
static atomic_t clk_inhibit = ATOMIC_INIT(0);

struct wii_pm_req {
	const char *name;
	u32 code;
	u32 tag;
	u32 args[4];
	u32 __iomem *kick;	/* doorbell */
	u32 kick_val;
	u32 wait_tb;		/* how long to wait for it to work, in timebase ticks */
};

/* the system clock that an FX divider gives, 0 if it isn't one */
static u32 wii_pm_fxdiv_hz(u32 fxdiv)
{
	switch (fxdiv) {
	case IPC_MINI_PM_DIV_STOCK: return PM_STOCK_SYSCLK_HZ;
	case IPC_MINI_PM_DIV_194MHZ: return 194400000;
	case IPC_MINI_PM_DIV_162MHZ: return 162000000;
	case IPC_MINI_PM_DIV_138MHZ: return 138857142;
	case IPC_MINI_PM_DIV_121MHZ: return 121500000;
	case IPC_MINI_PM_DIV_97MHZ: return 97200000;
	case IPC_MINI_PM_DIV_81MHZ: return 81000000;
	case IPC_MINI_PM_DIV_54MHZ: return 54000000;
	default: return 0;
	}
}

static int wii_pm_query(void)
{
	struct ipc_request_mini req;
	u32 trained = ~0;
	unsigned int i, num;
	int ret;

	if (ipc_get_flavor() != IPC_FLAVOR_MINI)
		return -ENODEV;

	ret = ipc_exchange_mini(&req, IPC_MINI_CODE_PM_SUPP, 3, 1, 0);
	if (ret) {
		/* older MINI builds don't know the request, and never answer it */
		pr_err("this MINI version has no power management support, disabling\n");
		return -ENODEV;
	}

	if (req.args[0] != IPC_MINI_PM_MAGIC) {
		pr_err("unexpected power management firmware magic %08x, possibly an unofficial MINI build with something else in that device slot, disabling\n", req.args[0]);
		return -ENODEV;
	}

	/* unpack version */
	cur_ver_major = (u16)(req.args[1] >> 16);
	cur_ver_minor = (u16)(req.args[1] & 0xffff);
	if (!cur_ver_major || cur_ver_major > PM_MAX_SUPPORTED_VER_MAJOR) {
		pr_err("unsupported power management firmware version %u.%u (expected <= %u.%u), disabling\n",
			cur_ver_major, cur_ver_minor,
			PM_MAX_SUPPORTED_VER_MAJOR, PM_MAX_SUPPORTED_VER_MINOR);
		return -ENODEV;
	}
	else if (cur_ver_major == PM_MAX_SUPPORTED_VER_MAJOR && cur_ver_minor > PM_MAX_SUPPORTED_VER_MINOR)
		pr_warn("unsupported power management firmware version %u.%u (expected <= %u.%u), some features of this firmware may not be usable by this kernel version, continuing\n",
			cur_ver_major, cur_ver_minor,
			PM_MAX_SUPPORTED_VER_MAJOR, PM_MAX_SUPPORTED_VER_MINOR);

	/* downclocking needs a MEM1 map, loaded by the bootloader, to repair MEM1 */
	ret = ipc_exchange_mini(&req, IPC_MINI_CODE_PM_IS_MEM1MAP_LOADED, 3, 1, 0);
	if (ret || !req.args[0]) {
		pr_warn("no MEM1 map has been loaded, downclocking while suspended is not available\n");
	} else
		downclock_supported = true;
	/* which clocks MEM1 has been trained for, MINI refuses the others */
	if (cur_ver_minor >= PM_CLK_TRAINED_VER_MINOR)
		trained = ret ? 0 : req.args[4];

	usb_wake_supported = cur_ver_minor >= PM_USB_WAKE_VER_MINOR;
	if (!usb_wake_supported)
		pr_warn("this MINI version has no USB wakeup support\n");

	num = cur_ver_minor >= PM_CLK_TRAINED_VER_MINOR ? ARRAY_SIZE(all_fxdivs) : 2;
	for (i = 0; i < num; i++) {
		if (!all_fxdivs[i] || trained & IPC_MINI_PM_LIVE_CLOCK_BIT(all_fxdivs[i]))
			clk_fxdivs[num_clks++] = all_fxdivs[i];
	}
	clk_switch_supported = cur_ver_minor >= PM_CLK_SWITCH_VER_MINOR && num_clks > 1;
	if (!clk_switch_supported)
		pr_warn("changing the system clock is not available, or has not been trained for\n");

	return 0;
}

/*
 * Runs with caches on and interrupts off.  Queues the request, but does not
 * tell Starlet about it yet; that is the doorbell write wii_pm_suspend_final()
 * does once the caches are off.
 */
static int wii_pm_suspend_prepare(void *arg)
{
	struct wii_pm_req *r = arg;

	return ipc_post_mini_nokick(r->code, r->tag, 4, r->args[0], r->args[1],
				    r->args[2], r->args[3]);
}

/*
 * Runs with the data caches off and interrupts disabled, only a word MMIO
 * store and timebase reads, since sub-word stores to MEM1 with caches off
 * corrupt the written word and neighboring words on the GameCube and Wii.
 * Doesn't return if Starlet successfully handles the request (likely).
 */
static int wii_pm_suspend_final(void *arg)
{
	struct wii_pm_req *r = arg;
	unsigned long start = mftb();

	out_be32(r->kick, r->kick_val);

	while (mftb() - start < r->wait_tb)
		cpu_relax();

	return -ETIMEDOUT;
}

/*
 * Have Starlet take Broadway down for @r, and restart it afterwards.  With
 * interrupts off.  @resumed says whether it came back, which can be so even
 * when there is an error, if the reply never came.
 */
static int wii_pm_cpuoff(struct wii_pm_req *r, struct ipc_request_mini *reply,
			 bool *resumed)
{
	void __iomem *aipprot;
	int ret;

	*resumed = false;

	aipprot = ioremap(HW_AIPPROT, 4);
	if (!aipprot)
		return -ENODEV;

	r->kick = ipc_kick_reg_mini(&r->kick_val);
	if (!r->kick) {
		ret = -ENODEV;
		goto out;
	}
	r->wait_tb = (u32)tb_ticks_per_usec * PM_ENTER_WAIT_MS * 1000;

	r->tag = ipc_get_tag_mini();
	ret = ppc_cpuoff_enter(wii_pm_suspend_prepare, wii_pm_suspend_final, r);
	/* re-enable ENAHBIOPI */
	out_be32(aipprot, in_be32(aipprot) | AIPPROT_ENAHBIOPI);
	if (ret) {
		pr_err("%s failed: %d\n", r->name, ret);
		/* might have an answer waiting */
		if (ret == -ETIMEDOUT &&
		    !ipc_receive_tagged_mini(reply, r->code, r->tag, 10, 1))
			ipc_put_tag_mini();
		goto out;
	}
	*resumed = true;

	/* we're back, the answer is waiting */
	ret = ipc_receive_tagged_mini(reply, r->code, r->tag, 3, 3);
	if (ret) {
		pr_err("no answer from Starlet after resume: %d\n", ret);
		goto out;
	}
	ipc_put_tag_mini();

out:
	iounmap(aipprot);
	return ret;
}

#ifdef CONFIG_SUSPEND
static int wii_pm_suspend_enter(suspend_state_t state)
{
	struct ipc_request_mini reply;
	struct wii_pm_req r = {
		.name = "suspend",
		.code = IPC_MINI_CODE_PM_SUSPEND,
		.args = {
			IPC_MINI_PM_WAKE_POWER,
			3,
			(IPC_MINI_PM_OPT_KEEP_VI |
			 (fan_on_suspend ? IPC_MINI_PM_OPT_KEEP_FAN : 0) |
			 (downclock_supported ? IPC_MINI_PM_OPT_DOWNCLOCK : 0)) << 16,
			(u32)ppc_cpuoff_resume_phys(),
		},
	};
	bool resumed;
	int ret;

	/* we only support mem anyways */
	(void)state;

	/* the cpufreq driver puts it back to normal first */
	if (cur_fxdiv) {
		pr_err("not suspending, the system clock isn't the stock one\n");
		return -EBUSY;
	}

	/* USB devices only wake us if userspace has enabled their power/wakeup */
	if (usb_wake_supported)
		r.args[0] |= IPC_MINI_PM_WAKE_USB;

	ret = wii_pm_cpuoff(&r, &reply, &resumed);
	if (ret)
		return ret;

	switch (reply.args[0]) {
	case IPC_MINI_PM_WAKE_POWER:
		pr_info("woken by the power button\n");
		break;
	case IPC_MINI_PM_WAKE_TIMEOUT:
		pr_info("woken by the timer\n");
		break;
	case IPC_MINI_PM_WAKE_USB:
		pr_info("woken by USB remote wakeup (%s%s)\n",
			reply.args[3] & IPC_MINI_PM_USB_EHCI ? "EHCI " : "",
			reply.args[3] & IPC_MINI_PM_USB_OHCI0 ? "OHCI0" : "");
		break;
	default:
		if (!reply.args[0] || (int)reply.args[0] < 0) {
			pr_err("MINI refused to suspend (%08x)\n", reply.args[0]);
			return -EINVAL;
		}
		else
			pr_warn("unknown wake reason: %08x\n", reply.args[0]);
	}

	if (downclock_supported && (reply.args[1] || reply.args[2]))
		pr_info("MEM1 repaired after downclocked suspend: %u fixed, %u uncorrectable\n",
			reply.args[1], reply.args[2]);

	return 0;
}

static const struct platform_suspend_ops wii_pm_suspend_ops = {
	.valid = suspend_valid_only_mem,
	.enter = wii_pm_suspend_enter,
};
#endif

bool wii_pm_clk_caps(struct wii_pm_clk_caps *caps)
{
	unsigned int i;

	if (!clk_switch_supported)
		return false;

	caps->num = num_clks;
	for (i = 0; i < num_clks; i++) {
		caps->clk[i].fxdiv = clk_fxdivs[i];
		caps->clk[i].hz = wii_pm_fxdiv_hz(clk_fxdivs[i]);
	}
	return true;
}
EXPORT_SYMBOL_GPL(wii_pm_clk_caps);

u32 wii_pm_clk_hz(void)
{
	return wii_pm_fxdiv_hz(cur_fxdiv);
}
EXPORT_SYMBOL_GPL(wii_pm_clk_hz);

void wii_pm_clk_inhibit_get(void)
{
	atomic_inc(&clk_inhibit);
}
EXPORT_SYMBOL_GPL(wii_pm_clk_inhibit_get);

void wii_pm_clk_inhibit_put(void)
{
	atomic_dec(&clk_inhibit);
}
EXPORT_SYMBOL_GPL(wii_pm_clk_inhibit_put);

int wii_pm_clk_switch(u32 fxdiv)
{
	struct ipc_request_mini reply = { };
	struct wii_pm_req r = {
		.name = "clock switch",
		.code = IPC_MINI_CODE_PM_CLK_SWITCH,
		.args = {
			IPC_MINI_PM_OPT_KEEP_VI | IPC_MINI_PM_OPT_KEEP_FAN |
			(verify_mem1 ? 0 : IPC_MINI_PM_OPT_NO_VERIFY),
			(u32)ppc_cpuoff_resume_phys(),
			fxdiv,
			0,
		},
	};
	u64 lost_ns = 0;
	unsigned long flags;
	bool resumed, switched = false;
	unsigned int i;
	u32 hz;
	int ret;

	if (!clk_switch_supported)
		return -ENODEV;
	for (i = 0; i < num_clks && clk_fxdivs[i] != fxdiv; i++)
		;
	if (i == num_clks)
		return -EINVAL;
	if (fxdiv == cur_fxdiv)
		return 0;
	if (atomic_read(&clk_inhibit)) {
		pr_warn("not changing the system clock, something needs MEM1 left alone\n");
		return -EBUSY;
	}

	hz = wii_pm_fxdiv_hz(fxdiv);

	wii_rtcphase_flush();

	/* the timekeeping has to be using the new rate before it applies */
	ret = ppc_tb_rate_prepare(PM_SYSCLK_TO_TB(hz));
	if (ret)
		return ret;

	wii_rtcphase_before();

	local_irq_save(flags);
	/* Broadway's reset takes the interrupt masks with it */
	flipper_pic_suspend(NULL);
	hlwd_pic_suspend(NULL);

	ret = wii_pm_cpuoff(&r, &reply, &resumed);
	if (resumed) {
		hlwd_pic_resume(NULL);
		flipper_pic_resume(NULL);

		/* without a reply, it must have happened, the time it took not being known */
		switched = ret || (reply.args[0] & IPC_MINI_PM_SWITCHED);
		if (!ret) {
			lost_ns = min_t(u64, reply.args[3], PM_CLK_LOST_MAX_US) * 1000;
			if (reply.args[4] != hz)
				pr_warn("MINI says the system clock is now %u Hz, expected %u\n",
					reply.args[4], hz);
			if (reply.args[1] || reply.args[2])
				pr_info("MEM1 repaired: %u fixed, %u uncorrectable\n",
					reply.args[1], reply.args[2]);
		}

		if (switched)
			ppc_tb_rate_commit(lost_ns);
		else
			/* Broadway was restarted, but the clock is as it was */
			ppc_tb_advance(lost_ns);
	}
	local_irq_restore(flags);

	if (switched) {
		ppc_tb_rate_finish();
		cur_fxdiv = fxdiv;
		wii_rtcphase_correct(lost_ns);
		pr_info("system clock is now %u MHz\n", hz / 1000000);
		return ret;
	}

	ppc_tb_rate_abort();
	if (!ret) {
		pr_err("MINI refused to switch the clock (%08x)\n", reply.args[0]);
		ret = -EIO;
	}
	return ret;
}
EXPORT_SYMBOL_GPL(wii_pm_clk_switch);

static int __init wii_pm_init(void)
{
	unsigned int i;

	if (!machine_is(wii))
		return 0;

	if (wii_pm_query())
		return 0;

	pm_supported = true;
#ifdef CONFIG_SUSPEND
	suspend_set_ops(&wii_pm_suspend_ops);
#endif
	pr_info("suspend to RAM available\n");

	if (clk_switch_supported && IS_ENABLED(CONFIG_WII_CPUFREQ)) {
		/* so that switching only has to change which one is preferred */
		for (i = 0; i < num_clks; i++) {
			if (ppc_tb_rate_add(PM_SYSCLK_TO_TB(wii_pm_fxdiv_hz(clk_fxdivs[i])))) {
				pr_err("can't set up timekeeping for clock switching\n");
				return 0;
			}
		}
		wii_rtcphase_start();
		platform_device_register_simple("wii-cpufreq", -1, NULL, 0);
	}
	return 0;
}
/* needs the IPC driver to be up */
late_initcall_sync(wii_pm_init);
