/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Nintendo Wii AHB memory buffer maintenance
 *
 * Copyright (C) 2026 Michael "Techflash" Garofalo
 */
#ifndef _ASM_POWERPC_HLWD_AHB_H
#define _ASM_POWERPC_HLWD_AHB_H

/*
 * The DMA masters on the AHB (every Hollywood DMA engine except AI/DI/SI/EXI)
 * go through buffers in the memory interface that nothing keeps coherent.
 * Neither the CPU caches nor the DMA API know about them.
 *
 * The values are the client's bit in AHMRDBI.
 */
enum hlwd_ahb_client {
	HLWD_AHB_NAND = 1,
	HLWD_AHB_AES,
	HLWD_AHB_SHA,
	HLWD_AHB_EHCI,
	HLWD_AHB_OHCI0,
	HLWD_AHB_OHCI1,
	HLWD_AHB_SD0,
	HLWD_AHB_SD1,
};

#ifdef CONFIG_WII
/*
 * Call this once the data is in memory (CPU cache already flushed), before
 * telling the client to read from memory.
 */
void hlwd_ahb_flush_to(enum hlwd_ahb_client client);

/*
 * Call this once the client has finished writing to memory, before the CPU
 * invalidates its cache and looks at the data.
 */
void hlwd_ahb_flush_from(enum hlwd_ahb_client client);
#else
static inline void hlwd_ahb_flush_to(enum hlwd_ahb_client client) { }
static inline void hlwd_ahb_flush_from(enum hlwd_ahb_client client) { }
#endif

#endif /* _ASM_POWERPC_HLWD_AHB_H */
