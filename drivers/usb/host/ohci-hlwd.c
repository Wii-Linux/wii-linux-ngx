/*
 * drivers/usb/host/ohci-hlwd.c
 *
 * Nintendo Wii (Hollywood) USB Open Host Controller Interface.
 * Copyright (C) 2009 The GameCube Linux Team
 * Copyright (C) 2009 Albert Herranz
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or (at
 * your option) any later version.
 *
 * Based on ohci-ppc-of.c
 *
 * OHCI HCD (Host Controller Driver) for USB.
 *
 * (C) Copyright 1999 Roman Weissgaerber <weissg@vienna.at>
 * (C) Copyright 2000-2002 David Brownell <dbrownell@users.sourceforge.net>
 * (C) Copyright 2002 Hewlett-Packard Company
 * (C) Copyright 2006 Sylvain Munaut <tnt@246tNt.com>
 *
 * Bus glue for OHCI HC on the of_platform bus
 *
 * Modified for of_platform bus from ohci-sa1111.c
 *
 * This file is licenced under the GPL.
 */

#include <linux/delay.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/of_platform.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/signal.h>
#include <linux/spinlock.h>

#include <asm/prom.h>
#include <asm/time.h>	/* for mftb() */

#include <asm/hlwd-ahb.h>

#include "hlwd-urb.h"

#define DRV_MODULE_NAME "ohci-hlwd"
#define DRV_DESCRIPTION "Nintendo Wii OHCI Host Controller"
#define DRV_AUTHOR      "Albert Herranz"

#define HLWD_EHCI_CTL 0x0d0400cc	/* vendor control register */
#define HLWD_EHCI_CTL_OH0INTE	(1<<11)	/* oh0 interrupt enable */
#define HLWD_EHCI_CTL_OH1INTE	(1<<12)	/* oh1 interrupt enable */
#define HLWD_EHCI_CTL_UNKNOWN	0xe0000

/* private driver data */
struct ohci_hlwd {
	struct ed	*empty_ed;
	struct td	*dummy_td;
	spinlock_t	control_quirk_lock;
	enum hlwd_ahb_client client;
};

/* convert between an ohci pointer and the corresponding ohci_hlwd */
static inline struct ohci_hlwd *ohci_to_hlwd(struct ohci_hcd *ohci)
{
	return (struct ohci_hlwd *) (ohci->priv);
}

/*
 * One time only.
 * Allocate and keep a special empty ED with just a dummy TD.
 */
static bool ohci_hlwd_control_quirk_alloc(struct ohci_hcd *ohci)
{
	struct ohci_hlwd *hlwd;
	struct ed *empty_ed;
	struct td *dummy_td;
	__hc32 td_addr;

	hlwd = ohci_to_hlwd(ohci);
	if (hlwd->empty_ed && hlwd->dummy_td)
		return true;

	empty_ed = ed_alloc(ohci, GFP_NOIO);
	if (!empty_ed)
		return false;

	dummy_td = td_alloc(ohci, GFP_NOIO);
	if (!dummy_td) {
		ed_free(ohci, empty_ed);
		return false;
	}

	empty_ed->hw->hwNextED = 0;
	td_addr = cpu_to_hc32(ohci, dummy_td->td_dma & ED_MASK);
	empty_ed->hw->hwTailP = td_addr;
	empty_ed->hw->hwHeadP = td_addr;
	empty_ed->hw->hwINFO |= cpu_to_hc32(ohci, ED_OUT);
	wmb();
	hlwd->empty_ed = empty_ed;
	hlwd->dummy_td = dummy_td;
	return true;
}

static void ohci_hlwd_control_quirk_free(struct ohci_hcd *ohci)
{
	struct ohci_hlwd *hlwd;

	hlwd = ohci_to_hlwd(ohci);

	if (hlwd->dummy_td) {
		td_free(ohci, hlwd->dummy_td);
		hlwd->dummy_td = NULL;
	}

	if (hlwd->empty_ed) {
		ed_free(ohci, hlwd->empty_ed);
		hlwd->empty_ed = NULL;
	}
}

static void ohci_hlwd_control_quirk(struct ohci_hcd *ohci)
{
	struct ohci_hlwd *hlwd;
	__hc32 head;
	__hc32 current;
	unsigned long flags;

	if (WARN_ON(!ohci_hlwd_control_quirk_alloc(ohci))) {
		return;
	}

	hlwd = ohci_to_hlwd(ohci);

	spin_lock_irqsave(&hlwd->control_quirk_lock, flags);

	/*
	 * The OHCI USB host controllers on the Nintendo Wii
	 * video game console stop working when new TDs are
	 * added to a scheduled control ED after a transfer has
	 * has taken place on it.
	 *
	 * Before scheduling any new control TD, we make the
	 * controller happy by always loading a special control ED
	 * with a single dummy TD and letting the controller attempt
	 * the transfer.
	 * The controller won't do anything with it, as the special
	 * ED has no TDs, but it will keep the controller from failing
	 * on the next transfer.
	 */
	head = ohci_readl(ohci, &ohci->regs->ed_controlhead);
	if (head) {
		/*
		 * Load the special empty ED and tell the controller to
		 * process the control list.
		 */
		ohci_writel(ohci, hlwd->empty_ed->dma, &ohci->regs->ed_controlhead);
		ohci_writel(ohci, ohci->hc_control | OHCI_CTRL_CLE, &ohci->regs->control);
		ohci_writel(ohci, OHCI_CLF, &ohci->regs->cmdstatus);

		/* spin until the controller is done with the control list  */
		spin_event_timeout(
			!(current = ohci_readl(ohci, &ohci->regs->ed_controlcurrent)),
			10/*usecs*/, 0);
		#if 0
		__spin_event_timeout(!current, 10 /* usecs */, result, ctx) {
			cpu_relax();
			current = ohci_readl(ohci, &ohci->regs->ed_controlcurrent);
		}
		#endif

		/* restore the old control head and control settings */
		ohci_writel(ohci, ohci->hc_control, &ohci->regs->control);
		ohci_writel(ohci, head, &ohci->regs->ed_controlhead);
	}

	spin_unlock_irqrestore(&hlwd->control_quirk_lock, flags);
}

static void ohci_hlwd_bulk_quirk(struct ohci_hcd *ohci)
{
	/*
	 * There seem to be issues too with the bulk list processing on the
	 * OHCI controller found in the Nintendo Wii video game console.
	 * The exact problem remains still unidentified, but adding a small
	 * delay seems to workaround it.
	 *
	 * As an example, without this quirk the wiimote controller stops
	 * responding after a few seconds because one of its bulk endpoint
	 * descriptors gets stuck.
	 */
	udelay(250); /* RETEST it was probably a td not aligned to 32 bytes so it's probably fixed */
}

/*
 * queue up an urb for anything except the root hub
 */
static int hlwd_ohci_urb_enqueue (
	struct usb_hcd	*hcd,
	struct urb	*urb,
	gfp_t		mem_flags
) {
	struct ohci_hcd	*ohci;
	unsigned int type;
	int ret;

	if (hcd && urb) {
		ohci = hcd_to_ohci(hcd);
		type = usb_pipetype(urb->pipe);
		if (type == PIPE_BULK)
			ohci_hlwd_bulk_quirk(ohci);
		else if (type == PIPE_CONTROL)
			ohci_hlwd_control_quirk(ohci);
	}

	ret = ohci_urb_enqueue(hcd, urb, mem_flags);
	hlwd_ahb_flush_to(ohci_to_hlwd(hcd_to_ohci(hcd))->client);
	return ret;
}

static int hlwd_ohci_urb_dequeue(struct usb_hcd *hcd, struct urb *urb, int status)
{
	int ret = ohci_urb_dequeue(hcd, urb, status);

	hlwd_ahb_flush_to(ohci_to_hlwd(hcd_to_ohci(hcd))->client);
	return ret;
}

static irqreturn_t hlwd_ohci_irq(struct usb_hcd *hcd)
{
	struct ohci_hlwd *hlwd = ohci_to_hlwd(hcd_to_ohci(hcd));
	irqreturn_t ret;

	hlwd_ahb_flush_from(hlwd->client);
	ret = ohci_irq(hcd);
	hlwd_ahb_flush_to(hlwd->client);
	return ret;
}

static int ohci_hlwd_start(struct usb_hcd *hcd)
{
	struct ohci_hcd	*ohci = hcd_to_ohci(hcd);
	void __iomem *ehci_ctl;
	int error = -EBUSY;

	ehci_ctl = ioremap(HLWD_EHCI_CTL, 4);
	if (!ehci_ctl) {
		ohci_err(ohci, "bad ioremap\n");
		error = -ENOMEM;
		goto out;
	}

	error = ohci_init(ohci);
	if (error)
		goto out_ctl;

	/* enable notification of OHCI interrupts */
	out_be32(ehci_ctl, in_be32(ehci_ctl) |
		 HLWD_EHCI_CTL_UNKNOWN | HLWD_EHCI_CTL_OH0INTE | HLWD_EHCI_CTL_OH1INTE);

	error = ohci_run(ohci);
	if (error) {
		ohci_err(ohci, "can't start %s\n", ohci_to_hcd(ohci)->self.bus_name);
		ohci_stop(hcd);
		goto out_ctl;
	}

out_ctl:
	iounmap(ehci_ctl);
out:
	return error;
}

static const struct hc_driver ohci_hlwd_hc_driver = {
	.description =		hcd_name,
	.product_desc =		"Nintendo Wii OHCI Host Controller",
	.hcd_priv_size =	sizeof(struct ohci_hcd) + sizeof(struct ohci_hlwd),

	/*
	 * generic hardware linkage
	 */
	.irq =			hlwd_ohci_irq,
	.flags =		HCD_USB11 | HCD_NO_COHERENT_MEM | HCD_DMA,

	/*
	 * basic lifecycle operations
	 */
	.start =		ohci_hlwd_start,
	.stop =			ohci_stop,
	.shutdown = 		ohci_shutdown,

	/*
	 * managing i/o requests and associated device resources
	 */
	.urb_enqueue =		hlwd_ohci_urb_enqueue,
	.urb_dequeue =		hlwd_ohci_urb_dequeue,
	.map_urb_for_dma	= hlwd_map_urb_for_dma,
	.unmap_urb_for_dma	= hlwd_unmap_urb_for_dma,
	.endpoint_disable =	ohci_endpoint_disable,

	/*
	 * scheduling support
	 */
	.get_frame_number =	ohci_get_frame,

	/*
	 * root hub support
	 */
	.hub_status_data =	ohci_hub_status_data,
	.hub_control =		ohci_hub_control,
#ifdef	CONFIG_PM
	.bus_suspend =		ohci_bus_suspend,
	.bus_resume =		ohci_bus_resume,
#endif
	.start_port_reset =	ohci_start_port_reset,
};


static int ohci_hcd_hlwd_probe(struct platform_device *op)
{
	struct device *dev = &op->dev;
	struct device_node *dn = dev->of_node;
	struct usb_hcd *hcd;
	struct ohci_hcd	*ohci = NULL;
	struct ohci_hlwd *hlwd = NULL;
	struct resource res;
	int irq;
	int error = -ENODEV;

	if (usb_disabled())
		goto out;

	BUILD_BUG_ON(!IS_ENABLED(CONFIG_HAS_DMA));

	/* big-endian registers (reversed little-endian), little-endian descriptors */
	if (!of_property_read_bool(dn, "big-endian-regs") ||
	    of_property_read_bool(dn, "big-endian-desc") ||
	    of_property_read_bool(dn, "big-endian")) {
		dev_err(dev, "requires only 'big-endian-regs'\n");
		error = -EINVAL;
		goto out;
	}

	dev_dbg(dev, "initializing " DRV_MODULE_NAME " USB Controller\n");

	/* can do 32-bit addresses */
	if (dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32))) {
		dev_err(dev, "dma_set_mask_and_coherent failed\n");
		error = -ENOTSUPP;
		goto out;
	}

	error = of_address_to_resource(dn, 0, &res);
	if (error)
		goto out;

	hcd = usb_create_hcd(&ohci_hlwd_hc_driver, dev, DRV_MODULE_NAME);
	if (!hcd) {
		error = -ENOMEM;
		goto out;
	}

	hcd->rsrc_start = res.start;
	hcd->rsrc_len = resource_size(&res);

	error = of_reserved_mem_device_init(dev);
	if (error) {
		/* satisfy coherent memory allocations from mem1 or mem2 */
		dev_warn(&op->dev, "using normal memory\n");
	}

	/* cached MEM2 arena for bouncing MEM1-resident IN buffers */
	error = hlwd_bounce_pool_init(dev);
	if (error) {
		dev_err(dev, "failed to init MEM2 bounce pool: %d\n", error);
		goto err_irq;
	}

	irq = irq_of_parse_and_map(dn, 0);
	if (!irq) {
		dev_err(dev, "irq_of_parse_and_map failed\n");
		error = -EBUSY;
		goto err_irq;
	}

	hcd->regs = ioremap(hcd->rsrc_start, hcd->rsrc_len);
	if (!hcd->regs) {
		dev_err(dev, "ioremap failed\n");
		error = -EBUSY;
		goto err_ioremap;
	}

	ohci = hcd_to_ohci(hcd);
	ohci->flags |= OHCI_QUIRK_BE_MMIO;

	ohci_hcd_init(ohci);

	hlwd = (struct ohci_hlwd *)&ohci->priv;
	spin_lock_init(&hlwd->control_quirk_lock);
	hlwd->client = hcd->rsrc_start == 0x0d060000 ? HLWD_AHB_OHCI1 : HLWD_AHB_OHCI0;

	/* lets the root hub use remote wakeup to wake the system from suspend */
	device_wakeup_enable(hcd->self.controller);

	error = usb_add_hcd(hcd, irq, 0);
	if (error)
		goto err_add_hcd;

	return 0;

err_add_hcd:
	iounmap(hcd->regs);
err_ioremap:
	irq_dispose_mapping(irq);
err_irq:
	of_reserved_mem_device_release(dev);
	usb_put_hcd(hcd);
out:
	return error;
}

static void ohci_hcd_hlwd_remove(struct platform_device *op)
{
	struct device *dev = &op->dev;
	struct usb_hcd *hcd;
	struct ohci_hcd *ohci;

	hcd = dev_get_drvdata(dev);
	if (!hcd)
		return;

	ohci = hcd_to_ohci(hcd);
	ohci_hlwd_control_quirk_free(ohci);

	dev_dbg(dev, "stopping " DRV_MODULE_NAME " USB Controller\n");

	usb_remove_hcd(hcd);
	iounmap(hcd->regs);
	irq_dispose_mapping(hcd->irq);
	of_reserved_mem_device_release(dev);
	usb_put_hcd(hcd);

	dev_set_drvdata(dev, NULL);

	return;
}

static void ohci_hcd_hlwd_shutdown(struct platform_device *op)
{
	struct usb_hcd *hcd = dev_get_drvdata(&op->dev);

	if (hcd->driver->shutdown)
		hcd->driver->shutdown(hcd);


}


static struct of_device_id ohci_hcd_hlwd_match[] = {
	{ .compatible = "nintendo,hollywood-usb-ohci", },
	{},
};
MODULE_DEVICE_TABLE(of, ohci_hcd_hlwd_match);

static struct platform_driver ohci_hcd_hlwd_driver = {
	.driver = {
		.name = DRV_MODULE_NAME,
		.owner = THIS_MODULE,
		.of_match_table = ohci_hcd_hlwd_match,
	},
	.probe		= ohci_hcd_hlwd_probe,
	.remove		= ohci_hcd_hlwd_remove,
	.shutdown 	= ohci_hcd_hlwd_shutdown,
};
