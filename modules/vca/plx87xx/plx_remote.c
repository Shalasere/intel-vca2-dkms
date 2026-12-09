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
 *
 * DMA safety. The PLX DMA driver has no device_terminate_all and cannot
 * recover a hung channel (dma_hang) short of a PLX reset, so:
 *  - a source range is checked against the aperture and the A-LUT
 *    bookkeeping before anything is submitted (a read of an unmapped
 *    segment has wedged the engine on real hardware);
 *  - a channel already marked hung is not used at all;
 *  - once an engine copy has failed or timed out, the descriptor may still
 *    be live and land in remote_buf at any later time. The buffer is then
 *    quarantined for the lifetime of the device (never reused, never freed:
 *    it is deliberately leaked) and every later engine read fails at once
 *    with -EIO. A fresh buffer would not help: the next descriptor queues
 *    behind the stuck one on the single channel and times out too, holding
 *    remote_lock for another 5 s and leaking another buffer each time.
 */
#include <linux/dmaengine.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/string.h>

#include "plx_device.h"
#include "plx_hw.h"
#include "../plx87xx_dma/plx_dma.h"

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

	/*
	 * prep/submit do not look at dma_hang: they would queue the copy and
	 * dma_sync_wait() would only give up after 5 s. xdev->dma_ch always
	 * comes from plx_dma_filter(), so it is a PLX channel.
	 */
	if (plx_get_dma_hang(to_plx_dma_chan(ch)))
		return -EIO;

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

/*
 * Is [start, start + len) inside the aperture and, with the A-LUT in use,
 * inside segments that are currently mapped? Checked under alm_lock against
 * the A-LUT manager's bookkeeping, so it is a consistent snapshot; it cannot
 * stop a concurrent plx_iounmap() of the range after the check (only the
 * caller, which owns the mapping, can), nor tell whether a mapped segment
 * still translates to the peer address the caller meant.
 */
static bool plx_remote_range_ok(struct plx_device *xdev,
				const void __iomem *start, size_t len)
{
	struct plx_alm *alm = &xdev->a_lut_manager;
	u64 off, first, last, s;
	bool ok = true;

	if (!len || start < (const void __iomem *)xdev->aper.va)
		return false;
	off = start - (const void __iomem *)xdev->aper.va;
	if (len > xdev->aper.len || off > xdev->aper.len - len)
		return false;
	if (!xdev->a_lut)
		return true;

	spin_lock(&xdev->alm_lock);
	if (!alm->entries || !alm->segment_size) {
		ok = false;
		goto out;
	}
	first = div64_u64(off, alm->segment_size);
	last = div64_u64(off + len - 1, alm->segment_size);
	if (last >= alm->segments_num) {
		ok = false;
		goto out;
	}
	for (s = first; s <= last; s++) {
		u32 head = alm->entries[s].start;
		struct plx_alm_arr_entry *e = &alm->entries[head];

		/*
		 * A segment belongs to the mapping that starts at entries[].start;
		 * a cleared segment has start 0, so also check that s lies inside
		 * that mapping. counter != 0 means the hardware entry is
		 * programmed (with lazy unmap, 1 = unused but still mapped).
		 */
		if (!e->counter || s < head || s >= head + e->segments_count) {
			ok = false;
			break;
		}
	}
out:
	spin_unlock(&xdev->alm_lock);
	return ok;
}

/* remote_lock held */
static int plx_remote_read_dma(struct plx_device *xdev,
			       const void __iomem *va, void *dst, size_t len)
{
	const void __iomem *base = (const void __iomem *)
		((unsigned long)va & ~(unsigned long)(PLX_REMOTE_ALIGN - 1));
	size_t skip = va - base;
	int err;

	if (xdev->remote_dma_failed)
		return -EIO;

	/* the engine reads whole aligned spans: check what it will touch */
	if (!plx_remote_range_ok(xdev, base, ALIGN(skip + len, PLX_REMOTE_ALIGN))) {
		dev_err_ratelimited(&xdev->pdev->dev,
			"peer read %p+%zu outside the aperture or a mapped A-LUT segment: refused\n",
			va, len);
		return -EFAULT;
	}

	while (len) {
		size_t span = min_t(size_t, ALIGN(skip + len, PLX_REMOTE_ALIGN),
				    PLX_REMOTE_BUF_SIZE);
		size_t chunk = min_t(size_t, len, span - skip);

		err = plx_remote_dma_copy(xdev, xdev->remote_buf_da,
			xdev->aper.pa + (base - (const void __iomem *)xdev->aper.va),
			span);
		if (err) {
			/* quarantine remote_buf, see the comment at the top */
			xdev->remote_dma_failed = true;
			dev_err(&xdev->pdev->dev,
				"DMA engine peer read failed (%d, dma_hang %d): bounce buffer quarantined, peer reads via DMA disabled until driver reload\n",
				err, plx_get_dma_hang(to_plx_dma_chan(xdev->dma_ch)));
			return err;
		}
		memcpy(dst, xdev->remote_buf + skip, chunk);
		dst += chunk;
		len -= chunk;
		base += span;
		skip = 0;
	}
	return 0;
}

/*
 * remote_lock held. Decide how this device's peer memory can be read.
 * Returns -EFAULT (mode left undecided) if @va cannot be checked safely.
 */
static int plx_remote_self_test(struct plx_device *xdev,
				 const void __iomem *va)
{
	const void __iomem *base = (const void __iomem *)
		((unsigned long)va & ~(unsigned long)(PLX_REMOTE_ALIGN - 1));
	u32 eng = 0, cpu = 0;
	int i, err;

	if (!strcmp(remote_read, "cpu")) {
		xdev->remote_mode = PLX_REMOTE_CPU;
		return 0;
	}
	if (!strcmp(remote_read, "dma")) {
		xdev->remote_mode = PLX_REMOTE_DMA;
		return 0;
	}

	for (i = 0; i < 3; i++) {
		err = plx_remote_read_dma(xdev, base, &eng, sizeof(eng));
		if (err == -EFAULT)
			return err;	/* bad address, try again on the next read */
		if (err) {
			dev_err(&xdev->pdev->dev,
				"peer read self-test: DMA engine read failed (%d), keeping CPU reads\n",
				err);
			xdev->remote_mode = PLX_REMOTE_CPU;
			return 0;
		}
		cpu = ioread32(base);
		if (cpu == eng) {
			xdev->remote_mode = PLX_REMOTE_CPU;
			return 0;
		}
		if (cpu == 0xffffffff)
			break;
		/* the peer changed the word between the two reads: retry */
	}
	xdev->remote_mode = PLX_REMOTE_DMA;
	dev_warn(&xdev->pdev->dev,
		 "CPU reads of peer memory do not complete on this host (cpu %08x, dma %08x): using the DMA engine for them\n",
		 cpu, eng);
	return 0;
}

/**
 * plx_remote_read() - copy peer memory into a local buffer
 * @xdev: device
 * @va:   address inside a mapping returned by plx_ioremap()
 * @dst:  local kernel buffer
 * @len:  bytes to copy
 *
 * Process context only. Returns 0 or a negative errno; on error @dst is
 * filled with zeroes so callers never act on stale stack data. Callers
 * must check the return value: zeroes are not data. After an engine
 * failure every engine read returns -EIO at once.
 */
int plx_remote_read(struct plx_device *xdev, const void __iomem *va,
		    void *dst, size_t len)
{
	int err = 0;

	if (!xdev->remote_buf) {
		plx_rid_lut_fix_slot0(xdev);
		memcpy_fromio(dst, va, len);
		return 0;
	}

	/* fail fast: do not queue behind a holder that is timing out */
	if (READ_ONCE(xdev->remote_mode) == PLX_REMOTE_DMA &&
	    READ_ONCE(xdev->remote_dma_failed)) {
		memset(dst, 0, len);
		return -EIO;
	}

	mutex_lock(&xdev->remote_lock);
	if (!xdev->remote_buf) {
		/* plx_remote_exit() ran after the unlocked check above */
		mutex_unlock(&xdev->remote_lock);
		memset(dst, 0, len);
		return -ENODEV;
	}
	if (xdev->remote_mode == PLX_REMOTE_UNKNOWN) {
		/* the EEPROM reload at node power-up re-enables entry 0 */
		plx_rid_lut_fix_slot0(xdev);
		err = plx_remote_self_test(xdev, va);
	}
	if (!err && xdev->remote_mode == PLX_REMOTE_DMA)
		err = plx_remote_read_dma(xdev, va, dst, len);
	mutex_unlock(&xdev->remote_lock);

	if (!err && xdev->remote_mode == PLX_REMOTE_CPU) {
		/* a node reset since the last read may have set entry 0 again */
		plx_rid_lut_fix_slot0(xdev);
		memcpy_fromio(dst, va, len);
	}
	if (err) {
		/* engine failures were logged once, unconditionally */
		dev_dbg_ratelimited(&xdev->pdev->dev,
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
	xdev->remote_dma_failed = false;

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
	/* wait for a reader inside plx_remote_read_dma() */
	mutex_lock(&xdev->remote_lock);
	/* a failed copy may still land in it: leak it on purpose */
	if (xdev->remote_buf && xdev->remote_dma_failed)
		dev_warn(&xdev->pdev->dev,
			 "leaking quarantined peer-read bounce buffer\n");
	else if (xdev->remote_buf && xdev->dma_ch)
		dma_free_coherent(xdev->dma_ch->device->dev,
				  PLX_REMOTE_BUF_SIZE, xdev->remote_buf,
				  xdev->remote_buf_da);
	xdev->remote_buf = NULL;
	mutex_unlock(&xdev->remote_lock);
}
