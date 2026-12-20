// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Nintendo Wii AHB memory buffer maintenance
 *
 * Copyright (C) 2026 Michael "Techflash" Garofalo
 *
 * The sequences are the ones from MINI (itself from IOS), minus the arbiter
 * quiescing: it masks the PPC's own AHB access (ARBCFGM13) and so wedges the
 * bus if it's done from here instead of from Starlet.
 */

#define pr_fmt(fmt) "hlwd-ahb: " fmt

#include <linux/init.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/printk.h>
#include <linux/spinlock.h>
#include <asm/hlwd-ahb.h>

#define HW_VERSION	0x0d800214
#define MEM_AHMRDBI	0x0d8b0008
#define MEM_FLUSHREQ	0x0d8b4228

#define FLUSH_TIMEOUT	1000000

static void __iomem *hw_version;
static void __iomem *rdbi;
static void __iomem *flushreq;
static void __iomem *flushack;
static DEFINE_SPINLOCK(ahb_lock);

void hlwd_ahb_flush_to(enum hlwd_ahb_client client)
{
	u32 mask = BIT(client);
	unsigned long flags;
	u32 val;

	if (!rdbi)
		return;

	spin_lock_irqsave(&ahb_lock, flags);
	val = in_be32(rdbi);
	in_be32(hw_version);

	/* hardware clears the bit when the client has filled its buffer */
	if (!(val & mask)) {
		out_be32(rdbi, val & ~mask);
		out_be32(rdbi, val | mask);
		out_be32(rdbi, val | mask);
		out_be32(rdbi, val | mask);
	}
	spin_unlock_irqrestore(&ahb_lock, flags);
}
EXPORT_SYMBOL_GPL(hlwd_ahb_flush_to);

void hlwd_ahb_flush_from(enum hlwd_ahb_client client)
{
	unsigned long flags;
	u16 req;
	int i;

	if (!flushreq)
		return;

	switch (client) {
	case HLWD_AHB_AES:
	case HLWD_AHB_SHA:
		req = 2;
		break;
	case HLWD_AHB_EHCI:
		req = 4;
		break;
	default:
		req = 8;
		break;
	}

	spin_lock_irqsave(&ahb_lock, flags);
	out_be16(flushreq, req);
	for (i = 0; i < FLUSH_TIMEOUT; i++)
		if (in_be16(flushack) == req)
			break;
	out_be16(flushreq, 0);
	spin_unlock_irqrestore(&ahb_lock, flags);

	if (i == FLUSH_TIMEOUT)
		pr_warn_ratelimited("flush 0x%x did not ack\n", req);
}
EXPORT_SYMBOL_GPL(hlwd_ahb_flush_from);

static int __init hlwd_ahb_init(void)
{
	if (!of_machine_is_compatible("nintendo,wii"))
		return 0;

	hw_version = ioremap(HW_VERSION, 4);
	rdbi = ioremap(MEM_AHMRDBI, 4);
	flushreq = ioremap(MEM_FLUSHREQ, 4);
	flushack = flushreq ? flushreq + 2 : NULL;
	if (!hw_version || !rdbi || !flushreq) {
		pr_err("failed to map registers\n");
		rdbi = NULL;
		flushreq = NULL;
	}
	return 0;
}
core_initcall(hlwd_ahb_init);
