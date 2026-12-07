// SPDX-License-Identifier: GPL-2.0
/*
 * Intel VCA: read peer (node) memory through the NTB aperture.
 *
 * The driver maps peer memory with plx_ioremap() and historically read it
 * with plain CPU accesses. On some hosts (seen on an Intel Z370 / Coffee Lake
 * PEG root port) the peer accepts the CPU's read requests but the completions
 * never reach the root port: every read returns all-ones after a completion
 * timeout. CPU writes and the PLX DMA engine are unaffected.
 *
 * plx_remote_read() hides the difference. On first use it reads the same
 * word with the engine and with the CPU; if the CPU read works the CPU path
 * is used from then on, otherwise all reads are bounced through the engine.
 *
 * The engine path sleeps (mutex) and busy-waits for completion, so
 * plx_remote_read() must only be called from process context.
 */
#include <linux/dmaengine.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/string.h>

#include "plx_device.h"
#include "plx_hw.h"

#define PLX_REMOTE_BUF_SIZE	(2 * PAGE_SIZE)
#define PLX_REMOTE_ALIGN	64	/* PLX_DMA_ALIGN_BYTES */

static char *remote_read = "auto";
module_param(remote_read, charp, 0444);
MODULE_PARM_DESC(remote_read,
	"How to read peer memory: auto (self-test, default), cpu, dma");

static int plx_remote_dma_copy(struct plx_device *xdev, dma_addr_t dst,
			       dma_addr_t src, size_t len)
{
	struct dma_chan *ch = xdev->dma_ch;
	struct dma_async_tx_descriptor *tx;
	dma_cookie_t cookie;

	/* prep takes the channel's prep_lock, tx_submit releases it */
	tx = ch->device->device_prep_dma_memcpy(ch, dst, src, len,
						DMA_PREP_FENCE);
	if (!tx)
		return -ENOMEM;
	cookie = tx->tx_submit(tx);
	if (dma_submit_error(cookie))
		return -EIO;
	if (dma_sync_wait(ch, cookie) != DMA_COMPLETE)
		return -ETIMEDOUT;
	return 0;
}

/* remote_lock held */
static int plx_remote_read_dma(struct plx_device *xdev,
			       const void __iomem *va, void *dst, size_t len)
{
	const void __iomem *base = (const void __iomem *)
		((unsigned long)va & ~(unsigned long)(PLX_REMOTE_ALIGN - 1));
	size_t skip = va - base;
	int err;

	while (len) {
		size_t span = min_t(size_t, ALIGN(skip + len, PLX_REMOTE_ALIGN),
				    PLX_REMOTE_BUF_SIZE);
		size_t chunk = min_t(size_t, len, span - skip);

		err = plx_remote_dma_copy(xdev, xdev->remote_buf_da,
			xdev->aper.pa + (base - (const void __iomem *)xdev->aper.va),
			span);
		if (err)
			return err;
		memcpy(dst, xdev->remote_buf + skip, chunk);
		dst += chunk;
		len -= chunk;
		base += span;
		skip = 0;
	}
	return 0;
}

/* remote_lock held. Decide how this device's peer memory can be read. */
static void plx_remote_self_test(struct plx_device *xdev,
				 const void __iomem *va)
{
	const void __iomem *base = (const void __iomem *)
		((unsigned long)va & ~(unsigned long)(PLX_REMOTE_ALIGN - 1));
	u32 eng = 0, cpu = 0;
	int i, err;

	if (!strcmp(remote_read, "cpu")) {
		xdev->remote_mode = PLX_REMOTE_CPU;
		return;
	}
	if (!strcmp(remote_read, "dma")) {
		xdev->remote_mode = PLX_REMOTE_DMA;
		return;
	}

	for (i = 0; i < 3; i++) {
		err = plx_remote_read_dma(xdev, base, &eng, sizeof(eng));
		if (err) {
			dev_err(&xdev->pdev->dev,
				"peer read self-test: DMA engine read failed (%d), keeping CPU reads\n",
				err);
			xdev->remote_mode = PLX_REMOTE_CPU;
			return;
		}
		cpu = ioread32(base);
		if (cpu == eng) {
			xdev->remote_mode = PLX_REMOTE_CPU;
			return;
		}
		if (cpu == 0xffffffff)
			break;
		/* the peer changed the word between the two reads: retry */
	}
	xdev->remote_mode = PLX_REMOTE_DMA;
	dev_warn(&xdev->pdev->dev,
		 "CPU reads of peer memory do not complete on this host (cpu %08x, dma %08x): using the DMA engine for them\n",
		 cpu, eng);
}

/**
 * plx_remote_read() - copy peer memory into a local buffer
 * @xdev: device
 * @va:   address inside a mapping returned by plx_ioremap()
 * @dst:  local kernel buffer
 * @len:  bytes to copy
 *
 * Process context only. Returns 0 or a negative errno; on error @dst is
 * filled with zeroes so callers never act on stale stack data.
 */
int plx_remote_read(struct plx_device *xdev, const void __iomem *va,
		    void *dst, size_t len)
{
	int err = 0;

	if (!xdev->remote_buf) {
		memcpy_fromio(dst, va, len);
		return 0;
	}

	mutex_lock(&xdev->remote_lock);
	if (xdev->remote_mode == PLX_REMOTE_UNKNOWN)
		plx_remote_self_test(xdev, va);
	if (xdev->remote_mode == PLX_REMOTE_DMA)
		err = plx_remote_read_dma(xdev, va, dst, len);
	mutex_unlock(&xdev->remote_lock);

	if (xdev->remote_mode == PLX_REMOTE_CPU)
		memcpy_fromio(dst, va, len);
	if (err) {
		dev_err_ratelimited(&xdev->pdev->dev,
				    "peer read of %zu bytes failed: %d\n", len, err);
		memset(dst, 0, len);
	}
	return err;
}

/**
 * plx_remote_cpu_read_ok() - may the CPU read peer memory directly?
 *
 * For callers that only read back a value to flush a write and cannot
 * sleep. False until the self-test has run and passed.
 */
bool plx_remote_cpu_read_ok(struct plx_device *xdev)
{
	return !xdev->remote_buf || xdev->remote_mode == PLX_REMOTE_CPU;
}

/* Call once the DMA channel is available. Never fails the probe. */
void plx_remote_init(struct plx_device *xdev)
{
	mutex_init(&xdev->remote_lock);
	xdev->remote_mode = PLX_REMOTE_UNKNOWN;
	xdev->remote_buf = NULL;

	/* the card side reads the host through its own root port: unchanged */
	if (xdev->link_side || !xdev->dma_ch)
		return;

	xdev->remote_buf = dma_alloc_coherent(xdev->dma_ch->device->dev,
					      PLX_REMOTE_BUF_SIZE,
					      &xdev->remote_buf_da, GFP_KERNEL);
	if (!xdev->remote_buf)
		dev_warn(&xdev->pdev->dev,
			 "no bounce buffer for peer reads, CPU reads only\n");
}

void plx_remote_exit(struct plx_device *xdev)
{
	if (xdev->remote_buf && xdev->dma_ch)
		dma_free_coherent(xdev->dma_ch->device->dev,
				  PLX_REMOTE_BUF_SIZE, xdev->remote_buf,
				  xdev->remote_buf_da);
	xdev->remote_buf = NULL;
}
