// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * arch/powerpc/platforms/embedded6xx/flipper-pic.c
 *
 * Nintendo GameCube/Wii "Flipper" interrupt controller support.
 * Copyright (C) 2004-2009 The GameCube Linux Team
 * Copyright (C) 2007,2008,2009 Albert Herranz
 */
#define DRV_MODULE_NAME "flipper-pic"
#define pr_fmt(fmt) DRV_MODULE_NAME ": " fmt

#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/syscore_ops.h>
#include <linux/interrupt.h>
#include <linux/moduleparam.h>
#include <asm/io.h>
#include <asm/irq_regs.h>

#include "flipper-pic.h"

#define FLIPPER_NR_IRQS		32

/*
 * Each interrupt has a corresponding bit in both
 * the Interrupt Cause (ICR) and Interrupt Mask (IMR) registers.
 *
 * Enabling/disabling an interrupt line involves setting/clearing
 * the corresponding bit in IMR.
 * Except for the RSW interrupt, all interrupts get deasserted automatically
 * when the source deasserts the interrupt.
 */
#define FLIPPER_ICR		0x00
#define FLIPPER_ICR_RSS		(1<<16) /* reset switch state */

#define FLIPPER_IMR		0x04

#define FLIPPER_ESR		0x1c
#define FLIPPER_ESR_CAUSE	0x7
#define FLIPPER_ESR_XFER_SIZE	3
#define FLIPPER_EAR		0x20

#define FLIPPER_RESET		0x24

#define FLIPPER_HWIRQ_PI_ERR	0

/*
 * Only this driver writes the mask. Keep a copy of it so interrupts don't
 * need slow uncached reads of the register.
 */
static DEFINE_RAW_SPINLOCK(flipper_pic_lock);
static u32 flipper_pic_imr;

static void flipper_pic_write_imr(void __iomem *io_base, u32 clear, u32 set)
{
	raw_spin_lock(&flipper_pic_lock);
	flipper_pic_imr = (flipper_pic_imr & ~clear) | set;
	out_be32(io_base + FLIPPER_IMR, flipper_pic_imr);
	raw_spin_unlock(&flipper_pic_lock);
}

/*
 * IRQ chip hooks.
 *
 */

static void flipper_pic_mask_and_ack(struct irq_data *d)
{
	int irq = irqd_to_hwirq(d);
	void __iomem *io_base = irq_data_get_irq_chip_data(d);
	u32 mask = 1 << irq;

	flipper_pic_write_imr(io_base, mask, 0);
	/* this is at least needed for RSW */
	out_be32(io_base + FLIPPER_ICR, mask);
}

static void flipper_pic_ack(struct irq_data *d)
{
	int irq = irqd_to_hwirq(d);
	void __iomem *io_base = irq_data_get_irq_chip_data(d);

	/* this is at least needed for RSW */
	out_be32(io_base + FLIPPER_ICR, 1 << irq);
}

static void flipper_pic_mask(struct irq_data *d)
{
	int irq = irqd_to_hwirq(d);
	void __iomem *io_base = irq_data_get_irq_chip_data(d);

	flipper_pic_write_imr(io_base, 1 << irq, 0);
}

static void flipper_pic_unmask(struct irq_data *d)
{
	int irq = irqd_to_hwirq(d);
	void __iomem *io_base = irq_data_get_irq_chip_data(d);

	flipper_pic_write_imr(io_base, 0, 1 << irq);
}


static struct irq_chip flipper_pic = {
	.name		= "flipper-pic",
	.irq_ack	= flipper_pic_ack,
	.irq_mask_ack	= flipper_pic_mask_and_ack,
	.irq_mask	= flipper_pic_mask,
	.irq_unmask	= flipper_pic_unmask,
};

/*
 * IRQ host hooks.
 *
 */

static struct irq_domain *flipper_irq_host;

static int flipper_pic_map(struct irq_domain *h, unsigned int virq,
			   irq_hw_number_t hwirq)
{
	irq_set_chip_data(virq, h->host_data);
	irq_set_status_flags(virq, IRQ_LEVEL);
	irq_set_chip_and_handler(virq, &flipper_pic, handle_level_irq);
	return 0;
}

static const struct irq_domain_ops flipper_irq_domain_ops = {
	.map = flipper_pic_map,
};

/*
 * Platform hooks.
 *
 */

static void __flipper_quiesce(void __iomem *io_base)
{
	/* mask and ack all IRQs */
	flipper_pic_write_imr(io_base, ~0, 0);
	out_be32(io_base + FLIPPER_ICR, 0xffffffff);
}

static struct irq_domain * __init flipper_pic_init(struct device_node *np)
{
	struct device_node *pi;
	struct irq_domain *irq_domain = NULL;
	struct resource res;
	void __iomem *io_base;
	int retval;

	pi = of_get_parent(np);
	if (!pi) {
		pr_err("no parent found\n");
		goto out;
	}
	if (!of_device_is_compatible(pi, "nintendo,flipper-pi")) {
		pr_err("unexpected parent compatible\n");
		goto out;
	}

	retval = of_address_to_resource(pi, 0, &res);
	if (retval) {
		pr_err("no io memory range found\n");
		goto out;
	}
	io_base = ioremap(res.start, resource_size(&res));

	pr_info("controller at 0x%pa mapped to 0x%p\n", &res.start, io_base);

	__flipper_quiesce(io_base);

	irq_domain = irq_domain_create_linear(of_fwnode_handle(np),
					      FLIPPER_NR_IRQS,
					      &flipper_irq_domain_ops, io_base);
	if (!irq_domain) {
		pr_err("failed to allocate irq_domain\n");
		return NULL;
	}

out:
	return irq_domain;
}

unsigned int flipper_pic_get_irq(void)
{
	void __iomem *io_base = flipper_irq_host->host_data;
	int irq;
	u32 irq_status;

	irq_status = in_be32(io_base + FLIPPER_ICR) & READ_ONCE(flipper_pic_imr);
	if (irq_status == 0)
		return 0;	/* no more IRQs pending */

	irq = __ffs(irq_status);
	return irq_find_mapping(flipper_irq_host, irq);
}

/*
 * PI error reporting.
 *
 */

/*
 * Sub-word accesses to uncached memory are errors, and such a write corrupts
 * the whole dword around it.
 */
static bool panic_on_xfer_size;
module_param(panic_on_xfer_size, bool, 0644);
MODULE_PARM_DESC(panic_on_xfer_size,
		 "Panic on an unsupported transfer size PI error");

static irqreturn_t flipper_pi_error(int irq, void *data)
{
	static const char * const causes[] = {
		"no error",
		"misaligned address",
		"incorrect transfer type",
		"unsupported transfer size",
		"address out of range",
		"write to ROM",
		"read from PI FIFO",
		"reserved",
	};
	void __iomem *io_base = data;
	struct pt_regs *regs = get_irq_regs();
	u32 esr, ear, cause;

	esr = in_be32(io_base + FLIPPER_ESR);
	ear = in_be32(io_base + FLIPPER_EAR);
	cause = esr & FLIPPER_ESR_CAUSE;

	/* the interrupt is asynchronous, so the PC is only a hint */
	pr_err_ratelimited("PI error: %s (PIESR=0x%08x) at address 0x%08x, interrupted %pS (LR %pS)\n",
			   causes[cause], esr, ear, (void *)regs->nip,
			   (void *)regs->link);

	if (panic_on_xfer_size && cause == FLIPPER_ESR_XFER_SIZE)
		panic("PI error: %s at address 0x%08x", causes[cause], ear);

	WARN_ONCE(1, "PI error: %s at address 0x%08x\n", causes[cause], ear);

	return IRQ_HANDLED;
}

static int __init flipper_pi_error_init(void)
{
	unsigned int virq;
	int retval;

	if (!flipper_irq_host)
		return 0;

	virq = irq_create_mapping(flipper_irq_host, FLIPPER_HWIRQ_PI_ERR);
	if (!virq) {
		pr_err("failed to map the PI error interrupt\n");
		return -ENODEV;
	}

	retval = request_irq(virq, flipper_pi_error,
			     IRQF_NO_THREAD | IRQF_NO_SUSPEND, "pi-error",
			     flipper_irq_host->host_data);
	if (retval)
		pr_err("failed to request the PI error interrupt: %d\n", retval);

	return retval;
}
arch_initcall(flipper_pi_error_init);

/*
 * Probe function.
 *
 */

void __init flipper_pic_probe(void)
{
	struct device_node *np;

	np = of_find_compatible_node(NULL, NULL, "nintendo,flipper-pic");
	BUG_ON(!np);

	flipper_irq_host = flipper_pic_init(np);
	BUG_ON(!flipper_irq_host);

	irq_set_default_domain(flipper_irq_host);

	of_node_put(np);
}

/*
 * Misc functions related to the flipper chipset.
 *
 */

/**
 * flipper_quiesce() - quiesce flipper irq controller
 *
 * Mask and ack all interrupt sources.
 *
 */
void flipper_quiesce(void)
{
	void __iomem *io_base = flipper_irq_host->host_data;

	__flipper_quiesce(io_base);
}

/*
 * Resets the platform.
 */
void flipper_platform_reset(void)
{
	void __iomem *io_base;

	if (flipper_irq_host && flipper_irq_host->host_data) {
		io_base = flipper_irq_host->host_data;
		out_8(io_base + FLIPPER_RESET, 0x00);
	}
}

/*
 * Returns non-zero if the reset button is pressed.
 */
int flipper_is_reset_button_pressed(void)
{
	void __iomem *io_base;
	u32 icr;

	if (flipper_irq_host && flipper_irq_host->host_data) {
		io_base = flipper_irq_host->host_data;
		icr = in_be32(io_base + FLIPPER_ICR);
		return !(icr & FLIPPER_ICR_RSS);
	}
	return 0;
}


#if defined(CONFIG_PM_SLEEP) || defined(CONFIG_WII_PM)
static u32 flipper_pic_saved_imr;

int flipper_pic_suspend(void *data)
{
	flipper_pic_saved_imr = flipper_pic_imr;
	return 0;
}

void flipper_pic_resume(void *data)
{
	void __iomem *io_base = flipper_irq_host->host_data;

	out_be32(io_base + FLIPPER_IMR, 0);
	out_be32(io_base + FLIPPER_ICR, 0xffffffff);
	flipper_pic_write_imr(io_base, ~0, flipper_pic_saved_imr);
}

static const struct syscore_ops flipper_pic_syscore_ops = {
	.suspend = flipper_pic_suspend,
	.resume = flipper_pic_resume,
};
static struct syscore flipper_pic_syscore = {
	.ops = &flipper_pic_syscore_ops,
};

static int __init flipper_pic_pm_init(void)
{
	if (flipper_irq_host)
		register_syscore(&flipper_pic_syscore);
	return 0;
}
device_initcall(flipper_pic_pm_init);
#endif
