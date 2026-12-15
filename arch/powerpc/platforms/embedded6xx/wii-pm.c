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
 */

#define pr_fmt(fmt)	"wii-pm: " fmt

#include <linux/init.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/suspend.h>
#include <linux/timekeeping.h>

#include <asm/cpuoff.h>
#include <asm/hlwd-ipc.h>
#include <asm/hlwd-ipc-mini.h>
#include <asm/machdep.h>
#include <asm/time.h>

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

/* how long to wait for Starlet to take us down once it has the request */
#define PM_ENTER_WAIT_MS	5000

/*
 * MAJOR bumps are ABI-breaking for some existing functionality, MINOR bumps
 * only introduce new functionality, fix bugs, or have otherwise non-breaking
 * changes to existing functionality.  We can still use the firmware on a
 * yet-unsupported minor revision, but not on a yet-unsupported major revision.
 */
#define PM_MAX_SUPPORTED_VER_MAJOR 1
#define PM_MAX_SUPPORTED_VER_MINOR 5
/* first minor version that knows IPC_MINI_PM_WAKE_USB */
#define PM_USB_WAKE_VER_MINOR 5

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
static u16 cur_ver_major, cur_ver_minor;

struct wii_pm_req {
	const char *name;
	u32 code;
	u32 tag;
	u32 args[4];
	u32 __iomem *kick;	/* doorbell */
	u32 kick_val;
	u32 wait_tb;		/* how long to wait for it to work, in timebase ticks */
};

static int wii_pm_query(void)
{
	struct ipc_request_mini req;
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
	if (ret || !req.args[0])
		pr_warn("no MEM1 map has been loaded, downclocking while suspended is not available\n");
	else
		downclock_supported = true;

	usb_wake_supported = cur_ver_minor >= PM_USB_WAKE_VER_MINOR;
	if (!usb_wake_supported)
		pr_warn("this MINI version has no USB wakeup support\n");

	return 0;
}

#ifdef CONFIG_SUSPEND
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

static int __init wii_pm_init(void)
{
	if (!machine_is(wii))
		return 0;

	if (wii_pm_query())
		return 0;

	pm_supported = true;
#ifdef CONFIG_SUSPEND
	suspend_set_ops(&wii_pm_suspend_ops);
#endif
	pr_info("suspend to RAM available\n");
	return 0;
}
/* needs the IPC driver to be up */
late_initcall_sync(wii_pm_init);
