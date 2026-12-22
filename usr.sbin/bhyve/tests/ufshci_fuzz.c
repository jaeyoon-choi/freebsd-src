/*-
 * Copyright (c) 2026 Samsung Electronics Co., Ltd.
 * Written by Jaeyoon Choi
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * Random and concurrent input for the ufshci device model, because a guest
 * controls everything that the model reads.  A test that fails prints its seed
 * and the step.  These environment variables replace the defaults:
 *
 *	UFSHCI_FUZZ_SEED	the seed of the random numbers
 *	UFSHCI_FUZZ_STEPS	accesses, requests, or rounds of threads
 *	UFSHCI_FUZZ_SECONDS	how long threads runs
 *
 * By default threads ends after 600 rounds or 10 seconds, whichever comes
 * first.  If only one of these two variables is set, only its limit applies.
 */

#include <sys/param.h>
#include <sys/endian.h>
#include <sys/time.h>

#include <atf-c.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <cam/scsi/scsi_all.h>
#include <cam/scsi/scsi_da.h>

#include "ufshci_test_env.h"

#define	T_BAR_SIZE	0x10000

#define	T_CONFIG_2DW	(1u << 2)	/* CONFIG.2DWPRDTEN */
/* UTRIACR, UFSHCI 5.3.11 */
#define	T_IAEN		(1u << 31)
#define	T_IAPWEN	(1u << 24)
#define	T_IASB		(1u << 20)
#define	T_CTR		(1u << 16)
#define	T_IACTH(n)	((uint32_t)(n) << 8)
#define	T_IATOVAL	0xffu
#define	T_IS_UTRCS	UFSHCIM(UFSHCI_IS_REG_UTRCS)
#define	T_IS_SBFES	UFSHCIM(UFSHCI_IS_REG_SBFES)

/* Task attributes, UFS 2.2 table 10-7 */
#define	T_ATTR_SIMPLE	0
#define	T_ATTR_ORDERED	1
#define	T_ATTR_HEAD	2

#define	PRE_FETCH_10	0x34	/* not in scsi_all.h */

/* Each slot has its own buffer in guest memory. */
#define	T_BUF_SIZE	((T_MEM_SIZE - T_DATA) / T_SLOTS)
#define	T_MAX_BLOCKS	64		/* in a command that moves data */
#define	T_MAX_LEN	(T_MAX_BLOCKS * UFS_BLOCK_SIZE)
#define	T_MAX_SEGS	4000
#define	T_MAX_UNMAP	(1024 * 1024)		/* what INQUIRY reports */
#define	T_FILL		0xa5a5a5a5u		/* in a buffer before a read */

#define	LUN_DEVICE	UFSHCI_WLUN_UFS_DEVICE

/* A step that takes this many seconds does not end. */
#define	T_STEP_LIMIT	300

/*
 * Several threads use the counters and flags of these tests.  Stronger atomic
 * operations would order the threads, and that hides races of the model from
 * the thread sanitizer.
 */
#define	T_LOAD(p)	atomic_load_explicit(p, memory_order_relaxed)
#define	T_STORE(p, v)	atomic_store_explicit(p, v, memory_order_relaxed)
#define	T_ADD(p, n)	atomic_fetch_add_explicit(p, n, memory_order_relaxed)

/* What happens to a command, and to the disks */
struct stats {
	bool		failed;		/* a block_if request failed */
	uint64_t	moved;		/* bytes to and from the disks */
	/* For each disk, blk_seq() when the last write ended */
	uint64_t	written[UFS_MAX_LU];
	/* The seq of the last flush that ended */
	uint64_t	flushed[UFS_MAX_LU];
};

struct slot {
	/* The request.  Its owner writes this while the slot is free. */
	bool		busy;		/* until its owner has checked it */
	uint8_t		type;		/* transaction type */
	uint8_t		lun;
	uint8_t		iid;		/* Initiator ID */
	uint8_t		cdb[16];
	bool		scsi;		/* has the right command set type */
	uint32_t	edtl;
	uint64_t	lba;
	uint32_t	blocks;
	int		nsegs;
	struct {
		uint32_t	addr;
		uint32_t	len;
	} segs[T_MAX_SEGS];

	/* The thread that has the block_if request of the command */
	struct stats	stats;

	/*
	 * The number of the request, and from the end of its doorbell write on
	 * also its LU and its Initiator ID.  An abort or a query that starts
	 * after that finds it.
	 */
	atomic_uint_fast64_t id;
	atomic_uint_fast64_t removed;	/* the id that gets no answer */
	/* An id that a task management request may have removed */
	atomic_uint_fast64_t raced;
	/*
	 * The writes of UTRLCLR that have started and that have returned.  The
	 * owner reads the second number before it sends a request.  If the
	 * first one differs at the end, the request may have been cleared.
	 */
	atomic_uint	clears;
	atomic_uint	clears_done;
	unsigned int	clears_seen;
};
#define	ID_NEXT		(1u << 16)
#define	ID_RUNG		(1u << 8)
#define	ID_LUN(id)	((id) & 0xff)
#define	ID_IID_SHIFT	12
#define	ID_IID(id)	((id) >> ID_IID_SHIFT & 0xf)
#define	ID_SAME(a, b)	(((a) ^ (b)) < ID_NEXT)

/* A device, with one guest that uses it */
struct guest {
	struct tctx	*t;
	struct ufs_dev	*dev;
	struct ufs_mode_pages pages;	/* the default values */
	uint32_t	cap;
	uint32_t	ver;
	/* These do not change while requests are outstanding. */
	bool		two_dw;		/* 2DW PRDT entries */
	bool		errors;		/* the disks have errors */
	bool		no_flush;	/* some commands leave data unflushed */
	bool		many_stops;	/* of LUs, and many UTRLCLR */
	bool		valid;		/* all requests are valid */
	bool		bus_errors;	/* but some have a bad address */
};

/* The state of a thread that makes random requests */
struct gen {
	uint64_t	state;		/* of the random numbers */
	uint64_t	next_lba[UFS_MAX_LU];
};

static struct slot slots[T_SLOTS];

/* The task management request in each slot */
static struct {
	bool		busy;
	bool		cleared;	/* UTMRLCLR was used */
	uint8_t		func;
	uint8_t		lun;
	uint8_t		iid;
	uint8_t		tag;
	uint64_t	ids[T_SLOTS];	/* the commands when it was sent */
} tms[T_TM_SLOTS];

/* What was sent since the last reset */
static struct {
	atomic_uint	irqs;		/* requests that interrupt */
	atomic_uint	clear_irqs;	/* those that UTRLCLR may have ended */
	atomic_bool	aborts;		/* or UTRLCLR */
	atomic_bool	new_mode;	/* a change of the power mode */
	/* For each disk */
	struct {
		atomic_int	uas;	/* unit attentions that can follow */
		atomic_bool	stop;
		atomic_bool	protect;	/* MODE SELECT with SWP */
		/* A command had an error, or ended before its flush. */
		atomic_bool	unflushed;
	} lus[UFS_MAX_LU];
} sent;

static atomic_uint_fast64_t nrequests;	/* valid ones that were sent */
/* What was written to and flushed from each disk, as in struct stats */
static atomic_uint_fast64_t disk_written[UFS_MAX_LU];
static atomic_uint_fast64_t disk_flushed[UFS_MAX_LU];
/* The same as disk_written, but only by commands that ended with GOOD */
static atomic_uint_fast64_t disk_good[UFS_MAX_LU];

/* Whether checks during I/O may take locks of the model, see t_check_hce() */
static bool lock_checks = true;

/* The test that runs */
static struct {
	const char	*name;
	uint64_t	seed;
	atomic_uint_fast64_t step;
	atomic_bool	passed;
} run;

static void
run_report(void)
{
	char buf[128];
	int len;

	if (T_LOAD(&run.passed))
		return;
	len = snprintf(buf, sizeof(buf),
	    "%s: stopped with UFSHCI_FUZZ_SEED=%ju at step %ju\n", run.name,
	    (uintmax_t)run.seed, (uintmax_t)T_LOAD(&run.step));
	(void)write(STDERR_FILENO, buf, len);
}

static void
run_signal(int sig)
{

	run_report();
	/* SA_RESETHAND: this ends the process. */
	raise(sig);
}

static uint64_t
run_env(const char *name, uint64_t def)
{
	const char *value;

	value = getenv(name);
	return (value != NULL ? strtoull(value, NULL, 0) : def);
}

/* Without a single step a test would pass and check nothing. */
static uint64_t
run_limit(const char *name, uint64_t def)
{
	uint64_t limit;

	limit = run_env(name, def);
	ATF_REQUIRE_MSG(limit > 0, "%s must be a number above 0", name);
	return (limit);
}

/* Starts a test and returns the number of its steps. */
static uint64_t
run_start(const char *name, uint64_t steps)
{
	static const int sigs[] = { SIGABRT, SIGALRM, SIGBUS, SIGFPE, SIGILL,
	    SIGSEGV };
	struct sigaction sa;
	size_t i;

	steps = run_limit("UFSHCI_FUZZ_STEPS", steps);
	run.name = name;
	run.seed = run_env("UFSHCI_FUZZ_SEED", 1);
	ATF_REQUIRE_EQ(0, atexit(run_report));
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = run_signal;
	sa.sa_flags = SA_RESETHAND | SA_NODEFER;
	for (i = 0; i < nitems(sigs); i++)
		ATF_REQUIRE_EQ(0, sigaction(sigs[i], &sa, NULL));
	return (steps);
}

/* The next step.  SIGALRM reports one that does not end. */
static void
run_step(uint64_t step)
{

	T_STORE(&run.step, step);
	alarm(T_STEP_LIMIT);
}

static void
run_end(void)
{

	alarm(0);
	T_STORE(&run.passed, true);
}

/* Each step can have several streams of random numbers, up to 256. */
static void
gen_init(struct gen *gen, uint64_t step, uint8_t stream)
{

	memset(gen, 0, sizeof(*gen));
	gen->state = run.seed ^ (step << 8 | stream) * 0xd1342543de82ef95;
}

/* The generator SplitMix64 */
static uint32_t
rnd32(struct gen *gen)
{
	uint64_t z;

	gen->state += 0x9e3779b97f4a7c15;
	z = gen->state;
	z = (z ^ z >> 30) * 0xbf58476d1ce4e5b9;
	z = (z ^ z >> 27) * 0x94d049bb133111eb;
	return (z >> 32);
}

/* From 0 to n - 1 */
static uint32_t
rnd(struct gen *gen, uint32_t n)
{

	return ((uint64_t)rnd32(gen) * n >> 32);
}

static bool
one_in(struct gen *gen, uint32_t n)
{

	return (rnd(gen, n) == 0);
}

/*
 * The disks.  They have no memory: a word depends only on its place, so that a
 * write can be checked, and a read has the data of that write.
 */

static struct t_disk disks[] = {
	{ .path = "/small.img", .size = 512 * UFS_BLOCK_SIZE, .sectsz = 512,
	    .candelete = true },
	/* The LU does not have the last sector. */
	{ .path = "/odd.img", .size = 300 * UFS_BLOCK_SIZE + 512,
	    .sectsz = 512 },
	{ .path = "/ro.img", .size = 200 * UFS_BLOCK_SIZE, .sectsz = 4096,
	    .ro = true },
	/* A block number needs more than 32 bits. */
	{ .path = "/large.img", .size = (off_t)1 << 46, .sectsz = 4096,
	    .candelete = true },
};

static bool
is_disk(const struct guest *g, uint8_t lun)
{

	return (lun < UFS_MAX_LU && g->dev->lus[lun].present);
}

static bool
is_wlun(uint8_t lun)
{

	return (lun == LUN_DEVICE || lun == UFSHCI_WLUN_REPORT_LUNS ||
	    lun == UFSHCI_WLUN_BOOT || lun == UFSHCI_WLUN_RPMB);
}

/* The configurations of the tests */
static const char *configs[] = {
	"/small.img,lun.1.path=/odd.img",
	"/small.img,lun.2.path=/ro.img,lun.7.path=/large.img",
	/* Without LU 0 */
	"lun.1.path=/odd.img,lun.6.path=/small.img",
};

static void
guests_init(struct guest guests[])
{
	struct guest *g;
	size_t i;

	for (i = 0; i < nitems(disks); i++)
		t_disk(&disks[i]);
	for (i = 0; i < nitems(configs); i++) {
		g = &guests[i];
		memset(g, 0, sizeof(*g));
		g->t = t_new(configs[i]);
		ATF_REQUIRE(g->t != NULL);
		t_up(g->t);
		t_nop(g->t, 0);
		t_ring(g->t, 1);
		g->dev = t_dev();
		ATF_REQUIRE(g->dev != NULL);
		g->pages = g->dev->units[is_disk(g, 0) ? 0 : 6].mode;
		g->cap = t_rd(g->t, T_REG(cap));
		g->ver = t_rd(g->t, T_REG(ver));
	}
}

static uint32_t
disk_word(int lun, uint64_t off)
{

	off /= sizeof(uint32_t);
	return (((uint32_t)off + 1) * 0x9e3779b1u ^ (uint32_t)(off >> 32) ^
	    (uint32_t)lun << 28);
}

/* Writes len bytes of a disk into memory. */
static void
disk_read(int lun, uint64_t off, void *buf, size_t len)
{
	uint32_t *word = buf;
	size_t i;

	for (i = 0; i < len / sizeof(*word); i++)
		word[i] = disk_word(lun, off + i * sizeof(*word));
}

/* Checks len bytes of memory against a disk, or against 0 for a format. */
static void
disk_check(int lun, uint64_t off, const void *buf, size_t len, bool format)
{
	const uint8_t *p = buf;
	uint32_t word;
	size_t i, n;

	word = 0;
	for (i = 0; i < len; i += n) {
		n = MIN(len - i, sizeof(word));
		if (!format)
			word = disk_word(lun, off + i);
		ATF_REQUIRE_MSG(memcmp(&p[i], &word, n) == 0,
		    "LU %d: wrong data at byte %#jx", lun,
		    (uintmax_t)(off + i));
	}
}

static void
store_max(atomic_uint_fast64_t *p, uint64_t value)
{
	uint_fast64_t old;

	old = T_LOAD(p);
	while (old < value && !atomic_compare_exchange_weak_explicit(p, &old,
	    value, memory_order_relaxed, memory_order_relaxed))
		;
}

static bool
in_memory(const uint8_t *mem, const uint8_t *base, size_t len)
{

	return (base >= mem && len <= T_MEM_SIZE &&
	    base <= mem + T_MEM_SIZE - len);
}

/* Moves the data of a block_if request, and checks where it goes. */
static void
move_data(const struct guest *g, const struct t_blk *blk)
{
	const struct blockif_req *breq = blk->breq;
	const struct ufs_task *task = breq->br_param;
	const bool format = task->io == UFS_IO_FORMAT;
	const uint8_t *base;
	uint64_t off;
	size_t len;
	int i;

	if (blk->op != BLK_READ && blk->op != BLK_WRITE)
		return;
	off = breq->br_offset;
	for (i = 0; i < breq->br_iovcnt; i++, off += len) {
		base = breq->br_iov[i].iov_base;
		len = breq->br_iov[i].iov_len;
		ATF_REQUIRE_MSG((base == task->bounce &&
		    len <= UFS_BLOCK_SIZE) || in_memory(g->t->mem, base, len) ||
		    in_memory(g->t->high, base, len),
		    "block_if gets a buffer that is not in guest memory");
		if (blk->op == BLK_READ)
			disk_read(blk->lun, off, breq->br_iov[i].iov_base, len);
		else if (g->valid)
			disk_check(blk->lun, off, base, len, format);
	}
}

/*
 * Ends one block_if request with a random result.  Returns false when there is
 * none.  Several threads can do this at once.
 */
static bool
end_one(const struct guest *g, struct gen *gen)
{
	const struct ufshci_upiu_header *req;
	const struct ufs_task *task;
	struct stats *stats;
	struct t_blk blk;
	uint8_t mode;
	ssize_t resid;
	int err, how;

	if (!blk_take(rnd32(gen), &blk))
		return (false);
	task = blk.breq->br_param;
	/* A mode change waits for all I/O and lets no other start. */
	mode = lock_checks ? ufs_dev_power_mode(g->dev) : UFS_POWER_ACTIVE;
	ATF_REQUIRE_MSG(blk.op == BLK_FLUSH ||
	    (mode != UFS_POWER_SLEEP && mode != UFS_POWER_POWERDOWN),
	    "I/O while the device sleeps");

	/* With the tag of an invalid request this counts for another slot. */
	req = (const void *)task->req;
	stats = &slots[req->task_tag % T_SLOTS].stats;
	/* A format of a large disk must not last forever. */
	how = g->errors ? rnd(gen, 24) :
	    task->io == UFS_IO_FORMAT && blk.op == BLK_WRITE &&
	    g->dev->lus[blk.lun].blocks > UINT32_MAX ? rnd(gen, 8) : 2;
	err = 0;
	resid = 0;
	if (how == 0) {
		err = one_in(gen, 2) ? EIO : ENOSPC;
		resid = blk.breq->br_resid;
	} else if (how == 1 && blk.op != BLK_FLUSH && blk.op != BLK_DELETE)
		resid = blk.breq->br_resid - rnd(gen,
		    blk.breq->br_resid / 512) * 512;
	move_data(g, &blk);

	if (err != 0 || resid != 0) {
		T_STORE(&sent.lus[blk.lun].unflushed, true);
		if (g->valid)
			stats->failed = true;
	} else if (blk.op == BLK_FLUSH) {
		if (g->valid)
			stats->flushed[blk.lun] = blk.seq;
		store_max(&disk_flushed[blk.lun], blk.seq);
	} else {
		if (g->valid) {
			stats->moved += blk.breq->br_resid;
			if (blk.op == BLK_WRITE)
				stats->written[blk.lun] = blk_seq();
		}
		if (blk.op == BLK_WRITE)
			store_max(&disk_written[blk.lun], blk_seq());
	}
	blk_end(&blk, err, resid);
	return (true);
}

/*
 * The requests
 */

static uint8_t *
slot_ucd(const struct guest *g, int slot)
{

	return (t_resp(g->t, slot) - UFSHCI_UTP_XFER_REQ_SIZE);
}

/* Describes len bytes, a multiple of 4, in the buffer of the slot. */
static void
put_prdt(const struct guest *g, struct gen *gen, int slot, uint32_t len)
{
	struct ufshci_utp_xfer_req_desc *utrd = t_utrd(g->t, slot);
	struct ufshci_prdt_entry entry;
	struct slot *s = &slots[slot];
	const uint32_t size = g->two_dw ? 8 : sizeof(entry);
	uint32_t addr, n, unit;
	uint8_t *prdt;
	bool low_bits;
	int style;

	prdt = slot_ucd(g, slot) + utrd->prdt_offset * 4;
	addr = T_DATA + slot * T_BUF_SIZE + 4 * rnd(gen, 1024);
	style = rnd(gen, len <= T_MAX_LEN / 8 ? 6 : 5);
	low_bits = one_in(gen, 8);
	unit = 1u << rnd(gen, 7);	/* 4 KiB to 256 KiB */
	utrd->common_data_size = unit;
	for (s->nsegs = 0; len > 0; s->nsegs++, len -= n) {
		if (g->two_dw)
			n = unit * UFS_BLOCK_SIZE;
		else if (s->nsegs == T_MAX_SEGS - 1)
			n = len;
		else if (style == 0)
			n = T_MAX_LEN;
		else if (style == 1)	/* pages, as an OS has them */
			n = UFS_BLOCK_SIZE - addr % UFS_BLOCK_SIZE;
		else if (style == 2)
			n = UFS_BLOCK_SIZE;
		else if (style == 3)
			n = 512;
		else if (style == 4)
			n = 4 * (1 + rnd(gen, 2048));
		else
			n = 4 * (1 + rnd(gen, 16));
		if (n >= len) {
			n = len;
			utrd->last_data_byte_count = len / 4 - 1;
		}
		memset(&entry, 0, sizeof(entry));
		entry.data_base_address = addr;
		entry.data_byte_count = n - 1;
		/* Bits 1:0 shall be 11b, and the model reads them as that. */
		if (low_bits)
			entry.data_byte_count ^= rnd(gen, 4);
		memcpy(prdt + s->nsegs * size, &entry, size);
		s->segs[s->nsegs].addr = addr;
		s->segs[s->nsegs].len = n;
		addr += n;
		if (style != 1)
			addr += 4 * rnd(gen, 7);
	}
	ATF_REQUIRE(addr <= T_DATA + (uint32_t)(slot + 1) * T_BUF_SIZE);
	utrd->prdt_length = s->nsegs;
}

/* Copies a parameter list to the buffer of a slot. */
static void
fill_params(const struct guest *g, int slot, const void *params, size_t len)
{
	const struct slot *s = &slots[slot];
	const uint8_t *p = params;
	size_t n;
	int i;

	for (i = 0; i < s->nsegs && len > 0; i++, p += n, len -= n) {
		n = MIN(len, s->segs[i].len);
		memcpy(t_mem(g->t, s->segs[i].addr), p, n);
	}
}

/* Fills the buffer of a slot: with the data to write, or before a read. */
static void
fill_buffer(const struct guest *g, int slot, bool write)
{
	const struct slot *s = &slots[slot];
	uint64_t off;
	uint32_t *word;
	size_t n;
	int i;

	off = s->lba * UFS_BLOCK_SIZE;
	for (i = 0; i < s->nsegs; off += s->segs[i++].len) {
		word = t_mem(g->t, s->segs[i].addr);
		if (write)
			disk_read(s->lun, off, word, s->segs[i].len);
		else
			for (n = 0; n < s->segs[i].len / sizeof(*word); n++)
				word[n] = T_FILL;
	}
}

/* Checks that a read moved exactly len bytes. */
static void
check_buffer(const struct guest *g, int slot, uint32_t len)
{
	const struct slot *s = &slots[slot];
	const uint8_t *p;
	uint64_t off;
	uint32_t i, n;
	int seg;

	off = s->lba * UFS_BLOCK_SIZE;
	for (seg = 0; seg < s->nsegs; seg++) {
		p = t_mem(g->t, s->segs[seg].addr);
		n = MIN(len, s->segs[seg].len);
		disk_check(s->lun, off, p, n, false);
		for (i = n; i < s->segs[seg].len; i++)
			ATF_REQUIRE_EQ_MSG(T_FILL & 0xff, p[i],
			    "slot %d: a read moved too much", slot);
		off += n;
		len -= n;
	}
}

/* Mostly the same one, so that most aborts find a command */
static uint8_t
pick_iid(struct gen *gen)
{

	return (one_in(gen, 8) ? rnd(gen, 16) : 0);
}

static void
put_command(const struct guest *g, struct gen *gen, int slot, uint8_t lun,
    const uint8_t cdb[16], int dir, uint32_t edtl)
{
	struct ufshci_cmd_command_upiu *upiu;
	struct slot *s = &slots[slot];

	t_cdb(g->t, slot, lun, cdb, dir, 0, 0);
	upiu = (void *)slot_ucd(g, slot);
	upiu->expected_data_transfer_length = htobe32(edtl);
	s->iid = pick_iid(gen);
	upiu->header.iid = s->iid;
	switch (rnd(gen, 10)) {
	case 0:
		upiu->header.task_attribute = T_ATTR_ORDERED;
		break;
	case 1:
		upiu->header.task_attribute = T_ATTR_HEAD;
		break;
	case 2:
		upiu->header.task_attribute = 3;
		break;
	}
	s->type = UFSHCI_UPIU_TRANSACTION_CODE_COMMAND;
	s->lun = lun;
	memcpy(s->cdb, cdb, sizeof(s->cdb));
	s->scsi = true;
	s->edtl = edtl;
	s->lba = 0;
	s->blocks = 0;
	put_prdt(g, gen, slot, roundup2(edtl, 4));
}

/* A command that names a range of blocks */
static void
put_rw(const struct guest *g, struct gen *gen, int slot, uint8_t lun)
{
	static const uint8_t opcodes[] = { READ_10, READ_10, READ_10, WRITE_10,
	    WRITE_10, WRITE_10, READ_6, WRITE_6, READ_16, WRITE_16, VERIFY_10,
	    SYNCHRONIZE_CACHE, PRE_FETCH_10 };
	uint8_t cdb[16] = { opcodes[rnd(gen, nitems(opcodes))] };
	const uint8_t op = cdb[0];
	const bool read = op == READ_6 || op == READ_10 || op == READ_16;
	const bool write = op == WRITE_6 || op == WRITE_10 || op == WRITE_16;
	struct slot *s = &slots[slot];
	uint64_t lba, max;
	uint32_t blocks, edtl;
	int dir;

	max = is_disk(g, lun) ? g->dev->lus[lun].blocks : 100;
	blocks = one_in(gen, 4) ? rnd(gen, T_MAX_BLOCKS + 1) : rnd(gen, 9);
	if (op == READ_6 || op == WRITE_6)
		blocks = MAX(blocks, 1);
	/* Often where another command ends, and sometimes out of range */
	if (one_in(gen, 3))
		lba = gen->next_lba[lun % UFS_MAX_LU];
	else if (one_in(gen, 32))
		lba = max - rnd(gen, 3);
	else if (one_in(gen, 64))
		lba = -(uint64_t)rnd(gen, 64);	/* LBA + length overflows */
	else
		lba = ((uint64_t)rnd32(gen) << 32 | rnd32(gen)) %
		    (max - blocks + 1);
	gen->next_lba[lun % UFS_MAX_LU] = lba + blocks;

	switch (op) {
	case READ_6:
	case WRITE_6:
		lba &= 0x1fffff;
		cdb[1] = lba >> 16;
		cdb[2] = lba >> 8;
		cdb[3] = lba;
		cdb[4] = blocks;
		break;
	case READ_16:
	case WRITE_16:
		be64enc(&cdb[2], lba);
		be32enc(&cdb[10], blocks);
		break;
	default:
		lba = (uint32_t)lba;
		be32enc(&cdb[2], lba);
		be16enc(&cdb[7], blocks);
		break;
	}
	if ((read || write) && op != READ_6 && op != WRITE_6 && one_in(gen, 8))
		cdb[1] = SRW10_FUA;

	edtl = 0;
	dir = UFSHCI_DATA_DIRECTION_NO_DATA_TRANSFER;
	if (read || write) {
		edtl = blocks * UFS_BLOCK_SIZE;
		if (one_in(gen, 8))
			edtl = rnd(gen, T_MAX_LEN + 1);
		dir = read ? UFSHCI_DATA_DIRECTION_FROM_TGT_TO_SYS :
		    UFSHCI_DATA_DIRECTION_FROM_SYS_TO_TGT;
	}
	put_command(g, gen, slot, lun, cdb, dir, edtl);
	s->lba = lba;
	s->blocks = blocks;
	fill_buffer(g, slot, write);
}

/* The parameter list of a MODE SELECT */
struct mode_list {
	uint8_t			header[8];
	struct ufs_mode_pages	pages;
};

static void
put_mode_select(const struct guest *g, struct gen *gen, int slot, uint8_t lun)
{
	struct mode_list list = { .pages = g->pages };
	const uint8_t cdb[16] = { MODE_SELECT_10, SMS_PF | rnd(gen, 2),
	    [8] = one_in(gen, 8) ? rnd(gen, sizeof(list)) : sizeof(list) };

	if (one_in(gen, 2))
		list.pages.caching.flags1 &= ~SCP_WCE;
	if (one_in(gen, 4))
		list.pages.caching.flags1 |= SCP_RCD;
	if (one_in(gen, 8)) {
		list.pages.control.eca_and_aen |= SCP_SWP;
		if (is_disk(g, lun))
			T_STORE(&sent.lus[lun].protect, true);
	}
	put_command(g, gen, slot, lun, cdb,
	    UFSHCI_DATA_DIRECTION_FROM_SYS_TO_TGT, sizeof(list));
	fill_params(g, slot, &list, sizeof(list));
}

static void
put_unmap(const struct guest *g, struct gen *gen, int slot, uint8_t lun)
{
	uint8_t cdb[16] = { UNMAP, [8] = 24 };
	uint8_t list[64] = { [1] = 22, [3] = 16 };
	uint32_t blocks, lba;

	lba = rnd(gen, 200);
	blocks = one_in(gen, 16) ? rnd32(gen) : rnd(gen, 33);
	if (is_disk(g, lun) && g->dev->lus[lun].blocks > UINT32_MAX &&
	    one_in(gen, 2)) {
		/* block_if can get a long one in several requests. */
		lba = rnd32(gen);
		blocks = rnd(gen, T_MAX_UNMAP + 1);
	}
	if (one_in(gen, 8)) {
		/* A list that is too short, or not just one descriptor */
		cdb[8] = 8 * rnd(gen, sizeof(list) / 8 + 1);
		list[3] = 8 * rnd(gen, 6);
	}
	be64enc(&list[8], lba);
	be32enc(&list[16], blocks);
	put_command(g, gen, slot, lun, cdb,
	    UFSHCI_DATA_DIRECTION_FROM_SYS_TO_TGT, sizeof(list));
	fill_params(g, slot, list, sizeof(list));
	slots[slot].blocks = cdb[8] != 0 && list[3] >= 16 ? blocks : 0;
}

/* Most of these make the device ready, or most commands would be refused. */
static void
put_start_stop(const struct guest *g, struct gen *gen, int slot, uint8_t lun)
{
	static const uint8_t pcs[] = { SSS_PC_START_VALID, SSS_PC_IDLE,
	    SSS_PC_STANDBY, SSS_PC_LU_CONTROL };
	uint8_t cdb[16] = { START_STOP_UNIT, rnd(gen, 2) };

	if (lun == LUN_DEVICE)
		cdb[4] = one_in(gen, 3) ? pcs[rnd(gen, nitems(pcs))] :
		    SSS_PC_ACTIVE;
	else
		cdb[4] = one_in(gen, g->many_stops ? 2 : 6) ? 0 : SSS_START;
	if (lun == LUN_DEVICE)
		T_STORE(&sent.new_mode, true);
	else if (is_disk(g, lun) && cdb[4] == 0)
		T_STORE(&sent.lus[lun].stop, true);
	if (g->no_flush && one_in(gen, 4))
		cdb[4] |= 0x04;		/* NO_FLUSH */
	put_command(g, gen, slot, lun, cdb,
	    UFSHCI_DATA_DIRECTION_NO_DATA_TRANSFER, 0);
}

/* A command that returns data */
static void
put_inquiry(const struct guest *g, struct gen *gen, int slot, uint8_t lun)
{
	static const uint8_t pages[] = { 0x00, 0x80, 0x83, 0x87, 0xb0, 0xb1,
	    0xb2, 0x01 };
	uint8_t cdb[16] = { 0 };
	const uint8_t alloc = one_in(gen, 4) ? rnd(gen, 256) : 252;

	switch (rnd(gen, 7)) {
	case 0:
		cdb[0] = INQUIRY;
		cdb[4] = alloc;
		break;
	case 1:
		cdb[0] = INQUIRY;
		cdb[1] = SI_EVPD;
		cdb[2] = pages[rnd(gen, nitems(pages))];
		cdb[4] = alloc;
		break;
	case 2:
		cdb[0] = REQUEST_SENSE;
		cdb[4] = alloc;
		break;
	case 3:
		cdb[0] = REPORT_LUNS;
		cdb[2] = rnd(gen, 3);
		cdb[9] = alloc;
		break;
	case 4:
		cdb[0] = READ_CAPACITY;
		break;
	case 5:
		cdb[0] = SERVICE_ACTION_IN;
		cdb[1] = SRC16_SERVICE_ACTION;
		cdb[13] = alloc;
		break;
	default:
		cdb[0] = MODE_SENSE_10;
		cdb[2] = rnd(gen, 4) << 6 |
		    (one_in(gen, 2) ? SMS_ALL_PAGES_PAGE : rnd(gen, 16));
		cdb[3] = one_in(gen, 8) ? rnd(gen, 256) : 0;	/* subpage */
		cdb[8] = alloc;
		break;
	}
	put_command(g, gen, slot, lun, cdb,
	    UFSHCI_DATA_DIRECTION_FROM_TGT_TO_SYS, rnd(gen, 512));
}

static void
put_other_command(const struct guest *g, struct gen *gen, int slot, uint8_t lun)
{
	uint8_t cdb[16] = { 0 };
	int i;

	switch (rnd(gen, 4)) {
	case 0:
		break;			/* TEST UNIT READY */
	case 1:
		cdb[0] = SEND_DIAGNOSTIC;
		cdb[1] = SSD_SELFTEST;
		break;
	case 2:
		cdb[0] = WRITE_BUFFER;
		cdb[1] = RWB_MODE_DATA;
		be16enc(&cdb[7], rnd(gen, UFS_BLOCK_SIZE + 1));
		put_command(g, gen, slot, lun, cdb,
		    UFSHCI_DATA_DIRECTION_FROM_SYS_TO_TGT, UFS_BLOCK_SIZE);
		return;
	default:
		for (i = 0; i < 16; i++)
			cdb[i] = rnd(gen, 256);
		/* Its data would not be what the disks have. */
		if (g->valid)
			cdb[0] |= 0xc0;
		break;
	}
	put_command(g, gen, slot, lun, cdb,
	    UFSHCI_DATA_DIRECTION_NO_DATA_TRANSFER, 0);
}

static void
put_query(const struct guest *g, struct gen *gen, int slot)
{
	static const uint8_t values[] = { 0, 1, 1, 1, 2, 32, 128, 255 };
	uint8_t idn, index, opcode, sel;
	uint64_t value;
	bool write;

	write = one_in(gen, 2);
	value = values[rnd(gen, nitems(values))];
	idn = rnd(gen, 25);		/* what the model has, and one more */
	index = one_in(gen, 4) ? rnd(gen, 9) :
	    one_in(gen, 8) ? UFSHCI_WLUN_RPMB : 0;
	sel = one_in(gen, 8) ? rnd(gen, 3) : 0;
	switch (rnd(gen, 4)) {
	case 0:
		opcode = write ? UFSHCI_QUERY_OPCODE_WRITE_DESCRIPTOR :
		    UFSHCI_QUERY_OPCODE_READ_DESCRIPTOR;
		idn = rnd(gen, 11);
		break;
	case 1:
		opcode = write ? UFSHCI_QUERY_OPCODE_WRITE_ATTRIBUTE :
		    UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE;
		if (one_in(gen, 16)) {
			idn = UFS_IDN_TIMESTAMP;
			value |= value << 32;	/* it has 8 bytes */
		}
		break;
	case 2:
		opcode = write ? UFSHCI_QUERY_OPCODE_SET_FLAG +
		    rnd(gen, 3) : UFSHCI_QUERY_OPCODE_READ_FLAG;
		idn = rnd(gen, 13);
		break;
	default:
		opcode = rnd(gen, 12);
		break;
	}
	t_query(g->t, slot, write ? UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST :
	    UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST, opcode, idn, index, sel,
	    value);
	slots[slot].type = UFSHCI_UPIU_TRANSACTION_CODE_QUERY_REQUEST;
	slots[slot].nsegs = 0;
}

/* Mostly a disk, because the other LUs have few commands */
static uint8_t
pick_lun(const struct guest *g, struct gen *gen)
{
	static const uint8_t others[] = { 0, 3, 0x7f, LUN_DEVICE,
	    UFSHCI_WLUN_REPORT_LUNS, UFSHCI_WLUN_BOOT, UFSHCI_WLUN_RPMB };
	uint8_t lun;

	if (one_in(gen, 16))
		return (others[rnd(gen, nitems(others))]);
	do
		lun = rnd(gen, UFS_MAX_LU);
	while (!is_disk(g, lun));
	return (lun);
}

/* Puts a valid request of any kind into a free slot. */
static void
put_request(const struct guest *g, struct gen *gen, int slot)
{
	struct ufshci_upiu_header *header;
	struct slot *s = &slots[slot];
	const uint8_t lun = pick_lun(g, gen);
	uint8_t cdb[16] = { FORMAT_UNIT };
	uint32_t kind;

	kind = rnd(gen, 64);
	if (g->many_stops && one_in(gen, 8))
		put_start_stop(g, gen, slot, lun);
	else if (kind < 2) {
		t_nop(g->t, slot);
		s->type = UFSHCI_UPIU_TRANSACTION_CODE_NOP_OUT;
		s->nsegs = 0;
	} else if (kind < 9)
		put_query(g, gen, slot);
	else if (kind < 11)
		put_start_stop(g, gen, slot, lun);
	else if (kind < 16)
		put_start_stop(g, gen, slot, LUN_DEVICE);
	else if (kind < 18)
		put_command(g, gen, slot, one_in(gen, 2) ? lun : LUN_DEVICE,
		    cdb, UFSHCI_DATA_DIRECTION_NO_DATA_TRANSFER, 0);
	else if (kind < 21)
		put_mode_select(g, gen, slot, lun);
	else if (kind < 24)
		put_unmap(g, gen, slot, lun);
	else if (kind < 30)
		put_inquiry(g, gen, slot, lun);
	else if (kind < 32)
		put_other_command(g, gen, slot, lun);
	else
		put_rw(g, gen, slot, lun);

	header = (void *)slot_ucd(g, slot);
	if (s->type == UFSHCI_UPIU_TRANSACTION_CODE_COMMAND &&
	    one_in(gen, 64)) {
		header->cmd_set_type = 1 + rnd(gen, 15);
		s->scsi = false;
	}
	if (one_in(gen, 4))
		t_utrd(g->t, slot)->interrupt = 0;
	memset(&s->stats, 0, sizeof(s->stats));
	s->busy = true;
}

/* The answers */

/* The bytes that block_if moves for a command that ends with GOOD */
static uint64_t
expected_bytes(const struct guest *g, const struct slot *s)
{
	uint64_t blocks;
	int i;

	switch (s->cdb[0]) {
	case READ_6:
	case READ_10:
	case READ_16:
		return (roundup2(MIN(s->edtl, s->blocks * UFS_BLOCK_SIZE),
		    UFS_BLOCK_SIZE));
	case WRITE_6:
	case WRITE_10:
	case WRITE_16:
	case VERIFY_10:
	case UNMAP:
		return ((uint64_t)s->blocks * UFS_BLOCK_SIZE);
	case FORMAT_UNIT:
		blocks = 0;
		for (i = 0; i < UFS_MAX_LU; i++)
			if (s->lun == i || (s->lun == LUN_DEVICE &&
			    is_disk(g, i)))
				blocks += g->dev->lus[i].blocks;
		return (blocks * UFS_BLOCK_SIZE);
	default:
		return (0);
	}
}

static bool
is_write(const struct slot *s)
{

	return (s->cdb[0] == WRITE_6 || s->cdb[0] == WRITE_10 ||
	    s->cdb[0] == WRITE_16);
}

/* Whether put_rw() has made the command */
static bool
is_rw(const struct slot *s)
{

	switch (s->cdb[0]) {
	case READ_6:
	case READ_10:
	case READ_16:
	case VERIFY_10:
	case SYNCHRONIZE_CACHE:
	case PRE_FETCH_10:
		return (true);
	default:
		return (is_write(s));
	}
}

static bool
in_range(const struct guest *g, const struct slot *s)
{
	const uint64_t max = g->dev->lus[s->lun].blocks;
	uint32_t blocks = s->blocks;

	/* A length of 0 means all blocks from the LBA on. */
	if (s->cdb[0] == SYNCHRONIZE_CACHE || s->cdb[0] == PRE_FETCH_10)
		blocks = MAX(blocks, 1);
	return (blocks <= max && s->lba <= max - blocks);
}

/* Whether the guest offers less data than the write needs */
static bool
is_short(const struct slot *s)
{

	return (is_write(s) && s->edtl < s->blocks * UFS_BLOCK_SIZE);
}

/* Checks a command that ended with GOOD. */
static void
check_good(const struct guest *g, int slot,
    const struct ufshci_cmd_response_upiu *resp)
{
	const struct slot *s = &slots[slot];
	const uint32_t len = s->blocks * UFS_BLOCK_SIZE;
	const uint8_t op = s->cdb[0];
	int i;

	ATF_REQUIRE_MSG(!s->stats.failed,
	    "slot %d: GOOD for opcode %#x after an error", slot, op);
	ATF_REQUIRE_EQ_MSG(expected_bytes(g, s), s->stats.moved,
	    "slot %d: opcode %#x moved %ju bytes", slot, op,
	    (uintmax_t)s->stats.moved);
	ATF_REQUIRE_EQ(0, resp->header.data_segment_length);
	if (is_rw(s))
		ATF_REQUIRE_MSG(is_disk(g, s->lun) && in_range(g, s) &&
		    !is_short(s) && !(is_write(s) && g->dev->lus[s->lun].ro),
		    "slot %d: GOOD for opcode %#x, LU %#x, LBA %#jx, %u blocks",
		    slot, op, s->lun, (uintmax_t)s->lba, s->blocks);
	if (op == READ_6 || op == READ_10 || op == READ_16) {
		check_buffer(g, slot, MIN(len, s->edtl));
		ATF_REQUIRE_EQ(MAX(len, s->edtl) - MIN(len, s->edtl),
		    be32toh(resp->residual_transfer_count));
	}
	for (i = 0; i < UFS_MAX_LU; i++) {
		if (s->stats.written[i] == 0)
			continue;
		if (op == FORMAT_UNIT || (op != WRITE_6 &&
		    s->cdb[1] == SRW10_FUA))
			ATF_REQUIRE_MSG(s->stats.flushed[i] >
			    s->stats.written[i],
			    "slot %d: opcode %#x has no flush after its data",
			    slot, op);
		store_max(&disk_good[i], s->stats.written[i]);
	}
}

/* Checks that a command to a disk was refused for a reason. */
static void
check_refused(const struct guest *g, int slot, uint8_t key, uint8_t asc)
{
	const struct slot *s = &slots[slot];
	bool legal;

	switch (key) {
	case SSD_KEY_NOT_READY:
		legal = T_LOAD(&sent.new_mode) ||
		    T_LOAD(&sent.lus[s->lun].stop);
		break;
	case SSD_KEY_UNIT_ATTENTION:
		legal = T_ADD(&sent.lus[s->lun].uas, -1) > 0;
		break;
	case SSD_KEY_ILLEGAL_REQUEST:
		legal = !is_rw(s) || (asc == 0x21 && !in_range(g, s)) ||
		    (asc == 0x24 && is_short(s));
		break;
	case SSD_KEY_DATA_PROTECT:
		legal = !is_rw(s) || (is_write(s) &&
		    (g->dev->lus[s->lun].ro ||
		    T_LOAD(&sent.lus[s->lun].protect)));
		break;
	default:
		legal = false;
		break;
	}
	ATF_REQUIRE_MSG(legal, "slot %d: opcode %#x, LU %d, LBA %#jx, "
	    "%u blocks, EDTL %#x has no reason for sense key %#x, code %#x",
	    slot, s->cdb[0], s->lun, (uintmax_t)s->lba, s->blocks, s->edtl,
	    key, asc);
}

/* Checks the answer to a valid request, after its doorbell bit is clear. */
static void
check_answer(const struct guest *g, int slot)
{
	const struct ufshci_cmd_response_upiu *resp;
	const struct slot *s = &slots[slot];
	uint8_t key, status;

	ATF_REQUIRE_EQ_MSG(UFSHCI_UTR_OCS_SUCCESS,
	    t_utrd(g->t, slot)->overall_command_status, "slot %d: OCS %#x",
	    slot, t_utrd(g->t, slot)->overall_command_status);
	resp = (const void *)t_resp(g->t, slot);
	ATF_REQUIRE_EQ(slot, resp->header.task_tag);
	/* The type of a response is that of its request plus 20h. */
	ATF_REQUIRE_EQ(s->type + 0x20, resp->header.trans_type);
	if (s->type != UFSHCI_UPIU_TRANSACTION_CODE_COMMAND)
		return;

	ATF_REQUIRE_EQ(s->lun, resp->header.lun);
	ATF_REQUIRE_EQ(s->scsi ? 0 : 1, resp->header.response);
	if (!s->scsi)
		return;
	status = resp->header.ext_iid_or_status;
	if (status == SCSI_STATUS_OK) {
		check_good(g, slot, resp);
		return;
	}
	ATF_REQUIRE_EQ(SCSI_STATUS_CHECK_COND, status);
	ATF_REQUIRE_EQ(sizeof(resp->sense_data),
	    be16toh(resp->sense_data_len));
	key = resp->sense_data[2];
	ATF_REQUIRE_EQ_MSG(s->stats.failed, key == SSD_KEY_MEDIUM_ERROR,
	    "slot %d: opcode %#x, sense key %#x %s an error", slot, s->cdb[0],
	    key, s->stats.failed ? "after" : "without");
	if (s->stats.failed)
		return;
	ATF_REQUIRE_MSG(s->stats.moved == 0,
	    "slot %d: opcode %#x was refused and moved data", slot, s->cdb[0]);
	if (is_disk(g, s->lun))
		check_refused(g, slot, key, resp->sense_data[12]);
}

/*
 * What holds when nothing is outstanding
 */

static void
check_lu_idle(struct ufs_lu *lu)
{

	ATF_REQUIRE_MSG(TAILQ_EMPTY(&lu->waiting) &&
	    TAILQ_EMPTY(&lu->running) && TAILQ_EMPTY(&lu->aborted) &&
	    TAILQ_EMPTY(&lu->ending) && TAILQ_EMPTY(&lu->tms),
	    "LU %#x has a request that does not end", lu->lun);
	ATF_REQUIRE_EQ_MSG(0, lu->nrunning, "LU %#x: nrunning is %d", lu->lun,
	    lu->nrunning);
	ATF_REQUIRE_EQ_MSG(0, lu->nexclusive, "LU %#x: nexclusive is %d",
	    lu->lun, lu->nexclusive);
}

/* Whether a function is for one command, UFS 2.2 section 10.9.8 */
static bool
is_for_one(uint8_t func)
{

	return (func == UFSHCI_TASK_MGMT_FUNCTION_ABORT_TASK ||
	    func == UFSHCI_TASK_MGMT_FUNCTION_QUERY_TASK);
}

/* Whether a function is for the commands of all initiators */
static bool
is_for_all(uint8_t func)
{

	return (func == UFSHCI_TASK_MGMT_FUNCTION_CLEAR_TASK_SET ||
	    func == UFSHCI_TASK_MGMT_FUNCTION_LOGICAL_UNIT_RESET);
}

/* Whether a task management request is for this command */
static bool
is_target(const struct ufs_tm *tm, const struct ufs_task *task)
{
	const struct ufshci_upiu_header *req = (const void *)task->req;

	return (task->seq < tm->seq &&
	    (is_for_all(tm->func) || req->iid == tm->iid) &&
	    (!is_for_one(tm->func) || req->task_tag == tm->tag));
}

static void
check_lu_progress(const struct ufs_lu *lu)
{
	const struct ufs_task *first, *task;
	const struct ufs_tm *tm;
	bool waits;

	first = TAILQ_FIRST(&lu->waiting);
	if (first != NULL && lu->nrunning < UFS_LU_INFLIGHT) {
		if (first->attr == T_ATTR_ORDERED)
			waits = lu->nrunning > 0;
		else
			waits = first->attr == T_ATTR_SIMPLE &&
			    lu->nexclusive > 0;
		/* block_if would delay a request that starts there. */
		if (first->lba != 0 && !first->released)
			TAILQ_FOREACH(task, &lu->running, link)
				waits |= task->end_lba == first->lba;
		ATF_REQUIRE_MSG(waits,
		    "LU %#x: a command could run, and it still waits",
		    lu->lun);
	}
	TAILQ_FOREACH(tm, &lu->tms, link) {
		waits = false;
		TAILQ_FOREACH(task, &lu->running, link)
			waits |= is_target(tm, task);
		ATF_REQUIRE_MSG(waits,
		    "LU %#x: function %#x could be answered, and still waits",
		    lu->lun, tm->func);
	}
}

/*
 * Checks that nothing waits without a reason.  This is only true while no
 * thread is in the model.
 */
static void
check_progress(const struct guest *g)
{
	const struct ufs_dev *dev = g->dev;
	int i;

	for (i = 0; i < UFS_MAX_LU; i++)
		if (dev->lus[i].present)
			check_lu_progress(&dev->units[i]);
	for (i = 0; i < UFS_NUM_WLU; i++)
		check_lu_progress(&dev->wlus[i]);
	ATF_REQUIRE_MSG(dev->mode_change == NULL || dev->nactive > 0,
	    "a change of the power mode could go on, and it still waits");
}

/* Without block_if requests, all requests have to have ended. */
static void
check_idle(const struct guest *g)
{
	struct ufs_dev *dev = g->dev;
	uint8_t mode;
	int i;

	ATF_REQUIRE_EQ(0, blk_npending());
	for (i = 0; i < UFS_MAX_LU; i++)
		if (dev->lus[i].present)
			check_lu_idle(&dev->units[i]);
	for (i = 0; i < UFS_NUM_WLU; i++)
		check_lu_idle(&dev->wlus[i]);
	ATF_REQUIRE_EQ_MSG(0, dev->nactive, "nactive is %d", dev->nactive);
	ATF_REQUIRE(dev->mode_change == NULL);
	mode = ufs_dev_power_mode(dev);
	ATF_REQUIRE_MSG(mode == UFS_POWER_ACTIVE || mode == UFS_POWER_SLEEP ||
	    mode == UFS_POWER_POWERDOWN, "the power mode is %#x", mode);
	ATF_REQUIRE_EQ(0, t_nowned());
}

/*
 * Checks that data is flushed when it has to be.  When the device sleeps this
 * is all data.  For an LU that has stopped or has no write cache it is the data
 * of commands that ended with GOOD.
 */
static void
check_flushed(const struct guest *g)
{
	const struct ufs_lu *lu;
	const uint8_t mode = ufs_dev_power_mode(g->dev);
	uint64_t written;
	int i;

	for (i = 0; i < UFS_MAX_LU; i++) {
		if (!is_disk(g, i))
			continue;
		lu = &g->dev->units[i];
		written = 0;
		if (mode != UFS_POWER_ACTIVE)
			written = T_LOAD(&disk_written[i]);
		else if (!T_LOAD(&sent.lus[i].unflushed) && (lu->stopped ||
		    (lu->mode.caching.flags1 & SCP_WCE) == 0 ||
		    (lu->mode.control.eca_and_aen & SCP_SWP) != 0))
			written = T_LOAD(&disk_good[i]);
		ATF_REQUIRE_MSG(written == 0 ||
		    T_LOAD(&disk_flushed[i]) > written,
		    "LU %d has data that is not flushed: mode %#x, stopped %d, "
		    "WCE %#x, SWP %#x", i, mode, lu->stopped,
		    lu->mode.caching.flags1 & SCP_WCE,
		    lu->mode.control.eca_and_aen & SCP_SWP);
	}
}

/* Checks what a bus error has stopped, and what else keeps doorbell bits. */
static void
check_lists(const struct guest *g, uint32_t mask)
{
	const uint32_t cnr = t_rd(g->t, T_REG(utrlcnr));
	const uint32_t dbr = t_rd(g->t, T_REG(utrldbr));
	const bool error = (t_rd(g->t, T_REG(is)) & T_IS_SBFES) != 0;

	ATF_REQUIRE_EQ_MSG(mask, dbr | cnr,
	    "slots %#x: UTRLDBR is %#x, UTRLCNR is %#x", mask, dbr, cnr);
	ATF_REQUIRE_EQ_MSG(0, dbr & cnr, "UTRLDBR is %#x, UTRLCNR is %#x", dbr,
	    cnr);
	ATF_REQUIRE_MSG(error || dbr == 0 || T_LOAD(&sent.aborts),
	    "UTRLDBR is %#x", dbr);
	ATF_REQUIRE_EQ(error ? 0 : 1, t_rd(g->t, T_REG(utrlrsr)));
	ATF_REQUIRE_EQ(error ? 0 : 1, t_rd(g->t, T_REG(utmrlrsr)));
	ATF_REQUIRE(error || t_rd(g->t, T_REG(utmrldbr)) == 0);
}

/* Checks what a reset does to the device, UFS 2.2 table 7-2 and 7-3. */
static void
check_reset(const struct guest *g)
{
	const struct ufs_lu *lu;
	int i;

	ATF_REQUIRE_EQ(UFS_POWER_ACTIVE, ufs_dev_power_mode(g->dev));
	for (i = 0; i < UFS_MAX_LU; i++) {
		if (!is_disk(g, i))
			continue;
		lu = &g->dev->units[i];
		ATF_REQUIRE(lu->ua);
		ATF_REQUIRE(!lu->stopped);
		ATF_REQUIRE_EQ(0, memcmp(&lu->mode, &lu->mode_saved,
		    sizeof(lu->mode)));
	}
}

/*
 * Resets the controller, often during host I/O.  Its registers have to get
 * their reset values.
 */
static void
reset(const struct guest *g, struct gen *gen)
{
	uint8_t ocs[T_SLOTS];
	uint64_t seq;
	uint32_t dbr;
	bool enabled;
	int i;

	if (one_in(gen, 2))
		while (end_one(g, gen))
			;
	dbr = t_rd(g->t, T_REG(utrldbr));
	for (i = 0; i < T_SLOTS; i++)
		ocs[i] = t_utrd(g->t, i)->overall_command_status;
	enabled = t_rd(g->t, T_REG(hce)) != 0;
	(void)t_resets();
	t_wr(g->t, T_REG(hce), 0);
	seq = blk_seq();
	while (blk_npending() > 0) {
		ATF_REQUIRE_EQ(1, t_rd(g->t, T_REG(hce)));
		/* All of this has no effect now. */
		t_wr(g->t, T_REG(hce), rnd(gen, 2));
		t_ring(g->t, rnd32(gen));
		(void)end_one(g, gen);
	}
	ATF_REQUIRE_EQ_MSG(seq, blk_seq(), "host I/O starts after HCE = 0");
	ATF_REQUIRE_EQ(0, t_rd(g->t, T_REG(hce)));
	ATF_REQUIRE_EQ(0, t_rd(g->t, T_REG(hcs)));
	ATF_REQUIRE_EQ(0, t_rd(g->t, T_REG(is)));
	ATF_REQUIRE_EQ(0, t_rd(g->t, T_REG(utrldbr)));
	ATF_REQUIRE_EQ(0, t_rd(g->t, T_REG(utmrldbr)));
	/* The data of a read can be anywhere if the request is not valid. */
	for (i = 0; g->valid && i < T_SLOTS; i++)
		ATF_REQUIRE_MSG((dbr & 1u << i) == 0 ||
		    t_utrd(g->t, i)->overall_command_status == ocs[i],
		    "slot %d has an answer after a reset", i);
	check_idle(g);
	if (enabled) {
		ATF_REQUIRE_EQ(1, t_resets());
		check_reset(g);
	}
}

/* Enables the controller again, with random settings. */
static void
bring_up(struct guest *g, struct gen *gen)
{
	int i;

	timer_select(g->t);
	t_up(g->t);
	g->two_dw = one_in(gen, 4);
	t_wr(g->t, T_REG(config), g->two_dw ? T_CONFIG_2DW : 0);
	memset(&sent, 0, sizeof(sent));
	for (i = 0; i < UFS_MAX_LU; i++)
		T_STORE(&sent.lus[i].uas, 1);
	memset(tms, 0, sizeof(tms));
}

/*
 * Sends the command in a slot to an idle device and waits for its answer.
 * Returns whether it ended with GOOD.
 */
static bool
run_slot(const struct guest *g, struct gen *gen, int slot)
{
	const struct ufshci_upiu_header *resp;

	memset(&slots[slot].stats, 0, sizeof(slots[slot].stats));
	t_ring(g->t, 1u << slot);
	while (end_one(g, gen))
		;
	ATF_REQUIRE_EQ_MSG(0, t_rd(g->t, T_REG(utrldbr)),
	    "opcode %#x does not end", slots[slot].cdb[0]);
	check_answer(g, slot);
	resp = (const void *)t_resp(g->t, slot);
	return (resp->ext_iid_or_status == SCSI_STATUS_OK);
}

/*
 * Sends one command to an idle device until it ends with GOOD.  The first time
 * it can get a unit attention.
 */
static void
do_command(const struct guest *g, struct gen *gen, uint8_t lun,
    const uint8_t cdb[16], const void *params, size_t len)
{
	const struct ufshci_cmd_response_upiu *resp;
	int i, slot;

	for (i = 0; i < 2; i++) {
		slot = rnd(gen, T_SLOTS);
		put_command(g, gen, slot, lun, cdb, len != 0 ?
		    UFSHCI_DATA_DIRECTION_FROM_SYS_TO_TGT :
		    UFSHCI_DATA_DIRECTION_NO_DATA_TRANSFER, len);
		fill_params(g, slot, params, len);
		if (run_slot(g, gen, slot))
			return;
	}
	resp = (const void *)t_resp(g->t, slot);
	atf_tc_fail("LU %#x: opcode %#x ends with sense key %#x, code %#x/%#x",
	    lun, cdb[0], resp->sense_data[2], resp->sense_data[12],
	    resp->sense_data[13]);
}

/* Makes the device and its disks ready for I/O, as a guest driver does. */
static void
make_ready(struct guest *g, struct gen *gen)
{
	const uint8_t select[16] = { MODE_SELECT_10, SMS_PF | SMS_SP,
	    [8] = sizeof(struct mode_list) };
	const uint8_t active[16] = { START_STOP_UNIT, [4] = SSS_PC_ACTIVE };
	const uint8_t start[16] = { START_STOP_UNIT, [4] = SSS_START };
	const uint8_t ready[16] = { TEST_UNIT_READY };
	const struct mode_list list = { .pages = g->pages };
	const bool errors = g->errors;
	const bool valid = g->valid;
	uint8_t lun;

	g->errors = false;
	g->valid = true;
	do_command(g, gen, LUN_DEVICE, active, NULL, 0);
	for (lun = 0; lun < UFS_MAX_LU; lun++) {
		if (!is_disk(g, lun))
			continue;
		do_command(g, gen, lun, start, NULL, 0);
		do_command(g, gen, lun, select, &list, sizeof(list));
		do_command(g, gen, lun, ready, NULL, 0);
	}
	g->errors = errors;
	g->valid = valid;
	t_wr(g->t, T_REG(utrlcnr), ~0u);
	t_wr(g->t, T_REG(is), ~0u);
}

/* Checks that every slot works, and that a read and a write do. */
static void
check_alive(struct guest *g, struct gen *gen)
{
	const uint8_t lun = is_disk(g, 0) ? 0 : 6;
	const uint8_t rw[][16] = {
		{ READ_10, [5] = 3, [8] = 2 },
		{ WRITE_10, [5] = 5, [8] = 1 },
	};
	const bool errors = g->errors;
	const bool valid = g->valid;
	struct slot *s;
	int i, slot;

	for (slot = 0; slot < T_SLOTS; slot++)
		t_nop(g->t, slot);
	t_ring(g->t, ~0u);
	ATF_REQUIRE_EQ(0, t_rd(g->t, T_REG(utrldbr)));
	ATF_REQUIRE_EQ(~0u, t_rd(g->t, T_REG(utrlcnr)));
	for (slot = 0; slot < T_TM_SLOTS; slot++)
		t_tm(g->t, slot, UFSHCI_TASK_MGMT_FUNCTION_QUERY_TASK, 0, 0);
	ATF_REQUIRE_EQ(0, t_rd(g->t, T_REG(utmrldbr)));
	make_ready(g, gen);

	g->errors = false;
	g->valid = true;
	for (i = 0; i < 2; i++) {
		slot = rnd(gen, T_SLOTS);
		s = &slots[slot];
		put_command(g, gen, slot, lun, rw[i], i == 0 ?
		    UFSHCI_DATA_DIRECTION_FROM_TGT_TO_SYS :
		    UFSHCI_DATA_DIRECTION_FROM_SYS_TO_TGT,
		    rw[i][8] * UFS_BLOCK_SIZE);
		s->lba = rw[i][5];
		s->blocks = rw[i][8];
		fill_buffer(g, slot, i == 1);
		ATF_REQUIRE(run_slot(g, gen, slot));
	}
	g->errors = errors;
	g->valid = valid;
}

/*
 * Invalid requests
 */

/* Flips a random bit of a request. */
static void
flip_bit(const struct guest *g, struct gen *gen, int slot)
{
	const struct slot *s = &slots[slot];
	uint32_t size;
	uint8_t *p;

	switch (rnd(gen, 8)) {
	case 0:
	case 1:
	case 2:
		p = (uint8_t *)t_utrd(g->t, slot);
		size = sizeof(struct ufshci_utp_xfer_req_desc);
		break;
	case 3:
	case 4:
	case 5:
		p = slot_ucd(g, slot);
		size = UFS_UPIU_SIZE;
		break;
	case 6:
		p = slot_ucd(g, slot) + UFSHCI_UTP_XFER_REQ_SIZE +
		    UFSHCI_UTP_XFER_RESP_SIZE;
		size = MAX(s->nsegs, 1) * sizeof(struct ufshci_prdt_entry);
		break;
	default:			/* a parameter list */
		p = t_mem(g->t, s->nsegs > 0 ? s->segs[0].addr : T_DATA);
		size = 64;
		break;
	}
	p[rnd(gen, size)] ^= 1u << rnd(gen, 8);
}

/* Moves a part of a request to the end of guest memory, or beyond it. */
static void
move_to_edge(const struct guest *g, struct gen *gen, int slot)
{
	struct ufshci_utp_xfer_req_desc *utrd = t_utrd(g->t, slot);
	struct ufshci_prdt_entry *prdt;
	const uint8_t *ucd = slot_ucd(g, slot);
	const uint32_t off = 4 * rnd(gen, 1024);
	uint64_t addr;

	addr = one_in(gen, 4) ? -(uint64_t)off : T_MEM_SIZE - off;
	if (one_in(gen, 2)) {
		addr = rounddown2(addr, 128);
		utrd->utp_command_descriptor_base_address = addr;
		utrd->utp_command_descriptor_base_address_upper = addr >> 32;
		if (addr >= T_DATA && addr < T_MEM_SIZE)
			memcpy(t_mem(g->t, addr), ucd, T_MEM_SIZE - addr);
		/* These two can follow the request directly. */
		if (one_in(gen, 2))
			utrd->response_upiu_offset = (32 + 4 *
			    rnd(gen, 32)) / 4;
	} else {
		prdt = (void *)(slot_ucd(g, slot) + UFSHCI_UTP_XFER_REQ_SIZE +
		    UFSHCI_UTP_XFER_RESP_SIZE);
		prdt += rnd(gen, MAX(slots[slot].nsegs, 1));
		prdt->data_base_address = addr;
		if (!g->two_dw || one_in(gen, 2))
			prdt->data_base_address_upper = addr >> 32;
	}
}

static uint8_t
pick_tm_func(struct gen *gen)
{
	static const uint8_t funcs[] = {
		UFSHCI_TASK_MGMT_FUNCTION_ABORT_TASK,
		UFSHCI_TASK_MGMT_FUNCTION_ABORT_TASK,
		UFSHCI_TASK_MGMT_FUNCTION_ABORT_TASK,
		UFSHCI_TASK_MGMT_FUNCTION_ABORT_TASK_SET,
		UFSHCI_TASK_MGMT_FUNCTION_CLEAR_TASK_SET,
		UFSHCI_TASK_MGMT_FUNCTION_LOGICAL_UNIT_RESET,
		UFSHCI_TASK_MGMT_FUNCTION_QUERY_TASK,
		UFSHCI_TASK_MGMT_FUNCTION_QUERY_TASK,
		UFSHCI_TASK_MGMT_FUNCTION_QUERY_TASK,
		UFSHCI_TASK_MGMT_FUNCTION_QUERY_TASKSET,
		0,
	};

	return (funcs[rnd(gen, nitems(funcs))]);
}

/*
 * Puts a task management request into a slot, which must be free if the
 * request has to be valid.  Returns the bit of the slot, or 0 if it is not.
 */
static uint32_t
put_tm(const struct guest *g, struct gen *gen, int slot)
{
	struct ufshci_utp_task_mgmt_req_desc *utmrd;
	struct ufshci_task_mgmt_request_upiu *upiu;
	const uint8_t func = pick_tm_func(gen);
	const uint8_t lun = pick_lun(g, gen);
	const uint8_t iid = pick_iid(gen);
	const uint8_t tag = rnd(gen, T_SLOTS);
	const uint8_t interrupt = rnd(gen, 2);
	int i;

	if (g->valid && tms[slot].busy)
		return (0);
	tms[slot].busy = true;
	tms[slot].cleared = false;
	tms[slot].func = func;
	tms[slot].lun = lun;
	tms[slot].iid = iid;
	tms[slot].tag = tag;
	for (i = 0; i < T_SLOTS; i++)
		tms[slot].ids[i] = T_LOAD(&slots[i].id);

	t_tm_put(g->t, slot, func, lun, tag);
	utmrd = t_utmrd(g->t, slot);
	utmrd->interrupt = interrupt;
	upiu = (void *)utmrd->request_upiu;
	upiu->header.iid = iid;
	upiu->input_param3 = htobe32(iid);
	if (!g->valid)
		((uint8_t *)utmrd)[rnd(gen, sizeof(*utmrd))] ^=
		    1u << rnd(gen, 8);
	if (!g->valid || (func != UFSHCI_TASK_MGMT_FUNCTION_QUERY_TASK &&
	    func != UFSHCI_TASK_MGMT_FUNCTION_QUERY_TASKSET))
		T_STORE(&sent.aborts, true);
	if (func == UFSHCI_TASK_MGMT_FUNCTION_LOGICAL_UNIT_RESET &&
	    is_disk(g, lun)) {
		T_ADD(&sent.lus[lun].uas, 1);
		/* This can turn off the write cache without a flush. */
		T_STORE(&sent.lus[lun].unflushed, true);
	}
	return (1u << slot);
}

/*
 * Checks the answer to a valid task management request.  After FUNCTION
 * COMPLETE a command that is not answered will never be.  This is not certain
 * for a command that was sent at the same time.  A command of another initiator
 * still has to get its answer.
 */
static void
check_tm_answer(const struct guest *g, int slot)
{
	const uint8_t func = tms[slot].func;
	const bool query = func == UFSHCI_TASK_MGMT_FUNCTION_QUERY_TASK ||
	    func == UFSHCI_TASK_MGMT_FUNCTION_QUERY_TASKSET;
	const uint8_t lun = tms[slot].lun;
	uint64_t id, now;
	int i, service;

	tms[slot].busy = false;
	service = tm_service(g->t, slot);
	if (service != -1 && t_utmrd(g->t, slot)->interrupt != 0)
		T_ADD(&sent.irqs, 1);
	switch (service) {
	case -1:
		/* The doorbell write came too late, or UTMRLCLR was used. */
		ATF_REQUIRE(t_rd(g->t, T_REG(utmrlrsr)) == 0 ||
		    tms[slot].cleared);
		break;
	case UFSHCI_TASK_MGMT_SERVICE_RESPONSE_FUNCTION_COMPLETE:
		break;
	case UFSHCI_TASK_MGMT_SERVICE_RESPONSE_FUNCTION_SUCCEEDED:
		ATF_REQUIRE_MSG(query, "function %#x gets 08h", func);
		return;
	case UFSHCI_TASK_MGMT_SERVICE_RESPONSE_FUNCTION_NOT_SUPPORTED:
		ATF_REQUIRE_EQ_MSG(0, func, "function %#x gets 04h", func);
		return;
	case UFSHCI_TASK_MGMT_SERVICE_RESPONSE_INCORRECT_LUN:
		ATF_REQUIRE_MSG(!is_disk(g, lun) && !is_wlun(lun),
		    "LU %#x gets 09h", lun);
		return;
	default:		/* The device sleeps. */
		ATF_REQUIRE_EQ(
		    UFSHCI_TASK_MGMT_SERVICE_RESPONSE_FUNCTION_FAILED, service);
		return;
	}

	for (i = 0; i < T_SLOTS; i++) {
		id = tms[slot].ids[i];
		if (is_for_one(func) && tms[slot].tag != i)
			continue;
		now = T_LOAD(&slots[i].id);
		if (!is_for_all(func) && (now & ID_RUNG) != 0 &&
		    ID_IID(now) != tms[slot].iid)
			continue;
		if (now != id || (id & ID_RUNG) == 0 || service == -1)
			store_max(&slots[i].raced, now);
		else if (ID_LUN(id) == lun &&
		    (t_rd(g->t, T_REG(utrldbr)) & 1u << i) != 0 &&
		    T_LOAD(&slots[i].id) == id)
			store_max(&slots[i].removed, id);
	}
}

/* A guest can use the memory of a request again when its bit is clear. */
static void
overwrite(const struct guest *g, int slot)
{
	const struct slot *s = &slots[slot];
	int i;

	memset(slot_ucd(g, slot), 0xff, UFSHCI_UTP_XFER_REQ_SIZE +
	    UFSHCI_UTP_XFER_RESP_SIZE + s->nsegs *
	    (g->two_dw ? 8 : sizeof(struct ufshci_prdt_entry)));
	for (i = 0; i < s->nsegs; i++)
		memset(t_mem(g->t, s->segs[i].addr), 0xff, s->segs[i].len);
}

/* Checks a valid request whose doorbell bit is clear, and frees its slot. */
static void
end_request(const struct guest *g, int slot)
{
	const struct ufshci_utp_xfer_req_desc *utrd = t_utrd(g->t, slot);
	struct slot *s = &slots[slot];
	uint64_t id;

	s->busy = false;
	id = T_LOAD(&s->id);
	if (utrd->overall_command_status == UFSHCI_UTR_OCS_INVALID) {
		/* The doorbell write came too late, or UTRLCLR was used. */
		ATF_REQUIRE_MSG(t_rd(g->t, T_REG(utrlrsr)) == 0 ||
		    T_LOAD(&s->clears) != s->clears_seen,
		    "slot %d ends without an answer", slot);
		/* It can stop the LU or change its mode without a flush. */
		if ((s->cdb[0] == START_STOP_UNIT ||
		    s->cdb[0] == MODE_SELECT_10) && is_disk(g, s->lun))
			T_STORE(&sent.lus[s->lun].unflushed, true);
		overwrite(g, slot);
		return;
	}
	ATF_REQUIRE_MSG(T_LOAD(&s->removed) != id,
	    "slot %d gets an answer after it was aborted", slot);
	check_answer(g, slot);
	if (utrd->interrupt != 0)
		T_ADD(T_LOAD(&s->clears) == s->clears_seen ?
		    &sent.irqs : &sent.clear_irqs, 1);
	overwrite(g, slot);
}

/* Checks all valid requests when no block_if request is left. */
static void
check_all(const struct guest *g)
{
	struct slot *s;
	uint64_t id;
	uint32_t dbr, ia, irqs, max, min;
	int slot;

	check_idle(g);
	ATF_REQUIRE_MSG(g->bus_errors || t_rd(g->t, T_REG(utmrldbr)) == 0,
	    "UTMRLDBR is %#x", t_rd(g->t, T_REG(utmrldbr)));
	for (slot = 0; slot < T_TM_SLOTS; slot++)
		if (tms[slot].busy)
			check_tm_answer(g, slot);
	dbr = t_rd(g->t, T_REG(utrldbr));
	for (slot = 0; slot < T_SLOTS; slot++) {
		s = &slots[slot];
		if (!s->busy)
			continue;
		if ((dbr & 1u << slot) == 0) {
			end_request(g, slot);
			continue;
		}
		ATF_REQUIRE_EQ_MSG(UFSHCI_UTR_OCS_INVALID,
		    t_utrd(g->t, slot)->overall_command_status,
		    "slot %d is not complete and has an answer", slot);
		id = T_LOAD(&s->id);
		ATF_REQUIRE_MSG(g->bus_errors ||
		    T_LOAD(&s->removed) == id ||
		    ID_SAME(T_LOAD(&s->raced), id),
		    "slot %d (LU %#x, opcode %#x) gets no answer", slot,
		    s->lun, s->cdb[0]);
	}

	/* The guest gets an interrupt for each request that asked for it. */
	irqs = t_irqs(g->t);
	min = T_LOAD(&sent.irqs);
	max = min + T_LOAD(&sent.clear_irqs);
	ia = t_rd(g->t, T_REG(utriacr));
	ATF_REQUIRE_MSG(g->bus_errors ||
	    (irqs >= min && (irqs <= max || (ia & T_IAEN) != 0)),
	    "%u interrupts and not %u to %u, UTRIACR is %#x", irqs, min, max,
	    ia);
	if ((ia & T_IASB) != 0 && (ia & T_IATOVAL) != 0 &&
	    (t_rd(g->t, T_REG(is)) & T_IS_UTRCS) == 0) {
		ATF_REQUIRE_MSG(timer_msecs() > 0, "no timer, UTRIACR is %#x",
		    ia);
		timer_fire();
		ATF_REQUIRE((t_rd(g->t, T_REG(is)) & T_IS_UTRCS) != 0);
	}
	if (!g->no_flush && !g->bus_errors)
		check_flushed(g);
}

/*
 * Another vCPU changes a request between two mappings of guest memory.  This
 * cannot find a value that the model reads twice through one mapping.
 */
struct scribble {
	const struct guest *g;
	struct gen	*gen;
	uint32_t	mask;		/* slots */
};

static void
scribble(void *arg)
{
	struct scribble *sc = arg;
	int slot;

	do
		slot = rnd(sc->gen, T_SLOTS);
	while ((sc->mask & 1u << slot) == 0);
	flip_bit(sc->g, sc->gen, slot);
	t_on_map(scribble, arg);
}

/*
 * fuzz_registers
 */

static uint32_t
random_bits(struct gen *gen)
{
	uint32_t value;

	switch (rnd(gen, 8)) {
	case 0:
		return (0);
	case 1:
		return (~0u);
	case 2:
		return (rnd32(gen));
	default:
		value = 1u << rnd(gen, 32);
		return (one_in(gen, 2) ? value | 1u << rnd(gen, 32) : value);
	}
}

/* An address in guest memory, mostly the right one */
static uint32_t
random_base(struct gen *gen, uint32_t base)
{

	switch (rnd(gen, 32)) {
	case 0:
		return (rnd32(gen));
	case 1:
		return (T_MEM_SIZE - 1024 * rnd(gen, 3));
	default:
		return (base);
	}
}

static uint32_t
random_uic_attr(struct gen *gen)
{
	static const uint16_t ids[] = { PA_AvailTxDataLanes, PA_TxGear,
	    PA_PWRMode, PA_RxGear, PA_TActivate, PA_PWRModeUserData5,
	    DME_LocalAFC0ReqTimeOutVal, 0 };

	return ((uint32_t)ids[rnd(gen, nitems(ids))] << 16 | rnd(gen, 2));
}

/* Puts requests into slots, before their doorbell bits are written. */
static void
fill_slots(const struct guest *g, struct gen *gen, uint32_t mask)
{
	const uint32_t busy = t_rd(g->t, T_REG(utrldbr));
	int slot;

	for (slot = 0; slot < T_SLOTS; slot++) {
		if ((mask & ~busy & 1u << slot) == 0 || one_in(gen, 8))
			continue;
		put_request(g, gen, slot);
		if (one_in(gen, 4))
			flip_bit(g, gen, slot);
		else if (one_in(gen, 64))
			move_to_edge(g, gen, slot);
	}
}

/* Returns a value that has an effect in this register. */
static uint32_t
random_value(const struct guest *g, struct gen *gen, uint32_t off)
{
	uint32_t value;

	switch (off) {
	case T_REG(hce):
		/* Most resets are done by the caller, which enables it. */
		return (one_in(gen, 64) ? 0 :
		    1 | (one_in(gen, 4) ? rnd32(gen) : 0));
	case T_REG(utrlrsr):
	case T_REG(utmrlrsr):
		return (one_in(gen, 8) ? random_bits(gen) : 1);
	case T_REG(utrlba):
		return (random_base(gen, 0x1000));
	case T_REG(utmrlba):
		return (random_base(gen, 0x2000));
	case T_REG(utrlbau):
	case T_REG(utmrlbau):
		return (one_in(gen, 256) ? random_bits(gen) : 0);
	case T_REG(utrldbr):
		value = random_bits(gen);
		fill_slots(g, gen, value);
		return (value);
	case T_REG(utmrldbr):
		return (put_tm(g, gen, rnd(gen, T_TM_SLOTS)) |
		    (one_in(gen, 8) ? random_bits(gen) : 0));
	case T_REG(utrlclr):
	case T_REG(utmrlclr):
		return (~random_bits(gen));
	case T_REG(uiccmd):
		return (one_in(gen, 8) ? rnd32(gen) :
		    1 + rnd(gen, UFSHCI_DME_TEST_MODE));
	case T_REG(ucmdarg1):
		return (random_uic_attr(gen));
	case T_REG(config):
		return (one_in(gen, 8) ? random_bits(gen) :
		    g->two_dw ? T_CONFIG_2DW : 0);
	default:
		return (random_bits(gen));
	}
}

/* Checks the registers after an access. */
static void
check_regs(const struct guest *g)
{
	const struct tctx *t = g->t;
	uint32_t hcs, is;
	bool link;

	ATF_REQUIRE_EQ(g->cap, t_rd(g->t, T_REG(cap)));
	ATF_REQUIRE_EQ(g->ver, t_rd(g->t, T_REG(ver)));
	is = t_rd(g->t, T_REG(is));
	ATF_REQUIRE_EQ_MSG((is & t_rd(g->t, T_REG(ie))) != 0, t->lintr,
	    "IS is %#x, IE is %#x, INTx is %d", is, t_rd(g->t, T_REG(ie)),
	    t->lintr);
	hcs = t_rd(g->t, T_REG(hcs));
	link = UFSHCIV(UFSHCI_HCS_REG_DP, hcs) != 0;
	/* Section 5.3.4: a list that runs needs the link and a free slot. */
	ATF_REQUIRE(t_rd(g->t, T_REG(utrlrsr)) == 0 ||
	    (UFSHCIV(UFSHCI_HCS_REG_UTRLRDY, hcs) != 0) ==
	    (link && t_rd(g->t, T_REG(utrldbr)) != ~0u));
	ATF_REQUIRE(t_rd(g->t, T_REG(utmrlrsr)) == 0 ||
	    (UFSHCIV(UFSHCI_HCS_REG_UTMRLRDY, hcs) != 0) ==
	    (link && t_rd(g->t, T_REG(utmrldbr)) != (1u << T_TM_SLOTS) - 1));
	ATF_REQUIRE(link || UFSHCIV(UFSHCI_HCS_REG_UTRLRDY, hcs) == 0);
	ATF_REQUIRE(link || UFSHCIV(UFSHCI_HCS_REG_UTMRLRDY, hcs) == 0);
	/* Without a link nothing reaches the device. */
	if (!link && UFSHCIV(UFSHCI_HCS_REG_UCRDY, hcs) != 0)
		check_idle(g);
	check_progress(g);
}

/* Writes UTRLRSR or UTMRLRSR.  A start needs a list that is ready. */
static void
write_run_stop(const struct guest *g, uint32_t off, uint32_t value)
{
	const uint32_t ready = off == T_REG(utrlrsr) ?
	    UFSHCIM(UFSHCI_HCS_REG_UTRLRDY) : UFSHCIM(UFSHCI_HCS_REG_UTMRLRDY);
	const bool can_run = t_rd(g->t, off) != 0 ||
	    (t_rd(g->t, T_REG(hcs)) & ready) != 0;

	t_wr(g->t, off, value);
	ATF_REQUIRE_EQ(can_run && (value & 1) != 0, t_rd(g->t, off));
}

/* Starts the link again after a UIC command has reset the device. */
static void
start_link(const struct guest *g, struct gen *gen)
{

	t_wr(g->t, T_REG(uiccmd), UFSHCI_DME_LINK_STARTUP);
	ATF_REQUIRE(UFSHCIV(UFSHCI_HCS_REG_DP, t_rd(g->t, T_REG(hcs))) != 0);
	if (one_in(gen, 4))
		return;
	/* The slots from before the reset are still in use. */
	t_wr(g->t, T_REG(utrlclr), 0);
	t_wr(g->t, T_REG(utmrlclr), 0);
}

/* Reads or writes a random place of the BAR. */
static void
random_access(const struct guest *g, struct gen *gen)
{
	static const uint16_t regs[] = {
		T_REG(utrldbr), T_REG(utrldbr), T_REG(utrldbr), T_REG(utrldbr),
		T_REG(utrldbr), T_REG(utrldbr), T_REG(utmrldbr),
		T_REG(utmrldbr), T_REG(utrlba), T_REG(utrlbau),
		T_REG(utmrlba), T_REG(utmrlbau), T_REG(utrlrsr),
		T_REG(utmrlrsr), T_REG(utrlcnr), T_REG(is), T_REG(is),
		T_REG(ie), T_REG(hce), T_REG(utriacr), T_REG(utriacr),
		T_REG(utriacr), T_REG(uiccmd), T_REG(ucmdarg1),
		T_REG(ucmdarg2), T_REG(ucmdarg3), T_REG(ahit),
		T_REG(config), T_REG(cap), T_REG(ver), T_REG(hcs),
		T_REG(mcqconfig), T_REG(utrlclr), T_REG(utrlclr),
		T_REG(utmrlclr),
	};
	struct pci_devinst *pi = g->t->pi;
	uint64_t value;
	uint32_t off;
	size_t i;
	int size;

	if (one_in(gen, 16)) {
		off = one_in(gen, 2) ? rnd(gen, T_BAR_SIZE) :
		    rnd(gen, sizeof(struct ufshci_registers) + 8);
		size = 1 << rnd(gen, 4);
		value = (uint64_t)rnd32(gen) << 32 | rnd32(gen);
		for (i = 0; i < nitems(regs); i++)
			if (size == 4 && off == regs[i])
				return;
		pi->pi_d->pe_barwrite(pi, 0, off, size, value);
		value = pi->pi_d->pe_barread(pi, 0, off, size);
		ATF_REQUIRE(value == 0 || (size == 4 && off % 4 == 0 &&
		    off < sizeof(struct ufshci_registers)));
		return;
	}
	off = regs[rnd(gen, nitems(regs))];
	if (one_in(gen, 4))
		(void)t_rd(g->t, off);
	else if (off == T_REG(utrlrsr) || off == T_REG(utmrlrsr))
		write_run_stop(g, off, random_value(g, gen, off));
	else
		t_wr(g->t, off, random_value(g, gen, off));
}

ATF_TC(fuzz_registers);
ATF_TC_HEAD(fuzz_registers, tc)
{
	atf_tc_set_md_var(tc, "descr", "Random accesses to the registers");
	atf_tc_set_md_var(tc, "timeout", "1800");
}
ATF_TC_BODY(fuzz_registers, tc)
{
	struct guest guests[nitems(configs)], *g;
	struct gen gen;
	uint64_t step, steps;
	uint32_t hcs;
	size_t i;

	steps = run_start("fuzz_registers", 1000000);
	gen_init(&gen, 0, 0);
	guests_init(guests);
	/* One of them uses INTx. */
	guests[2].t->pi->pi_msix.enabled = 0;

	g = &guests[0];
	bring_up(g, &gen);
	make_ready(g, &gen);
	for (step = 0; step < steps; step++) {
		run_step(step);
		random_access(g, &gen);
		check_regs(g);
		if (step % 64 == 63) {
			(void)end_one(g, &gen);
			check_regs(g);
		}
		if (one_in(&gen, 256)) {
			if (timer_msecs() > 0 && one_in(&gen, 2))
				timer_fire();
			else
				timer_fire_late();
			check_regs(g);
		}
		hcs = t_rd(g->t, T_REG(hcs));
		if (UFSHCIV(UFSHCI_HCS_REG_DP, hcs) == 0 &&
		    UFSHCIV(UFSHCI_HCS_REG_UCRDY, hcs) != 0 &&
		    one_in(&gen, 16)) {
			start_link(g, &gen);
			check_regs(g);
		}
		/* After a bus error the lists need a reset. */
		if (one_in(&gen, 4096) || (one_in(&gen, 128) &&
		    UFSHCIV(UFSHCI_HCS_REG_UTRLRDY, hcs) == 0 &&
		    t_rd(g->t, T_REG(utrlrsr)) == 0)) {
			reset(g, &gen);
			/* Most accesses have no effect while HCE is 0. */
			for (i = rnd(&gen, 16); i > 0; i--)
				random_access(g, &gen);
			reset(g, &gen);
			g = &guests[rnd(&gen, nitems(guests))];
			g->errors = one_in(&gen, 2);
			g->no_flush = one_in(&gen, 2);
			bring_up(g, &gen);
			if (!one_in(&gen, 4))
				check_alive(g, &gen);
		}
	}
	reset(g, &gen);
	bring_up(g, &gen);
	check_alive(g, &gen);
	run_end();
}

/*
 * fuzz_requests
 */

/* As end_one(), while no other thread is in the model */
static bool
end_step(const struct guest *g, struct gen *gen)
{
	bool found;

	check_progress(g);
	found = end_one(g, gen);
	check_progress(g);
	return (found);
}

/* Sends requests with 1 to 8 wrong bits, and ends them. */
static void
send_invalid(struct guest *g, struct gen *gen)
{
	struct scribble sc = { .g = g, .gen = gen };
	uint32_t tm;
	int i, n, slot;

	g->valid = false;
	g->errors = one_in(gen, 2);
	g->no_flush = true;
	for (n = 1 + rnd(gen, 4); n > 0; n--) {
		slot = rnd(gen, T_SLOTS);
		sc.mask |= 1u << slot;
		put_request(g, gen, slot);
		if (one_in(gen, 8))
			move_to_edge(g, gen, slot);
		for (i = 1 + rnd(gen, 8); i > 0; i--)
			flip_bit(g, gen, slot);
	}
	tm = 0;
	if (one_in(gen, 4))
		for (i = 0; i < 2; i++)
			tm |= put_tm(g, gen, rnd(gen, T_TM_SLOTS));
	if (one_in(gen, 4))
		t_on_map(scribble, &sc);
	if (one_in(gen, 16))
		blk_fail(E2BIG);
	/* A format of a large disk would need too much stack. */
	blk_sync(!is_disk(g, 7) && one_in(gen, 16));

	t_ring(g->t, sc.mask);
	for (n = rnd(gen, 8); n > 0 && end_step(g, gen); n--)
		;
	t_wr(g->t, T_REG(utmrldbr), tm);
	if (one_in(gen, 8)) {
		T_STORE(&sent.aborts, true);
		t_wr(g->t, T_REG(utrlclr), rnd32(gen));
		t_wr(g->t, T_REG(utmrlclr), rnd32(gen));
	}
	if (one_in(gen, 2)) {
		while (end_step(g, gen))
			;
		check_idle(g);
		check_lists(g, sc.mask);
	}
	t_on_map(NULL, NULL);
	blk_fail(0);
	blk_sync(false);
}

/* The writes until now may stay without a flush. */
static void
clear_writes(void)
{
	int i;

	for (i = 0; i < UFS_MAX_LU; i++) {
		T_STORE(&disk_written[i], 0);
		T_STORE(&disk_good[i], 0);
	}
}

/* Prepares valid requests with random conditions. */
static void
start_valid(struct guest *g, struct gen *gen)
{
	int i;

	if (!one_in(gen, 4))
		make_ready(g, gen);
	g->valid = true;
	g->many_stops = one_in(gen, 4);
	g->errors = !g->many_stops && one_in(gen, 3);
	g->no_flush = !g->many_stops && one_in(gen, 2);
	g->bus_errors = false;
	clear_writes();
	for (i = 0; i < UFS_MAX_LU; i++)
		if (is_disk(g, i))
			T_STORE(&sent.lus[i].protect,
			    (g->dev->units[i].mode_saved.control.eca_and_aen &
			    SCP_SWP) != 0);
	if (one_in(gen, 4))
		t_wr(g->t, T_REG(utriacr), T_IAEN | T_IAPWEN | T_CTR |
		    T_IACTH(rnd(gen, 32)) | rnd(gen, 256));
	(void)t_irqs(g->t);
}

/* Puts a valid request into a slot that is free. */
static void
start_request(const struct guest *g, struct gen *gen, int slot)
{
	struct slot *s = &slots[slot];

	/* A number without ID_RUNG */
	T_STORE(&s->id, (T_LOAD(&s->id) & ~(uint64_t)0xffff) + ID_NEXT);
	s->clears_seen = T_LOAD(&s->clears_done);
	put_request(g, gen, slot);
	T_ADD(&nrequests, 1);
}

/* Rings the doorbell for valid requests. */
static void
ring_requests(const struct guest *g, uint32_t mask)
{
	struct slot *s;
	int slot;

	t_ring(g->t, mask);
	for (slot = 0; slot < T_SLOTS; slot++) {
		s = &slots[slot];
		if ((mask & 1u << slot) != 0)
			T_STORE(&s->id, T_LOAD(&s->id) | ID_RUNG |
			    (s->type == UFSHCI_UPIU_TRANSACTION_CODE_COMMAND ?
			    s->lun | s->iid << ID_IID_SHIFT : 0xff));
	}
}

/* Sends valid requests and checks their answers, or leaves some for a reset. */
static void
send_valid(struct guest *g, struct gen *gen)
{
	uint32_t mask;
	int n, slot;

	start_valid(g, gen);
	for (n = 1 + rnd(gen, 8); n > 0; n--) {
		mask = 0;
		do {
			slot = rnd(gen, T_SLOTS);
			if (slots[slot].busy)
				continue;
			start_request(g, gen, slot);
			mask |= 1u << slot;
		} while (one_in(gen, 2));
		ring_requests(g, mask);
		if (one_in(gen, 8))
			t_wr(g->t, T_REG(utmrldbr),
			    put_tm(g, gen, rnd(gen, T_TM_SLOTS)));
		if (one_in(gen, 4))
			(void)end_step(g, gen);
	}
	if (one_in(gen, 4))
		return;
	while (end_step(g, gen))
		;
	check_all(g);
}

ATF_TC(fuzz_requests);
ATF_TC_HEAD(fuzz_requests, tc)
{
	atf_tc_set_md_var(tc, "descr", "Requests with random errors in them");
	atf_tc_set_md_var(tc, "timeout", "1800");
}
ATF_TC_BODY(fuzz_requests, tc)
{
	struct guest guests[nitems(configs)], *g;
	struct gen gen;
	uint64_t step, steps;
	int slot;

	steps = run_start("fuzz_requests", 100000);
	gen_init(&gen, 0, 0);
	guests_init(guests);
	for (step = 0; step < steps; step++) {
		run_step(step);
		g = &guests[rnd(&gen, nitems(guests))];
		reset(g, &gen);
		bring_up(g, &gen);
		send_invalid(g, &gen);
		reset(g, &gen);
		for (slot = 0; slot < T_SLOTS; slot++)
			slots[slot].busy = false;
		if (one_in(&gen, 16)) {
			bring_up(g, &gen);
			check_alive(g, &gen);
		}
		if (one_in(&gen, 4)) {
			bring_up(g, &gen);
			send_valid(g, &gen);
			reset(g, &gen);
		}
	}
	run_end();
}

/*
 * threads
 */

#define	T_SUBMITTERS	4
#define	T_COMPLETERS	8
#define	T_ABORTERS	2	/* the first one also resets */
#define	T_THREADS	(T_SUBMITTERS + T_COMPLETERS + T_ABORTERS)
#define	T_OWN_SLOTS	(T_SLOTS / T_SUBMITTERS)
#define	T_OWN_TM_SLOTS	(T_TM_SLOTS / T_ABORTERS)

enum { RESET_NONE, RESET_HCE, RESET_UNIPRO, RESET_ENDPOINT, RESET_LISTS };

/* A round, in which all threads use the same guest */
static struct {
	struct guest	*g;
	uint32_t	utriacr;
	int		requests;	/* of each submitter */
	int		tms;		/* of each aborter, at most */
	int		depth;		/* block_if requests to keep pending */
	int		reset;		/* RESET_*, after the requests */
	bool		again;		/* send as many requests after it */
	bool		twice;		/* clear HCE in another thread too */
	bool		hold;		/* that thread waits for resetting */
	int		delay;		/* of the reset after that */
	uint8_t		fill;		/* what overwrites memory after it */
	atomic_int	submitters;	/* that send new requests */
	atomic_int	aborters;	/* that have not ended */
	atomic_int	nsent;
	atomic_bool	resetting;	/* a thread resets the device */
	atomic_bool	released;	/* the thread that waited goes on */
	/*
	 * These order the threads.  From freeze on, only the model writes guest
	 * memory, until the reset is over.
	 */
	atomic_int	waiting;	/* threads that are not ready */
	atomic_bool	freeze;
	atomic_int	frozen;		/* threads that have stopped */
	atomic_bool	thaw;
} round;

struct worker {
	pthread_t	thread;
	/*
	 * The second generator is for what depends on the time, so that a seed
	 * and a round always give the same requests.
	 */
	struct gen	gen;
	struct gen	time_gen;
	int		n;		/* of the threads that do the same */
};

/* Lets all threads of a round start together. */
static void
round_wait(void)
{

	atomic_fetch_sub(&round.waiting, 1);
	while (atomic_load(&round.waiting) > 0)
		sched_yield();
}

/* Makes the controller stop with a bus error when it gets this request. */
static void
break_request(const struct guest *g, int slot)
{
	struct ufshci_utp_xfer_req_desc *utrd = t_utrd(g->t, slot);

	utrd->utp_command_descriptor_base_address = T_MEM_SIZE;
}

/* What an interrupt handler does before it looks at UTRLDBR */
static void
handle_interrupt(const struct guest *g)
{

	t_wr(g->t, T_REG(is), T_IS_UTRCS);
	if (round.utriacr != 0)
		t_wr(g->t, T_REG(utriacr), T_IAEN | T_CTR);
}

/* Stops all threads that write guest memory. */
static void
wait_frozen(void)
{

	atomic_fetch_add(&round.frozen, 1);
	while (atomic_load(&round.frozen) < T_SUBMITTERS + T_ABORTERS)
		sched_yield();
}

/*
 * Waits until a reset is over.  If the guest does not go on after it, this
 * sends the requests in these slots again and again.
 */
static void
wait_for_reset(struct worker *w, uint32_t doorbell, uint32_t mask)
{
	const struct guest *g = round.g;
	struct gen *gen = &w->time_gen;

	while (!atomic_load(&round.freeze))
		sched_yield();
	wait_frozen();
	if (doorbell == T_REG(utmrldbr)) {
		while (round.hold && !T_LOAD(&round.resetting) &&
		    !atomic_load(&round.thaw))
			sched_yield();
		T_STORE(&round.released, true);
		if (round.twice)
			t_wr(g->t, T_REG(hce), 0);
	}
	while (!atomic_load(&round.thaw)) {
		if (!round.again)
			t_wr(g->t, doorbell, rnd32(gen) & mask);
		if (one_in(gen, 4))
			sched_yield();
	}
}

/*
 * Sends requests in the slots of this thread and checks the answers.  Returns
 * the slots that have a request.
 */
static uint32_t
submit(struct worker *w)
{
	struct guest *g = round.g;
	struct gen *gen = &w->time_gen;
	const int first = w->n * T_OWN_SLOTS;
	uint32_t dbr, mask, used;
	int idle, left, slot;

	left = round.requests;
	/* Aborted requests can hold all slots. */
	for (idle = 0; left > 0 && idle < 200; ) {
		if (atomic_load(&round.freeze))
			break;
		if (one_in(gen, 8))
			handle_interrupt(g);
		dbr = t_rd(g->t, T_REG(utrldbr));
		mask = 0;
		for (slot = first; slot < first + T_OWN_SLOTS; slot++) {
			if (slots[slot].busy) {
				if ((dbr & 1u << slot) != 0 || one_in(gen, 4))
					continue;
				end_request(g, slot);
				idle = 0;
			}
			if (left == 0 || !one_in(gen, 3))
				continue;
			start_request(g, &w->gen, slot);
			if (g->bus_errors && one_in(&w->gen, 64))
				break_request(g, slot);
			mask |= 1u << slot;
			left--;
		}
		if (mask != 0) {
			ring_requests(g, mask);
			T_ADD(&round.nsent, 1);
		} else {
			idle++;
			sched_yield();
		}
	}
	/* overwrite() has made the others invalid. */
	used = 0;
	for (slot = first; slot < first + T_OWN_SLOTS; slot++)
		if (slots[slot].busy)
			used |= 1u << slot;
	return (used);
}

static void *
submit_main(void *arg)
{
	struct worker *w = arg;
	uint32_t used;
	int i;

	round_wait();
	used = submit(w);
	T_ADD(&round.submitters, -1);
	if (round.reset == RESET_NONE)
		return (NULL);
	wait_for_reset(w, T_REG(utrldbr), used);
	if (round.again) {
		/* The reset has ended all requests. */
		for (i = 0; i < T_OWN_SLOTS; i++)
			slots[w->n * T_OWN_SLOTS + i].busy = false;
		(void)submit(w);
		T_ADD(&round.submitters, -1);
	}
	return (NULL);
}

/* Ends block_if requests. */
static void *
complete_main(void *arg)
{
	struct worker *w = arg;
	struct gen *gen = &w->time_gen;
	bool last;

	round_wait();
	for (;;) {
		last = T_LOAD(&round.submitters) == 0 &&
		    T_LOAD(&round.aborters) == 0;
		if (!last && blk_npending() <= round.depth &&
		    !one_in(gen, 16)) {
			sched_yield();
			continue;
		}
		if (one_in(gen, 64))
			timer_fire_late();
		if (!end_one(round.g, gen)) {
			if (last)
				return (NULL);
			sched_yield();
		}
	}
}

/* Waits for a bit of a register, or for the end of an HCE reset. */
static void
wait_for_bit(const struct guest *g, uint32_t off, uint32_t bit)
{

	while ((t_rd(g->t, off) & bit) == 0 && t_rd(g->t, T_REG(hce)) != 0)
		sched_yield();
}

/* Delays a reset of the device, so that others access registers during it. */
static void
hold_reset(void *arg __unused)
{
	int i;

	T_STORE(&round.resetting, true);
	for (i = 0; round.hold && !T_LOAD(&round.released) && i < 100000; i++)
		sched_yield();
	for (i = 0; i < round.delay; i++)
		sched_yield();
}

/* Stops a list, and starts it again as soon as that is possible. */
static void
stop_list(const struct guest *g, uint32_t rsr, uint32_t ready)
{

	t_wr(g->t, rsr, 0);
	wait_for_bit(g, T_REG(hcs), ready);
	if (round.again)
		t_wr(g->t, rsr, 1);
}

/* Lets the threads send more requests.  None is outstanding. */
static void
restart(const struct guest *g)
{
	int i;

	(void)t_irqs(g->t);
	T_STORE(&sent.irqs, 0);
	T_STORE(&sent.clear_irqs, 0);
	for (i = 0; round.reset != RESET_LISTS && i < UFS_MAX_LU; i++)
		T_ADD(&sent.lus[i].uas, 1);
	/* A reset can turn off the write cache without a flush. */
	clear_writes();
	T_STORE(&round.submitters, T_SUBMITTERS);
	T_STORE(&round.nsent, 0);
	atomic_store(&round.freeze, false);
}

/*
 * Resets the device with a UIC command and starts the link again.  Another
 * thread may clear HCE at any time, and then this ends early.
 */
static void
reset_link(const struct guest *g, uint8_t opcode)
{
	uint64_t seq;
	int i;

	t_wr(g->t, T_REG(uiccmd), opcode);
	wait_for_bit(g, T_REG(is), UFSHCIM(UFSHCI_IS_REG_UCCS));
	seq = blk_seq();
	for (i = 0; i < round.delay; i++)
		sched_yield();
	ATF_REQUIRE_EQ(0, UFSHCIV(UFSHCI_HCS_REG_DP,
	    t_rd(g->t, T_REG(hcs))));
	ATF_REQUIRE_EQ_MSG(seq, blk_seq(), "host I/O starts without a link");
	t_wr(g->t, T_REG(uiccmd), UFSHCI_DME_LINK_STARTUP);
}

/*
 * Resets the controller or the device, or stops the lists, during I/O.  Other
 * threads can still be in the model when it is over.
 */
static void
reset_running(const struct guest *g)
{

	atomic_store(&round.freeze, true);
	wait_frozen();
	switch (round.reset) {
	case RESET_HCE:
		t_wr(g->t, T_REG(hce), 0);
		while (t_rd(g->t, T_REG(hce)) != 0)
			sched_yield();
		if (round.again) {
			t_up(g->t);
			t_wr(g->t, T_REG(config), g->two_dw ? T_CONFIG_2DW : 0);
			t_wr(g->t, T_REG(utriacr), round.utriacr);
		}
		break;
	case RESET_UNIPRO:
	case RESET_ENDPOINT:
		reset_link(g, round.reset == RESET_UNIPRO ? UFSHCI_DME_RESET :
		    UFSHCI_DME_ENDPOINT_RESET);
		/* The lists accept requests again. */
		/* FALLTHROUGH */
	case RESET_LISTS:
		stop_list(g, T_REG(utrlrsr), UFSHCIM(UFSHCI_HCS_REG_UTRLRDY));
		stop_list(g, T_REG(utmrlrsr), UFSHCIM(UFSHCI_HCS_REG_UTMRLRDY));
		break;
	}
	if (round.again)
		restart(g);
	else
		memset(g->t->mem, round.fill, T_MEM_SIZE);
	atomic_store(&round.thaw, true);
}

/* Checks that nobody has written guest memory since the reset. */
static void
check_memory(const struct guest *g)
{
	const uint8_t *mem = g->t->mem;

	ATF_REQUIRE_MSG(mem[0] == round.fill &&
	    memcmp(mem, mem + 1, T_MEM_SIZE - 1) == 0,
	    "guest memory changed after a reset");
}

/* Checks how often the device was reset. */
static void
check_resets(void)
{
	const bool uic = round.reset == RESET_UNIPRO ||
	    round.reset == RESET_ENDPOINT;
	int max, min, n;

	min = round.reset == RESET_HCE || uic ||
	    (round.reset == RESET_LISTS && round.twice);
	max = min;
	/* HCE = 0 can come before, during, or after the other reset. */
	if (uic && round.twice)
		max++;
	n = t_resets();
	ATF_REQUIRE_MSG(n >= min && n <= max,
	    "the device was reset %d times and not %d to %d", n, min, max);
}

/* Clears a random slot, which can have a request or not. */
static void
clear_slot(const struct guest *g, struct gen *gen, int tm_slot)
{
	struct slot *s;
	int slot;

	if (one_in(gen, g->many_stops ? 1 : 4)) {
		slot = rnd(gen, T_SLOTS);
		s = &slots[slot];
		T_STORE(&sent.aborts, true);
		T_ADD(&s->clears, 1);
		t_wr(g->t, T_REG(utrlclr), ~(1u << slot));
		T_ADD(&s->clears_done, 1);
	}
	if (one_in(gen, 16) && tms[tm_slot].busy) {
		tms[tm_slot].cleared = true;
		t_wr(g->t, T_REG(utmrlclr), ~(1u << tm_slot));
	}
}

/*
 * Sends task management requests while others send commands.  Returns the slots
 * that were used.
 */
static uint32_t
send_tms(struct worker *w)
{
	const struct guest *g = round.g;
	struct gen *gen = &w->time_gen;
	const int first = w->n * T_OWN_TM_SLOTS;
	uint32_t bit, dbr, used;
	int left, next, slot;

	used = 0;
	next = 0;
	left = round.tms;
	while (left > 0 && T_LOAD(&round.submitters) > 0) {
		dbr = t_rd(g->t, T_REG(utmrldbr));
		for (slot = first; slot < first + T_OWN_TM_SLOTS; slot++)
			if (tms[slot].busy && (dbr & 1u << slot) == 0)
				check_tm_answer(g, slot);
		if (T_LOAD(&round.nsent) < next && !one_in(gen, 256)) {
			sched_yield();
			continue;
		}
		next += rnd(gen, 8);
		left--;
		slot = first + rnd(gen, T_OWN_TM_SLOTS);
		bit = put_tm(g, &w->gen, slot);
		t_wr(g->t, T_REG(utmrldbr), bit);
		used |= bit;
		clear_slot(g, gen, slot);
	}
	/* The last requests still run. */
	for (left = g->many_stops ? 8 : 0; left > 0; left--)
		clear_slot(g, gen, first);
	return (used);
}

/* Sends task management requests, and resets after them. */
static void *
abort_main(void *arg)
{
	struct worker *w = arg;
	uint32_t used;
	int i;

	round_wait();
	used = send_tms(w);
	if (round.reset != RESET_NONE) {
		if (w->n != 0)
			wait_for_reset(w, T_REG(utmrldbr), used);
		else
			reset_running(round.g);
	}
	if (round.again) {
		for (i = 0; i < T_OWN_TM_SLOTS; i++)
			tms[w->n * T_OWN_TM_SLOTS + i].busy = false;
		(void)send_tms(w);
	}
	T_ADD(&round.aborters, -1);
	return (NULL);
}

static void
start_round(struct guest *g, struct gen *gen)
{

	start_valid(g, gen);
	g->bus_errors = one_in(gen, 8);
	memset(&round, 0, sizeof(round));
	round.g = g;
	round.utriacr = t_rd(g->t, T_REG(utriacr));
	if (round.utriacr != 0)
		round.utriacr |= T_IAPWEN | T_CTR;
	round.requests = 1 + rnd(gen, g->many_stops ? 32 : 256);
	round.tms = one_in(gen, 4) ? 0 : rnd(gen, 32);
	round.depth = rnd(gen, 24);
	/* A bus error needs an HCE reset. */
	if (one_in(gen, 2))
		round.reset = RESET_NONE;
	else
		round.reset = g->bus_errors ? RESET_HCE : 1 + rnd(gen, 4);
	round.again = round.reset != RESET_NONE && one_in(gen, 3);
	round.twice = !round.again && one_in(gen, 4);
	round.hold = !round.again && one_in(gen, 2);
	round.delay = rnd(gen, 8);
	round.fill = rnd32(gen);
	T_STORE(&round.waiting, T_THREADS);
	T_STORE(&round.submitters, T_SUBMITTERS);
	T_STORE(&round.aborters, T_ABORTERS);
	lock_checks = one_in(gen, 2);
	t_check_hce(lock_checks);
	t_yield(one_in(gen, 2));
	if (round.reset != RESET_NONE)
		t_on_reset(hold_reset, NULL);
}

static void
run_round(struct guest *g, struct gen *gen, uint64_t step)
{
	struct worker workers[T_THREADS], *w;
	void *(*func)(void *);
	int i;

	start_round(g, gen);
	for (i = 0; i < T_THREADS; i++) {
		w = &workers[i];
		gen_init(&w->gen, step, 2 * i + 1);
		gen_init(&w->time_gen, step, 2 * i + 2);
		if (i < T_SUBMITTERS) {
			func = submit_main;
			w->n = i;
		} else if (i < T_SUBMITTERS + T_ABORTERS) {
			func = abort_main;
			w->n = i - T_SUBMITTERS;
		} else
			func = complete_main;
		ATF_REQUIRE_EQ(0, pthread_create(&w->thread, NULL, func, w));
	}
	for (i = 0; i < T_THREADS; i++)
		ATF_REQUIRE_EQ(0, pthread_join(workers[i].thread, NULL));
	lock_checks = true;
	t_check_hce(true);
	t_yield(false);
	t_on_reset(NULL, NULL);

	/* The last completions can have started new block_if requests. */
	while (end_one(g, gen))
		;
	if (round.reset == RESET_NONE || round.again)
		check_all(g);
	else {
		check_memory(g);
		check_idle(g);
	}
	check_resets();
}

ATF_TC(threads);
ATF_TC_HEAD(threads, tc)
{
	atf_tc_set_md_var(tc, "descr",
	    "Commands, completions, and aborts in many threads");
	atf_tc_set_md_var(tc, "timeout", "1800");
}
ATF_TC_BODY(threads, tc)
{
	struct guest guests[nitems(configs)], *g;
	struct timespec now, start;
	struct gen gen;
	uint64_t seconds, step, steps;
	size_t i;
	int slot;

	/* A slow machine or a sanitizer may not get through all rounds. */
	seconds = run_limit("UFSHCI_FUZZ_SECONDS",
	    getenv("UFSHCI_FUZZ_STEPS") != NULL ? UINT64_MAX : 10);
	steps = run_start("threads",
	    getenv("UFSHCI_FUZZ_SECONDS") != NULL ? UINT64_MAX : 600);
	guests_init(guests);
	ATF_REQUIRE_EQ(0, clock_gettime(CLOCK_MONOTONIC, &start));
	for (step = 0; step < steps; step++) {
		ATF_REQUIRE_EQ(0, clock_gettime(CLOCK_MONOTONIC, &now));
		timespecsub(&now, &start, &now);
		if (step > 0 && (uint64_t)now.tv_sec >= seconds)
			break;
		run_step(step);
		gen_init(&gen, step, 0);
		g = &guests[rnd(&gen, nitems(guests))];
		reset(g, &gen);
		bring_up(g, &gen);
		for (slot = 0; slot < T_SLOTS; slot++)
			slots[slot].busy = false;
		if (one_in(&gen, 16))
			check_alive(g, &gen);
		run_round(g, &gen, step);
		reset(g, &gen);
	}
	printf("%ju rounds, %ju requests, %ju requests to block_if\n",
	    (uintmax_t)step, (uintmax_t)T_LOAD(&nrequests),
	    (uintmax_t)blk_seq());
	for (i = 0; i < nitems(guests); i++) {
		bring_up(&guests[i], &gen);
		check_alive(&guests[i], &gen);
	}
	run_end();
}

ATF_TP_ADD_TCS(tp)
{

	ATF_TP_ADD_TC(tp, fuzz_registers);
	ATF_TP_ADD_TC(tp, fuzz_requests);
	ATF_TP_ADD_TC(tp, threads);

	return (atf_no_error());
}
