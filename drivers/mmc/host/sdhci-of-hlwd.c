// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * drivers/mmc/host/sdhci-of-hlwd.c
 *
 * Nintendo Wii Secure Digital Host Controller Interface.
 * Copyright (C) 2009 The GameCube Linux Team
 * Copyright (C) 2009 Albert Herranz
 *
 * Based on sdhci-of-esdhc.c
 *
 * Copyright (c) 2007 Freescale Semiconductor, Inc.
 * Copyright (c) 2009 MontaVista Software, Inc.
 *
 * Authors: Xiaobo Xie <X.Xie@freescale.com>
 *	    Anton Vorontsov <avorontsov@ru.mvista.com>
 */

#include <linux/delay.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/mmc/host.h>
#include <asm/hlwd-ahb.h>
#include "sdhci-pltfm.h"

/*
 * Ops and quirks for the Nintendo Wii SDHCI controllers.
 */

/*
 * We need a small delay after each write, or things go horribly wrong.
 */
#define SDHCI_HLWD_WRITE_DELAY	5 /* usecs */

static void sdhci_hlwd_writel(struct sdhci_host *host, u32 val, int reg)
{
	sdhci_be32bs_writel(host, val, reg);
	udelay(SDHCI_HLWD_WRITE_DELAY);
}

static void sdhci_hlwd_writew(struct sdhci_host *host, u16 val, int reg)
{
	sdhci_be32bs_writew(host, val, reg);
	udelay(SDHCI_HLWD_WRITE_DELAY);
}

static void sdhci_hlwd_writeb(struct sdhci_host *host, u8 val, int reg)
{
	sdhci_be32bs_writeb(host, val, reg);
	udelay(SDHCI_HLWD_WRITE_DELAY);
}

struct sdhci_hlwd_priv {
	enum hlwd_ahb_client client;
};

/*
 * The controller reads and writes memory through AHB buffers that nothing
 * keeps coherent.  Invalidate its read buffer before it fetches data to
 * write to the card, and flush its write buffer before the CPU looks at data
 * it read from the card.
 */
static void sdhci_hlwd_request(struct mmc_host *mmc, struct mmc_request *mrq)
{
	struct sdhci_host *host = mmc_priv(mmc);
	struct sdhci_pltfm_host *pltfm_host = sdhci_priv(host);
	struct sdhci_hlwd_priv *priv = sdhci_pltfm_priv(pltfm_host);

	if (mrq->data && (mrq->data->flags & MMC_DATA_WRITE))
		hlwd_ahb_flush_to(priv->client);

	sdhci_request(mmc, mrq);
}

static u32 sdhci_hlwd_irq(struct sdhci_host *host, u32 intmask)
{
	struct sdhci_pltfm_host *pltfm_host = sdhci_priv(host);
	struct sdhci_hlwd_priv *priv = sdhci_pltfm_priv(pltfm_host);

	if (intmask & (SDHCI_INT_DATA_END | SDHCI_INT_DMA_END))
		hlwd_ahb_flush_from(priv->client);

	return intmask;
}

/*
 * SD needs a small delay or else init fails with -84, but SDIO has no such
 * problem.
 */
static const struct sdhci_ops sdhci_hlwd_ops = {
	.read_l = sdhci_be32bs_readl,
	.read_w = sdhci_be32bs_readw,
	.read_b = sdhci_be32bs_readb,
	.write_l = sdhci_hlwd_writel,
	.write_w = sdhci_hlwd_writew,
	.write_b = sdhci_hlwd_writeb,
	.set_clock = sdhci_set_clock,
	.set_bus_width = sdhci_set_bus_width,
	.reset = sdhci_reset,
	.irq = sdhci_hlwd_irq,
	.set_uhs_signaling = sdhci_set_uhs_signaling,
};

static const struct sdhci_ops sdhci_hlwd_sdio_ops = {
	.read_l = sdhci_be32bs_readl,
	.read_w = sdhci_be32bs_readw,
	.read_b = sdhci_be32bs_readb,
	.write_l = sdhci_be32bs_writel,
	.write_w = sdhci_be32bs_writew,
	.write_b = sdhci_be32bs_writeb,
	.set_clock = sdhci_set_clock,
	.set_bus_width = sdhci_set_bus_width,
	.reset = sdhci_reset,
	.irq = sdhci_hlwd_irq,
	.set_uhs_signaling = sdhci_set_uhs_signaling,
};

/*
 * Neither controller has an activity LED wired up. Keep SDHCI from
 * rewriting the host control register around every request.
 */
static const struct sdhci_pltfm_data sdhci_hlwd_pdata = {
	.quirks = SDHCI_QUIRK_32BIT_DMA_ADDR |
		  SDHCI_QUIRK_32BIT_DMA_SIZE |
		  SDHCI_QUIRK_NO_LED,
	.ops = &sdhci_hlwd_ops,
};

static const struct sdhci_pltfm_data sdhci_hlwd_sdio_pdata = {
	.quirks = SDHCI_QUIRK_32BIT_DMA_ADDR |
		  SDHCI_QUIRK_32BIT_DMA_SIZE |
		  SDHCI_QUIRK_NO_LED,
	.ops = &sdhci_hlwd_sdio_ops,
};

static int sdhci_hlwd_probe(struct platform_device *pdev)
{
	bool sdio = of_node_name_eq(pdev->dev.of_node, "sdio");
	struct sdhci_pltfm_host *pltfm_host;
	struct sdhci_hlwd_priv *priv;
	struct sdhci_host *host;

	host = sdhci_pltfm_init(pdev, sdio ? &sdhci_hlwd_sdio_pdata :
					     &sdhci_hlwd_pdata, sizeof(*priv));
	if (IS_ERR(host))
		return PTR_ERR(host);

	pltfm_host = sdhci_priv(host);
	priv = sdhci_pltfm_priv(pltfm_host);
	priv->client = sdio ? HLWD_AHB_SD1 : HLWD_AHB_SD0;
	host->mmc_host_ops.request = sdhci_hlwd_request;

	sdhci_get_property(pdev);

	/*
	 * The Wi-Fi card can't come or go while the system runs. Mark it
	 * non-removable when it's there so SDHCI doesn't check for it before
	 * every request. A Wii mini has no card so its slot stays removable.
	 */
	if (sdio &&
	    (sdhci_readl(host, SDHCI_PRESENT_STATE) & SDHCI_CARD_PRESENT))
		host->mmc->caps |= MMC_CAP_NONREMOVABLE;

	return sdhci_add_host(host);
}

static const struct of_device_id sdhci_hlwd_of_match[] = {
	{ .compatible = "nintendo,hollywood-sdhci" },
	{ }
};
MODULE_DEVICE_TABLE(of, sdhci_hlwd_of_match);

static struct platform_driver sdhci_hlwd_driver = {
	.driver = {
		.name = "sdhci-hlwd",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
		.of_match_table = sdhci_hlwd_of_match,
		.pm = &sdhci_pltfm_pmops,
	},
	.probe = sdhci_hlwd_probe,
	.remove = sdhci_pltfm_remove,
};

module_platform_driver(sdhci_hlwd_driver);

MODULE_DESCRIPTION("Nintendo Wii SDHCI OF driver");
MODULE_AUTHOR("The GameCube Linux Team, Albert Herranz");
MODULE_LICENSE("GPL v2");
