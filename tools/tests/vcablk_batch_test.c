// SPDX-License-Identifier: GPL-2.0
/*
 * Userspace check of the batched request-ring read in
 * modules/vca/blockio/vcablk_bcknd/vcablk_bcknd_disk.c
 * (vcablk_bcknd_disk_get_next_request) against the previous per-entry
 * version, on random ring contents: wrap-around, cookie-0 entries, runs,
 * ring sizes below and above VCABLK_MAX_PARTS_PER_REQUEST, out-of-range
 * peer indices, and injected read_remote failures.
 *
 * The two functions below are copies of the driver logic with the kernel
 * accessors replaced by a simulated peer ring. Keep them in sync.
 *
 *   cc -O2 -Wall -o /tmp/vcablk_batch_test tools/tests/vcablk_batch_test.c
 *   /tmp/vcablk_batch_test [cases] [seed]
 */
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t __u8;
typedef uint16_t __u16;
typedef uint64_t __u64;

/* from vcablk_common/vcablk.h and vcablk_common.h */
#define VCA_RB_COUNTER_ADD(cnt, val, size) \
		(((cnt) + (val)) & (((size) << 1) - 1))
#define VCA_RB_COUNTER_TO_IDX(cnt, size) ((cnt) & ((size) - 1))
#define VCABLK_RING_GET_OBJ(cnt, num_elems, elems, type) \
		(&((type)(elems))[(VCA_RB_COUNTER_TO_IDX((cnt), num_elems))])

struct vcablk_request {
	__u64 phys_buff;
	__u64 sector;
	__u64 sectors_num;
	__u16 cookie;
	__u8 request_type;
} __attribute__((aligned(8)));

#define VCABLK_RB_GET_REQUEST(cnt, num_elems, elems) \
	VCABLK_RING_GET_OBJ(cnt, num_elems, elems, struct vcablk_request *)

#define VCABLK_MAX_PARTS_PER_REQUEST	(256 + 2)

#define min(a, b)	((a) < (b) ? (a) : (b))
#define min3(a, b, c)	min(min(a, b), c)
#define rmb()		do { } while (0)
#define pr_err(...)	do { } while (0)
#define pr_err_ratelimited(...)	do { } while (0)

/* simulated disk/peer */
struct ring { __u16 last_used; struct vcablk_request elems[]; };
struct disk {
	struct ring *request_ring;
	__u16 request_ring_nums;
	__u16 request_last_used;
	__u16 remote_last_used;	/* what iowrite16 stored */
	int bcknd_id;
	long reads, read_bytes;
	long fail_at;		/* fail the n-th read_remote call (0 = never) */
	struct vcablk_request request_buff[VCABLK_MAX_PARTS_PER_REQUEST];
};

static int read_remote(struct disk *d, const void *va, void *dst, size_t len)
{
	const char *lo = (const char *)d->request_ring->elems;
	const char *hi = lo + d->request_ring_nums * sizeof(struct vcablk_request);

	if ((const char *)va < lo || (const char *)va + len > hi) {
		fprintf(stderr, "read_remote out of ring bounds\n");
		exit(2);
	}
	d->reads++;
	d->read_bytes += len;
	if (d->fail_at && d->reads == d->fail_at) {
		memset(dst, 0, len);
		return -5;
	}
	memcpy(dst, va, len);
	return 0;
}

/* ---- old: per-entry read (as in commit before this change) ---- */
static __u16 old_get_next_request(struct disk *bckd,
		struct vcablk_request *request_buff, __u16 last_add)
{
	struct ring *ring_req = bckd->request_ring;
	__u16 size = 0;
	__u16 last_used = bckd->request_last_used;
	__u16 cookie = 0;

	if (last_used != last_add) {
		for (;last_used != last_add && size < VCABLK_MAX_PARTS_PER_REQUEST;
			last_used = VCA_RB_COUNTER_ADD(last_used, 1, bckd->request_ring_nums)) {
			struct vcablk_request *request_remote = VCABLK_RB_GET_REQUEST(last_used, bckd->request_ring_nums, ring_req->elems);
			struct vcablk_request *request_local = request_buff + size;
			read_remote(bckd, request_remote, request_local,
					sizeof(struct vcablk_request));
			rmb();
			if (!cookie) {
				cookie = request_local->cookie;
				if (!cookie) {
					pr_err("%s: Invalid request cookie 0\n", __func__);
					continue;
				}
			}
			if (cookie != request_local->cookie)
				break;
			++size;
		}
		bckd->request_last_used = last_used;
		bckd->remote_last_used = last_used;
	}
	return size;
}

/* ---- new: batched (copy of the driver code) ---- */
static long wrapped_reads;	/* test-only counter: two-span batches */
static int
vcablk_bcknd_disk_read_requests(struct disk *bckd,
		struct vcablk_request *dst, __u16 first, unsigned int n)
{
	struct ring *ring_req = bckd->request_ring;
	unsigned int nums = bckd->request_ring_nums;
	unsigned int idx = VCA_RB_COUNTER_TO_IDX(first, nums);
	unsigned int n1 = min(n, nums - idx);
	int err;

	err = read_remote(bckd,
			VCABLK_RB_GET_REQUEST(first, nums, ring_req->elems),
			dst, n1 * sizeof(struct vcablk_request));
	if (n > n1)
		wrapped_reads++;
	if (!err && n > n1)
		err = read_remote(bckd,
				VCABLK_RB_GET_REQUEST(0, nums, ring_req->elems),
				dst + n1, (n - n1) * sizeof(struct vcablk_request));
	rmb();
	return err;
}

static __u16 new_get_next_request(struct disk *bckd,
		struct vcablk_request *request_buff, __u16 last_add)
{
	__u16 size = 0;
	__u16 last_used = bckd->request_last_used;
	__u16 cookie = 0;
	unsigned int nums = bckd->request_ring_nums;
	unsigned int batch_base = 0, batch_pos = 0, batch_len = 0;

	if (last_used != last_add) {
		for (;last_used != last_add && size < VCABLK_MAX_PARTS_PER_REQUEST;
			last_used = VCA_RB_COUNTER_ADD(last_used, 1, bckd->request_ring_nums)) {

			struct vcablk_request *request_local = request_buff + size;

			if (batch_pos == batch_len) {
				unsigned int mask = (nums << 1) - 1;
				unsigned int avail = (last_add - last_used) & mask;

				if (last_add > mask)
					avail = UINT_MAX;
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
			if (batch_base + batch_pos != size)
				*request_local = request_buff[batch_base + batch_pos];
			++batch_pos;

			if (!cookie) {
				cookie = request_local->cookie;
				if (!cookie) {
					pr_err("%s: Invalid request cookie 0\n", __func__);
					continue;
				}
			}
			if (cookie != request_local->cookie)
				break;
			++size;
		}
		bckd->request_last_used = last_used;
		bckd->remote_last_used = last_used;
	}
	return size;
}

/* ---- driver ---- */
static unsigned long long rng_state;
static uint32_t rnd(void)
{
	rng_state = rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
	return (uint32_t)(rng_state >> 33);
}

static struct disk *disk_new(__u16 nums)
{
	struct disk *d = calloc(1, sizeof(*d));

	d->request_ring = calloc(1, sizeof(struct ring) +
			nums * sizeof(struct vcablk_request));
	d->request_ring_nums = nums;
	return d;
}

static void fill_ring(struct ring *r, unsigned int nums)
{
	unsigned int i = 0;
	int zero_pct = rnd() % 4 == 0 ? 50 : (rnd() % 3 ? 5 : 0);
	unsigned int maxrun = 1 + rnd() % 400;

	while (i < nums) {
		unsigned int run = 1 + rnd() % maxrun;
		__u16 cookie = (rnd() % 100 < (unsigned)zero_pct) ? 0 :
				1 + rnd() % (rnd() % 2 ? 3 : 1000);

		for (; run && i < nums; --run, ++i) {
			r->elems[i].cookie = cookie;
			r->elems[i].sector = rnd();
			r->elems[i].sectors_num = rnd() % 9;
			r->elems[i].phys_buff = ((__u64)rnd() << 32) | rnd();
			r->elems[i].request_type = 1 + rnd() % 3;
		}
	}
}

int main(int argc, char **argv)
{
	long cases = argc > 1 ? atol(argv[1]) : 200000;
	unsigned long long seed = argc > 2 ? strtoull(argv[2], NULL, 0) : 12345;
	long steps = 0, zero_skips = 0, fails_checked = 0;
	long old_reads = 0, new_reads = 0, multi_batch = 0;
	long c;

	rng_state = seed;
	for (c = 0; c < cases; ++c) {
		__u16 nums = 1u << (rnd() % 11);	/* 1 .. 1024 */
		struct disk *a = disk_new(nums), *b = disk_new(nums);
		unsigned int mask = ((unsigned int)nums << 1) - 1;
		__u16 lu, la;
		int has_nonzero = 0, has_zero = 0, iter;
		unsigned int i;

		fill_ring(a->request_ring, nums);
		for (i = 0; i < nums; ++i)
			has_nonzero |= a->request_ring->elems[i].cookie != 0;
		for (i = 0; i < nums; ++i)
			has_zero |= a->request_ring->elems[i].cookie == 0;
		memcpy(b->request_ring->elems, a->request_ring->elems,
				nums * sizeof(struct vcablk_request));

		lu = rnd() & mask;
		la = rnd() & mask;
		/* occasionally out-of-range peer indices (garbage / failed read) */
		if (rnd() % 50 == 0)
			lu = rnd() & 0xffff;
		if (has_nonzero && rnd() % 50 == 0)
			la = rnd() & 0xffff;
		a->request_last_used = b->request_last_used = lu;

		/* an out-of-range last_add is never reached (old driver loops
		 * forever too): compare a bounded number of calls then */
		int max_iter = la > mask ? 64 : 100000;

		for (iter = 0; iter < max_iter && a->request_last_used != la; ++iter) {
			__u16 sa, sb, start = a->request_last_used;
			long rb0 = b->reads;
			int inject = rnd() % 20 == 0;

			if (inject) {
				/* new version: failure must consume nothing */
				struct disk *f = disk_new(nums);
				__u16 sf;

				memcpy(f->request_ring->elems, b->request_ring->elems,
						nums * sizeof(struct vcablk_request));
				f->request_last_used = b->request_last_used;
				f->remote_last_used = 0xdead;
				f->fail_at = 1 + rnd() % 2;
				sf = new_get_next_request(f, f->request_buff, la);
				if (f->reads >= f->fail_at &&
				    (sf != 0 || f->request_last_used != start ||
				     f->remote_last_used != 0xdead)) {
					printf("FAIL case %ld: read failure consumed "
						"entries\n", c);
					return 1;
				}
				fails_checked += f->reads >= f->fail_at;
				free(f->request_ring);
				free(f);
			}

			sa = old_get_next_request(a, a->request_buff, la);
			sb = new_get_next_request(b, b->request_buff, la);
			steps++;
			if (b->reads - rb0 > 2) {
				multi_batch++;
				/* batching contract: one read per contiguous span
				 * for a valid ring (at most nums entries queued) */
				if (!has_zero && la <= mask && start <= mask &&
				    ((la - start) & mask) <= nums) {
					printf("FAIL case %ld step %d: %ld reads in one "
						"call without cookie-0 entries\n",
						c, iter, b->reads - rb0);
					return 1;
				}
			}
			if (sa != sb || a->request_last_used != b->request_last_used ||
			    a->remote_last_used != b->remote_last_used ||
			    memcmp(a->request_buff, b->request_buff,
				   sa * sizeof(struct vcablk_request))) {
				printf("FAIL case %ld step %d: nums %u start %u "
					"last_add %u: old size %u lu %u, new size %u lu %u\n",
					c, iter, nums, start, la, sa,
					a->request_last_used, sb, b->request_last_used);
				return 1;
			}
			zero_skips += sa == 0;
		}
		if (iter == 100000) {	/* in-range last_add must be reached */
			printf("case %ld did not terminate (both versions)\n", c);
			return 1;
		}
		old_reads += a->reads;
		new_reads += b->reads;
		free(a->request_ring); free(a);
		free(b->request_ring); free(b);
	}

	printf("PASS: %ld cases, %ld get_next_request calls compared "
		"(%ld batches split at ring wrap, %ld returning 0 after cookie-0 skips, "
		"%ld needing >2 reads), %ld injected read failures consumed "
		"nothing; read_remote calls old %ld new %ld\n",
		cases, steps, wrapped_reads, zero_skips, multi_batch, fails_checked,
		old_reads, new_reads);
	return 0;
}
