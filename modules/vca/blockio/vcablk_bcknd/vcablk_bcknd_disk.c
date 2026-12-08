/*
 * Intel VCA Software Stack (VCASS)
 *
 * Copyright(c) 2016-2017 Intel Corporation.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 2, as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details.
 *
 * The full GNU General Public License is included in this distribution in
 * the file called "COPYING".
 *
 * Intel VCA Block IO driver.
 */
#include <linux/kernel.h>
#include <linux/wait.h>
#include <linux/slab.h>
#include <linux/kthread.h>
#include <linux/miscdevice.h>
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/delay.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>

#ifdef TEST_BUILD
#include "vcablk_test_hw_ops.h"
#else
#include "plx_hw_ops_blockio.h"
#endif

#include "vcablk_common/vcablk_common.h"
#include "vcablk_bcknd_hal.h"
#include "vcablk_bcknd_disk.h"
#include "vcablk_bcknd_media.h"
#include "../vcablk/vcablk_pool.h"

//#define BLOCKIO_FORCE_MEMCPY
/*
 * BLOCKIO_FORCE_DMA_SYNC stays a compile-time switch (on). The asynchronous
 * path (#else branch in vcablk_bcknd_transfer_device()) is not safe to offer
 * as a module parameter yet. Before it can be:
 *  - DMA errors are not reported: vcablk_bcknd_dma_async() sets
 *    tx->callback, not callback_result, and plx87xx_dma calls callbacks
 *    without a result, so a failed copy completes the request with ret 0
 *    (silent corruption). Needs callback_result support in plx87xx_dma and
 *    a check in vca_bcknd_callback_dma().
 *  - On a mid-request error vcablk_bcknd_transfer() iounmaps the node
 *    window while earlier chunks of that request may still be in flight;
 *    the A-LUT entry can be reused for another mapping under a running DMA.
 *    It must wait for (or count) outstanding chunks before unmapping.
 *  - vcablk_bcknd_buffer_deinit() clears tx->callback without
 *    synchronising with plx_dma_cleanup(), which may be calling it.
 *  - The same channel is used by read_remote(); plx_dma_cleanup() runs
 *    callbacks from prep/tx_status, i.e. inside read_remote() with
 *    plx87xx locks held. vca_bcknd_callback_dma() is atomic-safe today
 *    (iounmap uses a spinlock, then only enqueue + wake_up) and must stay
 *    so: no read_remote, send_resp_lock or media I/O may move into it.
 *  - transfer_ring is a lock-free single-producer ring. In sync mode the
 *    only producer is the request thread; with async DMA the callback
 *    (DMA cleanup context) and vcablk_bcknd_discard_transfer() (request
 *    thread) would both produce: needs a spinlock around the enqueue.
 */
#define BLOCKIO_FORCE_DMA_SYNC

#define VCABLK_MAX_TRANSFERS_PER_REQUEST	256
#define VCABLK_MAX_SYNCS_PER_REQUEST		2
#define VCABLK_MAX_PARTS_PER_REQUEST	(VCABLK_MAX_TRANSFERS_PER_REQUEST+VCABLK_MAX_SYNCS_PER_REQUEST)

/* Previously vcalbk_bcknd_disk::transfer_buffer_pool had 259 preallocated transfer parameters (transfer_parameter_t),
 * with one DMA memory page for each transfer param.
 * Those DMA pages are scarce resource. Fortunately, for disk-based (as opposed to ram-based) vcablk disks
 * we could greatly decrease the number of DMA pages (tested for as low as 4 pages) without significant drop
 * of performance. For simplicity, this number is a bit higher to accomodate also ramdisks without separate
 * handling. (Ramdisk tests were not done yet).
 *
 * Currently transfer_buffer_pool size is small.
 * When given request needs more than VCABLK_TRANSFER_RING_SIZE pages,
 * it simply waits (on vcablk_bcknd_get_transfer_param() call)
 * for previously used page to be returned to pool.
 * Performance is kept because disk speed is the bottleneck.
 * (only one DMA transfer is physically active at the moment)
 *
 * transfer_ring stores exactly the same buffers as transfer_buffer_pool, so these two are of equal size now.
 */
#define VCABLK_TRANSFER_RING_SIZE		16

/* completions held back while the frontend's completion ring is full */
#define VCABLK_RESP_BACKLOG		64

#define TIMEOUT_POOL_POP_MS		30000 /* quite huge because of disk over network could be used */
#define TIMEOUT_END_THREADS_MS		10000

/* io-mappings pool is shared with vop module, thus we couldn't simply wait on waitqueue;
 * so, we split allowed wait-time (TIMEOUT_IOREMAP_MS) into IOREMAP_ATTEMPTS slices; */
#define TIMEOUT_IOREMAP_MS	3000
#define IOREMAP_ATTEMPTS	10

typedef struct {
	void *buffer;
	size_t buffer_size;
	dma_addr_t buffer_phys_da;
} vcablk_buffer;

typedef struct {
	struct vcablk_bcknd_disk *bckd;
	unsigned long sector;
	unsigned long nsec;
	void *remapped;
	int response_cookie;
	u32 req_seq; /* vcablk_bcknd_disk::request_seq of the owning request */
	bool is_write;
	bool do_flush;
} callback_param_t;

typedef struct {
	callback_param_t callback_param;
	vcablk_buffer buffer;
	/* Keep to close waiting callback before deinit DMA engine. */
	struct dma_async_tx_descriptor *tx;
} transfer_parameters_t;

/*
 * The internal representation of our bcknd device.
 */
struct vcablk_bcknd_disk {
	struct vcablk_bcknd_dev *bdev;
	int bcknd_id;
	unsigned sectors_num;		/* Number of linear sectors */
	int hardsect_size;		/* Size of disk sector */
	enum disk_state state;
	struct vcablk_media *media;

	wait_queue_head_t probe_queue;

	/* Request IRQ */
	int request_db;
	void *request_irq;
	struct task_struct *request_process_thread;
	wait_queue_head_t request_wq;
	wait_queue_head_t threads_exit_wq;
	atomic_t threads_count;

	/* DMA callback handling */
	struct task_struct *transfer_thread; /* DMA callback consumer */
	wait_queue_head_t   transfer_wq;
	struct vcablk_ring *transfer_ring;

	struct mutex send_resp_lock; /* vcablk_bcknd_disk_send_response lock */
	__u16 completion_last_add; /* host copy: the backend is the only writer */
	/* under send_resp_lock: completions not yet in the completion ring */
	struct {
		__u16 cookie;
		__s8 ret;
	} resp_backlog[VCABLK_RESP_BACKLOG];
	unsigned int resp_backlog_n;
	bool resp_stalled;	/* ring was full for 2 s; logged once */

	/* request thread only */
	u32 request_seq;
	/* completion context only (transfer thread, or inline for memcpy) */
	u32 pending_err_seq;
	int pending_err;	/* first error of a chunk of request pending_err_seq */
	atomic_t request_pending; /* set by the request doorbell */

	/* Access to front page */
	int done_db;
	struct vcablk_ring *request_ring;
	__u16 request_ring_nums;
	struct vcablk_ring *completion_ring;
	__u16 completion_ring_num_elems;

	/* hw access */
	struct plx_blockio_hw_ops* hw_ops;
	wait_queue_head_t ioremap_wq;

	__u16 request_last_used;

	struct vcablk_request request_buff[VCABLK_MAX_PARTS_PER_REQUEST];

	vcablk_pool_t *transfer_buffer_pool;
	wait_queue_head_t transfer_buffer_pool_wq;

};

static void vcablk_bcknd_buffer_deinit(vcablk_pool_t *vcablk_buffer_pool, struct dma_chan *dma_ch)
{
	vcablk_buffer *buffer;
	void* ptr = NULL;
	int iter = 0;
	vcablk_pool_foreach_all(ptr, vcablk_buffer_pool, iter) {
		transfer_parameters_t *data = (transfer_parameters_t*)ptr;
		if(data->tx) {
			/* Disable DMA Async Callbacks from cleanup DMA, when transfer
			 * not finished correct (dma hang etc.) */
			data->tx->callback = NULL;
			data->tx->callback_param = NULL;
			data->tx = NULL;
		}
		buffer = &data->buffer;
		if (buffer->buffer) {
			if (buffer->buffer_phys_da && dma_ch) {
				dma_unmap_single(dma_ch->device->dev,
						buffer->buffer_phys_da,
						buffer->buffer_size,
						DMA_BIDIRECTIONAL);

				buffer->buffer_phys_da = 0;
			}
			free_pages((unsigned long)buffer->buffer,
					get_order(buffer->buffer_size));
			buffer->buffer = NULL;
		}
	}
}

static int vcablk_bcknd_buffer_init(struct dma_chan *dma_ch, vcablk_pool_t *vcablk_buffer_pool)
{
	/* Always use intermediate buffer */
	vcablk_buffer *buffer;
	void *ptr = NULL;
	int iter;

	if (!dma_ch) {
		printk(KERN_DEBUG "%s: Use MEMCPY buffer\n", __func__);
	}

	/* will allocate one DMA page for each transfer param */
	vcablk_pool_foreach_all(ptr, vcablk_buffer_pool, iter) {
		transfer_parameters_t *data = (transfer_parameters_t*)ptr;
		buffer = &data->buffer;

		buffer->buffer = NULL;
		buffer->buffer_size = 0;
		buffer->buffer_phys_da = 0;

		buffer->buffer_size = PAGE_SIZE;
		BUG_ON(!(buffer->buffer_size >> SECTOR_SHIFT));
		buffer->buffer = (void *)__get_free_pages(GFP_KERNEL | GFP_DMA,
				get_order(buffer->buffer_size));
		if (!buffer->buffer)
			goto error;

		if (dma_ch) {
			buffer->buffer_phys_da = dma_map_single(
				dma_ch->device->dev,
				buffer->buffer,
				buffer->buffer_size,
				DMA_BIDIRECTIONAL);
			if (dma_mapping_error(dma_ch->device->dev, buffer->buffer_phys_da)) {
				buffer->buffer_phys_da = 0;
				goto error;
			}
		}
	}
	return 0;
error:
	vcablk_bcknd_buffer_deinit(vcablk_buffer_pool, dma_ch);
	return -EIO;
}

/*
 * Move queued completions into the frontend's completion ring, oldest
 * first, while it has room. With @wait, sleep up to ~2 s for room.
 * Caller holds send_resp_lock. Returns the number still queued.
 */
static unsigned int
vcablk_bcknd_disk_flush_responses_locked(struct vcablk_bcknd_disk *bckd,
		bool wait)
{
	struct vcablk_ring *completion_ring = (struct vcablk_ring *)bckd->completion_ring;
	__u16 num_elems = bckd->completion_ring_num_elems;
	__u16 last_add = bckd->completion_last_add;
	struct vcablk_completion *ack;
	int sleep_counter = 200; /* Wait 2 seconds */
	unsigned int sent = 0;
	__u16 last_used;

	if (!bckd->resp_backlog_n)
		return 0;

	last_used = vcablk_rd(bckd->bdev, &completion_ring->last_used);
	while (sent < bckd->resp_backlog_n) {
		if (VCA_RB_BUFF_FULL(last_add, last_used, num_elems)) {
			/* the cached index may be stale: look again */
			last_used = vcablk_rd(bckd->bdev, &completion_ring->last_used);
			if (VCA_RB_BUFF_FULL(last_add, last_used, num_elems)) {
				if (!wait || --sleep_counter <= 0)
					break;
				msleep(10);
				continue;
			}
		}

		pr_debug("%s:  cookie %u, ret %i \n", __func__,
				bckd->resp_backlog[sent].cookie,
				bckd->resp_backlog[sent].ret);

		ack = VCABLK_RB_GET_COMPLETION(last_add, num_elems, completion_ring->elems);
		/* Write to ACK buffer */
		iowrite8(bckd->resp_backlog[sent].ret, &ack->ret);
		iowrite16(bckd->resp_backlog[sent].cookie, &ack->cookie);
		wmb();
		last_add = VCA_RB_COUNTER_ADD(last_add, 1, num_elems);
		iowrite16(last_add, &completion_ring->last_add);
		bckd->completion_last_add = last_add;
		wmb();
		++sent;
	}

	if (sent) {
		bckd->resp_backlog_n -= sent;
		memmove(bckd->resp_backlog, bckd->resp_backlog + sent,
				bckd->resp_backlog_n * sizeof(bckd->resp_backlog[0]));
		/* Send IRQ done */
		bckd->hw_ops->send_intr(bckd->bdev->mdev.parent, bckd->done_db);
	}

	if (bckd->resp_backlog_n && !bckd->resp_stalled) {
		bckd->resp_stalled = true;
		pr_err("%s: disk %i: completion ring full for 2 s (num_elems %u "
				"last_add %u last_used %u), %u completion(s) deferred\n",
				__func__, bckd->bcknd_id, num_elems, last_add,
				last_used, bckd->resp_backlog_n);
	} else if (!bckd->resp_backlog_n && bckd->resp_stalled) {
		bckd->resp_stalled = false;
		pr_info("%s: disk %i: completion ring drained, deferred "
				"completions delivered\n", __func__, bckd->bcknd_id);
	}

	return bckd->resp_backlog_n;
}

/* Retry deferred completions without waiting (request thread, periodic). */
static void
vcablk_bcknd_disk_flush_responses(struct vcablk_bcknd_disk *bckd)
{
	if (!READ_ONCE(bckd->resp_backlog_n))
		return;
	mutex_lock(&bckd->send_resp_lock);
	vcablk_bcknd_disk_flush_responses_locked(bckd, false);
	mutex_unlock(&bckd->send_resp_lock);
}

/*
 * Queue a completion for @cookie and push it to the frontend. If the
 * completion ring stays full (frontend not draining), the completion is kept
 * and delivered later, in order, instead of being lost. Returns -EIO only if
 * the completion had to be dropped (backlog full).
 */
static int
vcablk_bcknd_disk_send_response(struct vcablk_bcknd_disk *bckd,
		__u16 cookie, int ret)
{
	int err = 0;

	/* the wire field is __s8: never let an errno truncate to 0 (success) */
	if (ret < S8_MIN || ret > S8_MAX)
		ret = -EIO;

	/*
	 * Reading the peer's ring index may sleep (see vcablk_rd()), and this
	 * function sleeps while the ring is full anyway: a mutex, not a spinlock.
	 */
	mutex_lock(&bckd->send_resp_lock);

	if (bckd->resp_backlog_n >= VCABLK_RESP_BACKLOG)
		vcablk_bcknd_disk_flush_responses_locked(bckd, false);

	if (bckd->resp_backlog_n >= VCABLK_RESP_BACKLOG) {
		pr_err_ratelimited("%s: disk %i: completion backlog full, "
				"DROPPING completion cookie %u ret %i\n",
				__func__, bckd->bcknd_id, cookie, ret);
		err = -EIO;
		goto exit;
	}

	bckd->resp_backlog[bckd->resp_backlog_n].cookie = cookie;
	bckd->resp_backlog[bckd->resp_backlog_n].ret = (__s8)ret;
	++bckd->resp_backlog_n;

	/* once stalled, do not block every caller for another 2 s */
	vcablk_bcknd_disk_flush_responses_locked(bckd, !bckd->resp_stalled);

exit:
	mutex_unlock(&bckd->send_resp_lock);
	return err;
}

static void vca_bcknd_complete_transfer(transfer_parameters_t *dma_args)
{
	int err = 0;
	callback_param_t *data = &dma_args->callback_param;
	vcablk_buffer *buffer = &dma_args->buffer;
	pr_debug("%s: buffer:%p, sector:%lu, response_cookie:%i, do_flush:%i, is_write:%i",
		__func__, buffer->buffer, data->sector, data->response_cookie,
		data->do_flush, data->is_write);

	dma_args->tx = NULL;

	if (data->is_write) {
		err = vcablk_media_transfer(data->bckd->media, data->sector, data->nsec, buffer->buffer, 1);
		if (err) {
			printk(KERN_ERR "%s: Can not write data buffer, after DMA write: sector: %lu err %d",
				__func__, data->sector, err);
			/*
			 * Only the last chunk of a request sends the completion:
			 * remember the first error of the earlier ones for it.
			 * Chunks complete in submission order (one ring, one
			 * consumer), so a different seq means a new request.
			 */
			if (!data->bckd->pending_err ||
			    data->bckd->pending_err_seq != data->req_seq) {
				data->bckd->pending_err = err;
				data->bckd->pending_err_seq = data->req_seq;
			}
		}
	}

	if (data->response_cookie >= 0) {
		if (!err && data->bckd->pending_err &&
		    data->bckd->pending_err_seq == data->req_seq)
			err = data->bckd->pending_err;
		data->bckd->pending_err = 0;
		/* TODO: consider proper flush, not just sync */
		if (!err && data->do_flush)
			err = vcablk_media_sync(data->bckd->media);
		vcablk_bcknd_disk_send_response(data->bckd, data->response_cookie, err);
	}

	vcablk_pool_push(data->bckd->transfer_buffer_pool, dma_args);
	wake_up(&data->bckd->transfer_buffer_pool_wq);
}

static void vca_bcknd_callback_dma(void *arg)
{
	transfer_parameters_t *dma_args = (transfer_parameters_t *) arg;
	callback_param_t *data = &dma_args->callback_param;
	struct vcablk_bcknd_disk *bckd = data->bckd;
	struct vcablk_ring *ring = bckd->transfer_ring;
	vcablk_buffer *buffer = &dma_args->buffer;
	__u16 size, last_add, last_used;

	if (data->remapped) {
		bckd->bdev->hw_ops->iounmap(bckd->bdev->mdev.parent, data->remapped);
		wake_up_all(&bckd->ioremap_wq);
		data->remapped = NULL;
	}

	if (!bckd->transfer_thread || !ring) {
		/* BLOCKIO_FORCE_MEMCPY == 1 */
		vca_bcknd_complete_transfer(dma_args);
		return;
	}

	size = ring->num_elems;
	last_add = READ_ONCE(ring->last_add);
	last_used = READ_ONCE(ring->last_used);
	if (unlikely(VCA_RB_BUFF_FULL(last_add, last_used, size))) {
		pr_err("%s: ring buffer is full!, it is unhandled error, resource leak will occur\n", __func__);
		return;
	}

	pr_debug("%s: buffer:%p, sector:%lu, response_cookie:%i, do_flush:%i, is_write:%i",
		__func__, buffer->buffer, data->sector, data->response_cookie,
		data->do_flush, data->is_write);

	/* put work item into buffer */
	((transfer_parameters_t **) ring->elems)[VCA_RB_COUNTER_TO_IDX(last_add, size)] = dma_args;
	smp_wmb();
	WRITE_ONCE(ring->last_add, VCA_RB_COUNTER_ADD(last_add, 1, size));
	wake_up(&bckd->transfer_wq);
	pr_debug("%s: enqueued\n", __func__);
}

/*
 * Give back a transfer buffer that was taken from the pool but never reached
 * the DMA callback. vcablk_pool is lock-free with a single producer (the
 * completion path), so return it through that path as a no-op chunk rather
 * than pushing it from the request thread.
 */
static void vcablk_bcknd_discard_transfer(transfer_parameters_t *transfer_params)
{
	transfer_params->callback_param.response_cookie = -1;
	transfer_params->callback_param.remapped = NULL;
	transfer_params->callback_param.is_write = false;
	transfer_params->callback_param.do_flush = false;
	vca_bcknd_callback_dma(transfer_params);
}

static transfer_parameters_t
*vcablk_bcknd_get_transfer_param(struct vcablk_bcknd_disk *bckd)
{
	transfer_parameters_t *result = NULL;
	while(result == NULL) {
		result = vcablk_pool_pop(bckd->transfer_buffer_pool, NULL);
		if (result != NULL) {
			BUG_ON(result->tx);
			break;
		}
		while (wait_event_interruptible_timeout(
				bckd->transfer_buffer_pool_wq,
				vcablk_is_available(bckd->transfer_buffer_pool),
				msecs_to_jiffies(TIMEOUT_POOL_POP_MS)) <= 0) {
			WARN_ONCE(1, "%s: Can not get dma_param! TIMEOUT 30 seconds, "
					"Try pool again!\n", __func__);
		}
	}
	return result;
}

static void *vcablk_bcknd_ioremap(struct vcablk_bcknd_disk *bckd,
		dma_addr_t phys_buff, size_t len)
{
	int i, timeout = msecs_to_jiffies(TIMEOUT_IOREMAP_MS) / IOREMAP_ATTEMPTS;
	struct vcablk_bcknd_dev *bdev = bckd->bdev;
	void *remapped = NULL;

	for (i = 0; !remapped && i < IOREMAP_ATTEMPTS; ++i)
		wait_event_interruptible_timeout(
			bckd->ioremap_wq,
			(remapped = bdev->hw_ops->ioremap(bdev->mdev.parent, phys_buff, len)) != NULL,
			timeout);

	return remapped;
}

static int
vcablk_bcknd_transfer_device(struct vcablk_bcknd_disk *bckd,
		transfer_parameters_t *transfer_params,
		void *remapped,
		unsigned long bytes)
{
	int ret = 0;
	bool write = transfer_params->callback_param.is_write;

	if (!bckd->bdev->dma_ch) {
		/* MEMCPY */
		if (write) {
			memcpy_fromio(transfer_params->buffer.buffer, remapped, bytes);
		} else {
			memcpy_toio(remapped, transfer_params->buffer.buffer, bytes);
			wmb();
			ioread8(remapped + bytes -1);
		}
		vca_bcknd_callback_dma(transfer_params);
	} else {
#ifdef BLOCKIO_FORCE_DMA_SYNC
		/* DMA SYNC */
		if (write) {
			ret = vcablk_bcknd_dma_sync(bckd->bdev->dma_ch,
					transfer_params->buffer.buffer_phys_da,
					bckd->bdev->hw_ops->bar_va_to_pa(bckd->bdev->mdev.parent, remapped),
					bytes);
		} else {
			ret = vcablk_bcknd_dma_sync(bckd->bdev->dma_ch,
					bckd->bdev->hw_ops->bar_va_to_pa(bckd->bdev->mdev.parent, remapped),
					transfer_params->buffer.buffer_phys_da,
					bytes);
		}

		if (!ret) {
			vca_bcknd_callback_dma(transfer_params);
		} else if (ret > 0) {
			/* dma_sync_wait() status (DMA_ERROR...), not an errno */
			ret = -EIO;
		}
#else /* BLOCKIO_FORCE_DMA_SYNC */
		/* DMA ASYNC */
		dma_cookie_t dma_cookie = 0;

		BUG_ON(transfer_params->tx);

		if (write) {
			dma_cookie = vcablk_bcknd_dma_async(bckd->bdev->dma_ch,
					transfer_params->buffer.buffer_phys_da,
					bckd->bdev->hw_ops->bar_va_to_pa(bckd->bdev->mdev.parent, remapped),
					bytes, vca_bcknd_callback_dma, transfer_params, &transfer_params->tx);
		} else {
			dma_cookie = vcablk_bcknd_dma_async(bckd->bdev->dma_ch,
					bckd->bdev->hw_ops->bar_va_to_pa(bckd->bdev->mdev.parent, remapped),
					transfer_params->buffer.buffer_phys_da,
					bytes, vca_bcknd_callback_dma, transfer_params, &transfer_params->tx);
		}

		if (dma_submit_error(dma_cookie)) {
			printk(KERN_ERR "%s: DMA transfer error %i Backend %i "
					"DMA error occurred, dma cookie: %d.\n",
					__func__, ret, bckd->bcknd_id, dma_cookie);
			ret = -ENOMEM;
		}
#endif /* BLOCKIO_FORCE_DMA_SYNC */
	}
	return ret;
}

static int vcablk_bcknd_transfer(struct vcablk_bcknd_disk *bckd,
		unsigned long sector,
		unsigned long sectors_num,
		__u64 phys_buff,
		int write,
		int response_cookie,
		bool do_flush)
{
	int ret = 0;
	uintptr_t offset_ptr;
	void *remapped = vcablk_bcknd_ioremap(bckd, phys_buff, sectors_num << SECTOR_SHIFT);
	if (!remapped) {
		printk(KERN_ERR "%s: Can not remap memory: phys_buff %llu, "
				"sector %lu, sectors_num %lu\n",
				__func__, phys_buff, sector, sectors_num);
		return -EIO;
	}

	offset_ptr = (uintptr_t)remapped;
	while (sectors_num) {
		unsigned long nsec;
		unsigned long bytes;
		transfer_parameters_t *transfer_params = vcablk_bcknd_get_transfer_param(bckd);
		if (!transfer_params) {
			printk(KERN_ERR "%s: Can not get dma_param, request type %i,"
					"TIMEOUT on dma_buffer_pool, request_cookie: %i\n",
					__func__, write, response_cookie);
			ret = -ENOMEM;
			break;
		}

		nsec = min(sectors_num, transfer_params->buffer.buffer_size >> SECTOR_SHIFT);
		bytes = nsec << SECTOR_SHIFT;
		sectors_num -= nsec;

		if (!sectors_num) {
			/* Last buffer */
			transfer_params->callback_param.response_cookie = response_cookie;
			transfer_params->callback_param.remapped = remapped;
			transfer_params->callback_param.do_flush = do_flush;
		} else {
			transfer_params->callback_param.response_cookie = -1;
			transfer_params->callback_param.remapped = NULL;
			transfer_params->callback_param.do_flush = false;
		}
		transfer_params->callback_param.bckd = bckd;
		transfer_params->callback_param.req_seq = bckd->request_seq;
		transfer_params->callback_param.sector = sector;
		transfer_params->callback_param.nsec = nsec;
		transfer_params->callback_param.is_write = write;

		pr_debug("%s: phys_buff: %llu, sectors_num: %lu, nsec: %lu, bytes: %lu,"
				" write: %i, response_cookie %i", __func__, phys_buff,
				sectors_num, nsec, bytes, write,
				transfer_params->callback_param.response_cookie);

		if (!write) {
			ret = vcablk_media_transfer(bckd->media, sector, nsec,
					transfer_params->buffer.buffer, write);
			if (ret) {
				printk(KERN_ERR "%s: error in vcablk_media_transfer: %d", __func__, ret);
				vcablk_bcknd_discard_transfer(transfer_params);
				break;
			}
		}

		ret = vcablk_bcknd_transfer_device(bckd, transfer_params,
				(void *) offset_ptr, bytes);

		if (ret) {
			printk(KERN_ERR "%s: DMA transfer error %i Backend %i "
					"response_cookie %i.\n",
					__func__, ret, bckd->bcknd_id, response_cookie);
			/* the callback was not called: give the buffer back */
			vcablk_bcknd_discard_transfer(transfer_params);
			break;
		}

		sector += nsec;
		offset_ptr += bytes;
	}

	if (ret) {
		/* When exit with error, some started transfer by DMA can still
		 * work in background! */
		printk(KERN_ERR "%s: DMA transfer error in background! ret %i\n",
				__func__, ret);
		bckd->bdev->hw_ops->iounmap(bckd->bdev->mdev.parent, remapped);
		wake_up_all(&bckd->ioremap_wq);
	}
	return ret;
}

enum disk_state
vcablk_bcknd_disk_get_state(struct vcablk_bcknd_disk *bckd)
{
	return bckd->state;
}

const struct vcablk_media*
vcablk_bcknd_disk_get_media(struct vcablk_bcknd_disk *bckd)
{
	return bckd->media;
}

const int
vcablk_bcknd_disk_get_id(struct vcablk_bcknd_disk *bckd)
{
	return bckd->bcknd_id;
}

wait_queue_head_t *
vcablk_bcknd_disk_get_probe_queue(struct vcablk_bcknd_disk *bckd)
{
	return &bckd->probe_queue;
}

static int
vcablk_bcknd_disk_request_get_info(struct vcablk_bcknd_disk *bckd,
		struct vcablk_request *request_buff, __u16 size,
		__u16 *out_cookie, __u8 *out_type,
		__u64 *out_sector, __u64 *out_sectors_num,
		bool *out_sync_before, bool *out_sync_after)
{
	int err = 0;
	struct vcablk_request *request;
	__u64 check_sector;
	__u16 id = 0;

	if (!size) {
		pr_err("%s: Request is empty!\n", __func__);
		return -EIO;
	}

	request = &request_buff[0];
	*out_cookie = request->cookie;
	*out_sectors_num = 0;
	*out_sync_before = false;
	*out_sync_after = (request_buff[size-1].request_type == REQUEST_SYNC);
	if (request->request_type == REQUEST_SYNC) {
		if (size == 1) {
			*out_sector = 0;
			*out_type = REQUEST_SYNC;
			return 0;
		}
		*out_sync_before = true;
		++request; // ok since size > 1
	}
	check_sector = request->sector;
	*out_sector = check_sector;
	*out_type = request->request_type;

	switch (*out_type) {
	case REQUEST_READ:
	case REQUEST_WRITE:
	case REQUEST_SYNC:
		break;
	default:
		pr_err("%s: Unexpected request_type: %u sector %llu, size %i, cookie %u\n",
			__func__, *out_type, *out_sector, size, *out_cookie);
		return -EIO;
	}

	/* Check request consistency */
	for (id = 0; id < size; ++id) {
		request = request_buff + id;

		if (*out_cookie != request->cookie) {
			err = -EIO;
			pr_err("%s: Request error %i Backend %i "
				"Incorrect cookie %i expected %i request %i/%i\n", __func__,
				err, bckd->bcknd_id, request->cookie, *out_cookie, id, size);
			/* Ignore requests to next cookie */
			break;
		}

		/* First and last request part is allowed to be SYNC,
		 * and thus have different request_type.
		 * Additionaly, such sectors do not carry information
		 * about sector numbers and should not be considered for
		 * request->sector or request->sectors_num computation. */
		if (request->request_type == REQUEST_SYNC && (id == 0 || id+1 == size)) {
			continue;
		}

		if (*out_type != request->request_type) {
			err = -EIO;
			pr_err("%s: Request error %i Backend %i cookie %i"
				"Incorrect request type %i expected %i request %i/%i\n",
				__func__, err, bckd->bcknd_id, request->cookie,
				request->request_type, *out_type, id, size);
			/* Ignore requests to next cookie */
			break;
		}

		if (check_sector != request->sector) {
			err = -EIO;
			pr_err("%s: Request error %i Backend %i cookie %i"
				"Incorrect request sector %llu expected %llu request %i/%i\n",
				__func__, err, bckd->bcknd_id, request->cookie,
				request->sector, check_sector, id, size);
			/* Ignore requests to next cookie */
			break;
		}

		check_sector += request->sectors_num;
		*out_sectors_num += request->sectors_num;
	}

	return err;
}

static int
vcablk_bcknd_disk_request(struct vcablk_bcknd_disk *bckd,
		struct vcablk_request *request_buff, __u16 size)
{
	int err = 0;
	struct vcablk_request *request;
	__u16 req_cookie = 0;
	__u64 req_sector;
	__u64 req_sectors_num;
	__u8  req_type;
	__u16 id = 0;
	__u16 end_id = size;
	int write = 0;
	bool sync_before;
	bool sync_after;

	/* to be set for last request part */
	bool do_flush = false;
	int response_cookie = -1;

	err = vcablk_bcknd_disk_request_get_info(bckd, request_buff, size,
		&req_cookie, &req_type, &req_sector, &req_sectors_num,
		&sync_before, &sync_after);
	if (err)
		goto send_response;

	write = (req_type == REQUEST_WRITE);
	/* tags this request's chunks for error accumulation in completion */
	++bckd->request_seq;

	pr_debug("%s: cookie %u, requests %i, sector %lu, sectors %lu,"
				" req_type %i, syncb %i, synca %i\n", __func__, req_cookie, size,
				(size_t)req_sector, (size_t)req_sectors_num, req_type,
				sync_before, sync_after);

	if (sync_before) {
		++id;
		WARN_ONCE(1, "%s: SYNC not fully implemented for ASYNC DMA!\n", __func__);
		pr_debug("%s: cookie %u request 0/%i physBuff 0x%p, req_type %i\n",
				__func__, req_cookie, size,
				(void*) request_buff->phys_buff, request_buff->request_type);
		err = vcablk_media_sync(bckd->media);
		/* there will be no other request part to send response if size==1 */
		if (err || size == 1)
			goto send_response;
	}
	if (sync_after)
		--end_id;

	for ( ; id < end_id; ++id) {
		request = request_buff + id;
		pr_debug("%s: cookie %u request %i/%i sector %lu, sectors %lu, "
			"physBuff 0x%p, req_type %i\n", __func__, req_cookie, id, size,
			(size_t)request->sector, (size_t)request->sectors_num,
			(void*)request->phys_buff, request->request_type);

		if (id + 1 >= end_id) {
			response_cookie = req_cookie;
			do_flush = sync_after;
		}

		err = vcablk_bcknd_transfer(
						bckd,
						request->sector,
						request->sectors_num,
						request->phys_buff,
						write,
						response_cookie,
						do_flush);

		if (err) {
			printk(KERN_ERR "%s: Request error %i Backend %i cookie %i\n",
				__func__, err, bckd->bcknd_id, req_cookie);
			/* Ignore requests to next cookie */
			break;
		}
	}

	if (err) {
send_response:
		vcablk_bcknd_disk_send_response(bckd, req_cookie, err);
	}

	return err;
}

/*
 * Copy @n request ring entries starting at counter @first into @dst, with one
 * read_remote() per contiguous span (two if the span wraps). @n <= ring size.
 */
static int
vcablk_bcknd_disk_read_requests(struct vcablk_bcknd_disk *bckd,
		struct vcablk_request *dst, __u16 first, unsigned int n)
{
	struct vcablk_ring *ring_req = bckd->request_ring;
	unsigned int nums = bckd->request_ring_nums;
	unsigned int idx = VCA_RB_COUNTER_TO_IDX(first, nums);
	unsigned int n1 = min(n, nums - idx);
	int err;

	err = bckd->hw_ops->read_remote(bckd->bdev->mdev.parent,
			VCABLK_RB_GET_REQUEST(first, nums, ring_req->elems),
			dst, n1 * sizeof(struct vcablk_request));
	if (!err && n > n1)
		err = bckd->hw_ops->read_remote(bckd->bdev->mdev.parent,
				VCABLK_RB_GET_REQUEST(0, nums, ring_req->elems),
				dst + n1, (n - n1) * sizeof(struct vcablk_request));
	rmb();
	return err;
}

/* Get next single request form requests ring.
 * RETURN: Number of elements in request, if not request then return 0.
 * Returns 0 without consuming anything if the ring cannot be read. */
static __u16
vcablk_bcknd_disk_get_next_request(struct vcablk_bcknd_disk *bckd,
		struct vcablk_request *request_buff, __u16 last_add)
{
	__u16 size = 0;
	__u16 last_used = bckd->request_last_used;
	__u16 cookie = 0;
	unsigned int nums = bckd->request_ring_nums;
	/* fetched entries are at request_buff[batch_base + 0..batch_len-1] */
	unsigned int batch_base = 0, batch_pos = 0, batch_len = 0;

	if (last_used != last_add) {
		for (;last_used != last_add && size < VCABLK_MAX_PARTS_PER_REQUEST;
			last_used = VCA_RB_COUNTER_ADD(last_used, 1, bckd->request_ring_nums)) {

			struct vcablk_request *request_local = request_buff + size;

			if (batch_pos == batch_len) {
				/*
				 * Fetch everything this call may still consume
				 * into request_buff[size...]. size grows by at
				 * most one per entry, so it cannot pass the
				 * limit inside a batch. Leading cookie-0
				 * entries do not count towards the limit, so
				 * after skipping some another batch may follow.
				 * avail is the number of steps until last_used
				 * == last_add, as the loop condition sees it
				 * (also for out-of-range peer indices).
				 */
				unsigned int mask = (nums << 1) - 1;
				unsigned int avail = (last_add - last_used) & mask;

				if (last_add > mask)
					avail = UINT_MAX; /* never equal */
				else if (!avail)
					avail = nums << 1;
				batch_len = min3(avail, nums,
					(unsigned int)(VCABLK_MAX_PARTS_PER_REQUEST - size));
				batch_base = size;
				batch_pos = 0;
				if (vcablk_bcknd_disk_read_requests(bckd,
						request_local, last_used, batch_len)) {
					pr_err_ratelimited("%s: disk %i: cannot read "
						"request ring\n", __func__, bckd->bcknd_id);
					return 0;
				}
			}
			/* compact over skipped (leading cookie-0) entries */
			if (batch_base + batch_pos != size)
				*request_local = request_buff[batch_base + batch_pos];
			++batch_pos;

			if (!cookie) {
				/* New cookie */
				cookie = request_local->cookie;
				/* Ignore invalid cookies */
				if (!cookie) {
					pr_err("%s: Invalid request cookie 0\n", __func__);
					continue;
				}
			}

			if (cookie != request_local->cookie) {
				/* Not increment last_use in loop,
				 * next time will start from this same value. */
				break;
			}
			++size;
		}

		/* First clean request ring, before execute response! */
		bckd->request_last_used = last_used;
		iowrite16(last_used, &bckd->request_ring->last_used);
	}
	return size;
}

static int
vcablk_bcknd_disk_make_request_thread(void *data)
{
	struct vcablk_bcknd_disk *bckd = data;
	struct vcablk_ring *ring_req = bckd->request_ring;
	struct vcablk_request *request_buff = bckd->request_buff;
	__u16 request_size;
	__u16 last_add;

	pr_debug("%s: Thread start dev_id %i\n", __func__, bckd->bcknd_id);

	while (!kthread_should_stop()) {
		/*
		 * The ring index is in peer memory and reading it may sleep, so
		 * it cannot be the wait condition: wait for the doorbell, and
		 * look once a second in case one was missed.
		 */
		wait_event_interruptible_timeout(bckd->request_wq,
				atomic_xchg(&bckd->request_pending, 0) ||
				kthread_should_stop(), HZ);

		if (bckd->state != DISK_STATE_OPEN || kthread_should_stop()) {
			pr_debug("%s: Thread start dev_id %i "
					"DISK NOT OPEN or stop\n", __func__, bckd->bcknd_id);
			continue;
		}

		/*
		 * Finish all available requests in ring, before check bckd->request_wq
		 * to not stack on queue.Can not pool on ring_req->last_add and finish
		 * all incoming requests, to avoid OS report: lock CPU.
		 * */
		/* completions deferred while the frontend's ring was full */
		vcablk_bcknd_disk_flush_responses(bckd);

		last_add = vcablk_rd(bckd->bdev, &ring_req->last_add);
		if (bckd->bdev->peer_read_failed)
			continue;	/* stop servicing: last_add is 0, not data */
		while (last_add != bckd->request_last_used && !kthread_should_stop()) {
			__u16 prev_used = bckd->request_last_used;

			request_size = vcablk_bcknd_disk_get_next_request(bckd,
					request_buff, last_add);
			if (request_size)
				vcablk_bcknd_disk_request(bckd, request_buff, request_size);
			else if (bckd->request_last_used == prev_used)
				break;	/* ring read failed: retry on next wakeup */
		}
	}

	pr_debug("%s: Thread STOP dev_id %i\n", __func__, bckd->bcknd_id);
	atomic_dec(&bckd->threads_count);
	wake_up(&bckd->threads_exit_wq);

	return 0;
}

static irqreturn_t
vcablk_bcknd_disk_request_irq(int irq, void *data)
{
	struct vcablk_bcknd_disk *bckd = (struct vcablk_bcknd_disk *)data;

	if (bckd) {
		if (bckd->state == DISK_STATE_OPEN) {
			atomic_set(&bckd->request_pending, 1);
			wake_up(&bckd->request_wq);
		} else {
			pr_err("%s: Ignore Request IRQ %i dev not ready\n",
					__func__, bckd->bcknd_id);
		}

		bckd->hw_ops->ack_interrupt(bckd->bdev->mdev.parent,
				bckd->request_db);
	} else {
		pr_err("%s: unknown IRQ \n", __func__);
	}

	return IRQ_HANDLED;
}

static int vcablk_bcknd_disk_make_transfer_thread(void *data)
{
	struct vcablk_bcknd_disk *bckd = data;
	struct vcablk_ring *ring = bckd->transfer_ring;
	transfer_parameters_t *trans_param;
	__u16 size, last_add, last_used = 0;
	int ret = 0;
	if (!ring) {
		pr_err("%s: transfer_ring is NULL!\n", __func__);
		ret = -EAGAIN;
		goto exit;
	}

	pr_debug("%s: Transfer thread started, dev_id %i\n", __func__, bckd->bcknd_id);

	size = ring->num_elems;
	while (!kthread_should_stop()) {
		/* wait for wake_up with nonempty ring */
		if (wait_event_interruptible(bckd->transfer_wq,
				!VCA_RB_BUFF_EMPTY(last_add = READ_ONCE(ring->last_add), last_used) || kthread_should_stop()))
			continue; /* interrupt */

		if (kthread_should_stop())
			break;

		pr_debug("%s: head: %hu, tail: %hu!\n", __func__, last_add, last_used);
		smp_rmb();
		trans_param = ((transfer_parameters_t **) ring->elems)[VCA_RB_COUNTER_TO_IDX(last_used, size)];
		vca_bcknd_complete_transfer(trans_param);
		last_used = VCA_RB_COUNTER_ADD(last_used, 1, size);
		smp_mb();
		WRITE_ONCE(ring->last_used, last_used);
	}

exit:
	pr_debug("%s: Transfer thread stop dev_id %i\n", __func__, bckd->bcknd_id);
	atomic_dec(&bckd->threads_count);
	wake_up(&bckd->threads_exit_wq);
	return ret;
}

static void vcablk_bcknd_disk_end_threads(struct vcablk_bcknd_disk *bckd)
{
	int ret, start, timeout = msecs_to_jiffies(TIMEOUT_END_THREADS_MS);

	pr_debug("%s id=%i\n", __func__, bckd->bcknd_id);
	if (bckd->request_process_thread) {
		kthread_stop(bckd->request_process_thread);
		bckd->request_process_thread = NULL;
		wake_up(&bckd->request_wq);
	}
	if (bckd->transfer_thread) {
		kthread_stop(bckd->transfer_thread);
		bckd->transfer_thread = NULL;
		wake_up(&bckd->transfer_wq);
	}

	do {
		start = jiffies;
		ret = wait_event_interruptible_timeout(
				bckd->threads_exit_wq,
				atomic_read(&bckd->threads_count) == 0,
				timeout);
		timeout -= jiffies - start;
	} while (ret == -ERESTARTSYS && timeout > 0);
	if (ret <= 0)
		pr_err("%s: some (%i) threads are still running after timeout\n",
			__func__, atomic_read(&bckd->threads_count));

	if (bckd->transfer_ring) {
		kfree(bckd->transfer_ring);
		bckd->transfer_ring = NULL;
	}
}

void
vcablk_bcknd_disk_stop(struct vcablk_bcknd_disk *bckd)
{
	pr_debug("%s stop %i\n", __func__, bckd->bcknd_id);

	vcablk_bcknd_disk_end_threads(bckd);

	if (bckd->resp_backlog_n)
		pr_err("%s: disk %i: %u deferred completion(s) not delivered\n",
				__func__, bckd->bcknd_id, bckd->resp_backlog_n);

	if (bckd->request_db >= 0) {
		bckd->hw_ops->free_irq(bckd->bdev->mdev.parent, bckd->request_irq, bckd);
		bckd->request_db = -1;
		bckd->request_irq = NULL;
	}
	bckd->done_db = -1;

	if (bckd->request_ring) {
		bckd->bdev->hw_ops->iounmap(bckd->bdev->mdev.parent, bckd->request_ring);
		bckd->request_ring = NULL;
	}
	if (bckd->completion_ring) {
		bckd->bdev->hw_ops->iounmap(bckd->bdev->mdev.parent,bckd->completion_ring);
		bckd->completion_ring = NULL;
		/* some mappings freed, but there should be no user waiting on ioremap_wq */
	}

	bckd->state = DISK_STATE_CREATE;
}

void
vcablk_bcknd_disk_destroy(struct vcablk_bcknd_disk *bckd)
{
	pr_info("%s start %i\n", __func__, bckd->bcknd_id);
	vcablk_bcknd_disk_stop(bckd);

	vcablk_bcknd_buffer_deinit(bckd->transfer_buffer_pool, bckd->bdev->dma_ch);

	if (bckd->media) {
		vcablk_media_destroy(bckd->media);
		bckd->media = NULL;
	}

	vcablk_pool_deinit(bckd->transfer_buffer_pool);
	kfree(bckd);
	bckd = NULL;

	pr_info("%s end\n", __func__);
}

/*
 * Set up our internal device.
 * size - Size of device in bytes
 */
struct vcablk_bcknd_disk*
vcablk_bcknd_disk_create(struct vcablk_bcknd_dev *bdev,
		struct vcablk_disk_open_desc *desc)
{
	int err = 0;
	struct vcablk_bcknd_disk *bckd = NULL;
	bool read_only;
	size_t size_bytes;

	pr_debug(KERN_ERR "%s disk_id %i\n", __func__, desc->disk_id);

#ifdef BLOCKIO_FORCE_MEMCPY
	bdev->dma_ch = NULL;
	pr_err(KERN_ERR "%s BLOCKIO_FORCE_MEMCPY\n", __func__);
#else /* BLOCKIO_FORCE_MEMCPY */
#ifdef BLOCKIO_FORCE_DMA_SYNC
	pr_err(KERN_ERR "%s BLOCKIO_FORCE_DMA_SYNC\n", __func__);
#endif /* BLOCKIO_FORCE_DMA_SYNC */
#endif /* BLOCKIO_FORCE_MEMCPY */

	bckd = kmalloc(sizeof (struct vcablk_bcknd_disk), GFP_KERNEL);
	if (bckd == NULL) {
		pr_err("%s: Can not allocate device size %lu\n", __func__,
				sizeof (struct vcablk_bcknd_disk));
		err = -ENOMEM;
		goto exit;
	}
	memset (bckd, 0, sizeof (struct vcablk_bcknd_disk));

	/* -1 because arg is incremented by one within vcablk_pool_init(), which we want to avoid here */
	bckd->transfer_buffer_pool = vcablk_pool_init(VCABLK_TRANSFER_RING_SIZE - 1, sizeof(transfer_parameters_t));
	if (bckd->transfer_buffer_pool == NULL) {
		printk(KERN_ERR "%s: Can not allocate memory poll size %lu\n", __func__,
				VCABLK_TRANSFER_RING_SIZE * sizeof(transfer_parameters_t));
		err = -ENOMEM;
		goto exit;
	}
	init_waitqueue_head(&bckd->transfer_buffer_pool_wq);

	bckd->bdev = bdev;
	bckd->hw_ops = bdev->hw_ops;
	bckd->request_db = -1;
	bckd->bcknd_id = desc->disk_id;
	bckd->state = DISK_STATE_CREATE;
	read_only = (desc->mode == VCABLK_DISK_MODE_READ_ONLY);

	/* Set size of disk */
	bckd->hardsect_size = SECTOR_SIZE; /* Base size of block */
	bckd->sectors_num = desc->size / bckd->hardsect_size;
	size_bytes = (size_t)bckd->sectors_num * bckd->hardsect_size;
	if (desc->size % bckd->hardsect_size) {
		pr_warn("%s: size %lu is not multiple of sector size %i\n",
				__func__, size_bytes, bckd->hardsect_size);
	}
	pr_debug("%s disk_id %i, size_org %llu, size_bytes %lu, "
			"sectors_num %u,hardsect_size %u, path %s\n", __func__,
			bckd->bcknd_id, (u64)desc->size, size_bytes, bckd->sectors_num,
			bckd->hardsect_size, desc->file_path);

	desc->file_path[sizeof(desc->file_path) - 1] = '\0';

	if (desc->type == VCABLK_DISK_TYPE_FILE) {
		bckd->media = vcablk_media_create_file(size_bytes,
				desc->file_path, read_only);
	} else if (desc->type == VCABLK_DISK_TYPE_MEMORY) {
		bckd->media = vcablk_media_create_memory(size_bytes,
				desc->file_path, read_only);
	}
	if (IS_ERR(bckd->media)) {
		pr_err("%s: open file failure, type %i\n",
				__func__, desc->type);
		err = PTR_ERR(bckd->media);
		bckd->media = NULL;
		goto err;
	}

	err = vcablk_bcknd_buffer_init(bdev->dma_ch, bckd->transfer_buffer_pool);
	if (err) {
		pr_err("%s: can not init buffer err %i\n",
				__func__, err);
		goto err;
	}

	init_waitqueue_head(&bckd->request_wq);
	init_waitqueue_head(&bckd->probe_queue);
	init_waitqueue_head(&bckd->threads_exit_wq);
	mutex_init(&bckd->send_resp_lock);

	return bckd;

err:
	vcablk_bcknd_buffer_deinit(bckd->transfer_buffer_pool, bckd->bdev->dma_ch);

	if (bckd->media) {
		vcablk_media_destroy(bckd->media);
		bckd->media = NULL;
	}
exit:
	if (bckd)
		kfree(bckd);
	bckd = NULL;
	return  ERR_PTR(err);
}

int
vcablk_bcknd_disk_prepare_request_db(struct vcablk_bcknd_disk *bckd)
{
	pr_debug("%s: dev_id %i!!!\n", __func__, bckd->bcknd_id);

	if (bckd->request_db >= 0) {
		pr_err("%s: Disk ID %i Previous doorbell %i not released!\n",
						__func__, bckd->bcknd_id, bckd->request_db);
	}

	bckd->request_db = bckd->bdev->hw_ops->next_db(bckd->bdev->mdev.parent);
	if (bckd->request_db < 0) {
		pr_err("%s: Disk with ID %i Can not get doorbell\n",
				__func__, bckd->bcknd_id);
	}

	return bckd->request_db;
}

/* alloc ring and fill fields
 * should be deallocated after stopping consumer thread */
static struct vcablk_ring *vcablk_bcknd_alloc_transfer_ring(__u16 elems)
{
	__u32 elem_size = sizeof(transfer_parameters_t *);
	struct vcablk_ring *ring = NULL;
	if (!is_power_of_2(elems)) {
		pr_err("%s: Attempt to alloc ring with size not equal to 2^n, size=%i\n",
				__func__, elems);
		return NULL;
	}

	ring = kmalloc(elems * elem_size + sizeof(struct vcablk_ring), GFP_KERNEL);
	if (!ring)
		return NULL;

	ring->num_elems = elems;
	ring->elem_size = elem_size;
	ring->last_add = 0;
	ring->last_used = 0;
	ring->dma_addr = 0; /* this field is not used */
	return ring;
}

int
vcablk_bcknd_disk_start(struct vcablk_bcknd_disk *bckd, int done_db,
		__u64 request_ring_ph, __u64 request_ring_size,
		__u64 completion_ring_ph, __u64 completion_ring_size)
{
	int err = 0;
	pr_debug("%s: dev_id %i!!!\n", __func__, bckd->bcknd_id);
	if (bckd->state != DISK_STATE_CREATE) {
		pr_err("%s: Can not run thread, unexpected state %i!!!\n",
				__func__, bckd->state);
		err = -EIO;
		goto exit;
	}

	if (bckd->request_db < 0) {
		pr_err("%s: Disk with ID %i Incorrect doorbell\n",
				__func__, bckd->bcknd_id);
		err = -EBUSY;
		goto exit;
	}

	init_waitqueue_head(&bckd->ioremap_wq);
	bckd->request_ring = vcablk_bcknd_ioremap(bckd, request_ring_ph, request_ring_size);
	if (!bckd->request_ring) {
		pr_err("%s: error remapping request ring\n", __func__);
		err = -EIO;
		goto err;
	}

	bckd->completion_ring = vcablk_bcknd_ioremap(bckd, completion_ring_ph, completion_ring_size);
	if (!bckd->completion_ring) {
		pr_err("%s: error remapping request ring\n", __func__);
		err = -EIO;
		goto err;
	}

	bckd->request_ring_nums = vcablk_rd(bckd->bdev,
			&bckd->request_ring->num_elems);
	bckd->completion_ring_num_elems = vcablk_rd(bckd->bdev,
			&bckd->completion_ring->num_elems);
	if (!is_power_of_2(bckd->request_ring_nums)
			|| !is_power_of_2(bckd->completion_ring_num_elems)) {
			pr_err("%s: Rings request and ack size need be power of 2 "
					"ring_request_num %u completion_ring_num %u\n",
					__func__, bckd->request_ring_nums,
					bckd->completion_ring_num_elems);
		err = -EIO;
		goto err;
	}

	bckd->done_db = done_db;
	bckd->request_last_used = vcablk_rd(bckd->bdev,
			&bckd->request_ring->last_used);
	bckd->completion_last_add = vcablk_rd(bckd->bdev,
			&bckd->completion_ring->last_add);
	if (bckd->bdev->peer_read_failed) {
		err = -EIO;
		goto err;
	}
	/* nothing from a previous frontend instance may be delivered */
	bckd->resp_backlog_n = 0;
	bckd->resp_stalled = false;
	bckd->pending_err = 0;
	/* requests queued before the doorbell is registered */
	atomic_set(&bckd->request_pending, 1);

	pr_debug( "%s: Register on db %i blockdev %i\n", __func__,
			bckd->request_db, bckd->bcknd_id);

	bckd->request_irq = bckd->hw_ops->request_irq(
			bckd->bdev->mdev.parent,
			vcablk_bcknd_disk_request_irq, "vcablk_disk_request_irq",
			bckd, bckd->request_db);

	if (IS_ERR(bckd->request_irq)) {
		bckd->request_irq = NULL;
		err = -EIO;
		goto err;
	}

	init_waitqueue_head(&bckd->transfer_wq);

#ifndef BLOCKIO_FORCE_MEMCPY
	bckd->transfer_ring = vcablk_bcknd_alloc_transfer_ring(VCABLK_TRANSFER_RING_SIZE);
	if (!bckd->transfer_ring) {
		pr_err("%s: Can not alloc transfer_ring\n", __func__);
		err = -EAGAIN;
		goto err;
	}

	bckd->transfer_thread = kthread_create(vcablk_bcknd_disk_make_transfer_thread,
			bckd, "vcablk_task_transfer");
	if (IS_ERR(bckd->transfer_thread)) {
		err = (int) PTR_ERR(bckd->transfer_thread);
		bckd->transfer_thread = NULL;
	}
#endif

	bckd->request_process_thread = kthread_create(
			vcablk_bcknd_disk_make_request_thread,
			bckd, "vcablk_task_request");
	if (IS_ERR(bckd->request_process_thread)) {
		err = (int) PTR_ERR(bckd->request_process_thread);
		bckd->request_process_thread = NULL;
	}

	if (err) {
		pr_err("%s: Can not create thread err=%i\n", __func__, err);
		err = -EAGAIN;
		goto err_irq;
	}

	bckd->state = DISK_STATE_OPEN;
	atomic_inc(&bckd->threads_count);
	wake_up_process(bckd->request_process_thread);
	if (bckd->transfer_thread) {
		atomic_inc(&bckd->threads_count);
		wake_up_process(bckd->transfer_thread);
	}
	goto exit;

err_irq:
	vcablk_bcknd_disk_end_threads(bckd);

	if (bckd->request_db >= 0)
		bckd->hw_ops->free_irq(bckd->bdev->mdev.parent, bckd->request_irq, bckd);

err:
	bckd->request_db = -1;
	bckd->request_irq = NULL;
	bckd->done_db = -1;

	if (bckd->request_ring) {
		bckd->bdev->hw_ops->iounmap(bckd->bdev->mdev.parent, bckd->request_ring);
		bckd->request_ring = NULL;
	}
	if (bckd->completion_ring) {
		bckd->bdev->hw_ops->iounmap(bckd->bdev->mdev.parent,bckd->completion_ring);
		bckd->completion_ring = NULL;
	}

exit:
	return err;
}
