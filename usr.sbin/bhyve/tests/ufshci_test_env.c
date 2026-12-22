/*-
 * Copyright (c) 2026 Samsung Electronics Co., Ltd.
 * Written by Jaeyoon Choi
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * Test environment for the ufshci device model.  It fakes what pci_emul.c,
 * block_if.c, mevent.c and libvmmapi provide to the model, and drives the
 * model the way a guest driver does.
 */

#include <sys/param.h>
#include <sys/endian.h>
#include <sys/linker_set.h>
#include <sys/mman.h>

#include <atf-c.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vmmapi.h>

#include "config.h"
#include "config_schema.h"
#include "debug.h"
#include "mevent.h"
#include "ufshci_test_env.h"

SET_DECLARE(pci_devemu_set, struct pci_devemu);

#define	T_UTRL		0x1000
#define	T_UTMRL		0x2000
#define	T_UCD		0x10000		/* one command descriptor per slot */
#define	T_UCD_SIZE	0x10000
#define	T_RESP_OFF	UFSHCI_UTP_XFER_REQ_SIZE
#define	T_PRDT_OFF	(T_RESP_OFF + UFSHCI_UTP_XFER_RESP_SIZE)
#define	T_MAX_PRDT	\
	((T_UCD_SIZE - T_PRDT_OFF) / sizeof(struct ufshci_prdt_entry))

#define	T_UIC_NO_RESULT	0xff

#define	T_MAX_OWNED	128	/* by the device layer */
#define	T_MAX_BLK	256
#define	T_BLK_LIMIT	(BLOCKIF_RING_MAX + 8)	/* BLOCKIF_MAXREQ */
#define	T_MAX_DISKS	8
#define	T_MAX_TIMERS	16

struct blockif_ctxt {
	const struct t_disk *disk;
	bool		ro;
	int		bootindex;
	int		lun;
	int		nreqs;	/* a request counts until its callback ends */
};

static struct t_disk default_disk = {
	.size = 64 * 1024 * 1024,
	.sectsz = 512,
	.candelete = true,
};

struct mevent {
	void		(*func)(int, enum ev_type, void *);
	void		*param;
	/* A test can let the timer expire on any thread. */
	atomic_int	msecs;
	atomic_bool	used;
	atomic_bool	enabled;
};

/* State shared by all devices of one test. */
static struct {
	int		next_slot;
	struct t_disk	*disks[T_MAX_DISKS];
	int		ndisks;
	pthread_mutex_t	blk_mtx;	/* protects the requests */
	struct t_blk	blk[T_MAX_BLK];
	int		nblk;
	int		blk_count;
	uint64_t	blk_seq;
	int		blk_error;
	bool		blk_sync;
	struct mevent	timers[T_MAX_TIMERS];
	const struct tctx *timer_owner;	/* see timer_select() */
	int		timer_starts;
	bool		timer_fail;
	bool		hold;
	void		(*hold_func)(void *);
	void		*hold_arg;
	struct ufs_task	*held[T_SLOTS];
	int		nheld;
	/* These two are used on every thread that ends a task. */
	_Atomic(struct ufs_dev *) dev;
	_Atomic(void (*)(void *)) map_func;
	void		*map_arg;
	_Atomic(void (*)(void *)) done_func;
	void		*done_arg;
	_Atomic(void (*)(void *)) cancel_func;
	void		*cancel_arg;
	_Atomic(void (*)(void *)) reset_func;
	void		*reset_arg;
	atomic_int	resets;
	/*
	 * The requests that the device layer has.  An entry with a device is
	 * in use.  No lock protects this, because a lock would hide races of
	 * the model from the thread sanitizer.
	 */
	struct {
		_Atomic(const struct ufs_dev *)	dev;
		_Atomic(const void *)		req;
	} owned[T_MAX_OWNED];
	atomic_bool	unchecked;	/* see t_check_hce() */
	atomic_bool	yield;		/* see t_yield() */
} env = {
	.next_slot = 4,
	.blk_mtx = PTHREAD_MUTEX_INITIALIZER,
};

int raw_stdio;

void	__real_atf_tc_fail_requirement(const char *, size_t, const char *, ...);
void	__wrap_atf_tc_fail_requirement(const char *, size_t, const char *, ...)
	    __printflike(3, 4);
int	__real_pthread_mutex_lock(pthread_mutex_t *);
int	__wrap_pthread_mutex_lock(pthread_mutex_t *);
int	__real_pthread_mutex_unlock(pthread_mutex_t *);
int	__wrap_pthread_mutex_unlock(pthread_mutex_t *);

static _Thread_local int nlocks;	/* mutexes that this thread holds */
static _Thread_local uint32_t yield_rng;
static _Thread_local bool was_reset;	/* by this thread, and it still runs */

/*
 * Each failure empties the result file and ends the process.  Only the first
 * thread that fails may do that, or its reason can get lost.
 */
void
__wrap_atf_tc_fail_requirement(const char *file, size_t line, const char *fmt,
    ...)
{
	static atomic_flag failed = ATOMIC_FLAG_INIT;
	char reason[1024];
	va_list ap;

	while (atomic_flag_test_and_set(&failed))
		pause();
	va_start(ap, fmt);
	vsnprintf(reason, sizeof(reason), fmt, ap);
	va_end(ap);
	__real_atf_tc_fail_requirement(file, line, "%s", reason);
}

/* The model ignores these errors, and a default mutex reports them. */
int
__wrap_pthread_mutex_lock(pthread_mutex_t *mtx)
{
	int error;

	error = __real_pthread_mutex_lock(mtx);
	ATF_REQUIRE_EQ_MSG(0, error, "lock: %s", strerror(error));
	nlocks++;
	return (error);
}

int
__wrap_pthread_mutex_unlock(pthread_mutex_t *mtx)
{
	int error;

	error = __real_pthread_mutex_unlock(mtx);
	ATF_REQUIRE_EQ_MSG(0, error, "unlock: %s", strerror(error));
	nlocks--;
	if (atomic_load_explicit(&env.yield, memory_order_relaxed)) {
		yield_rng = yield_rng * 1103515245 + 12345;
		if (was_reset)
			usleep((yield_rng >> 16) % 1024);
		else if ((yield_rng >> 16) % 8 == 0)
			sched_yield();
	}
	was_reset = false;
	return (error);
}

/*
 * The model must not hold any lock when it maps guest memory, when one of its
 * layers calls block_if or another layer, and when it returns.
 */
static void
check_unlocked(void)
{

	ATF_REQUIRE_EQ_MSG(0, nlocks, "the model holds %d locks", nlocks);
}

/*
 * Runs a function that a test has set.  Without one this must not order the
 * threads, because that would hide races from the thread sanitizer.
 */
static void
call_once(_Atomic(void (*)(void *)) *funcp, void **argp)
{
	void (*func)(void *);

	if (atomic_load_explicit(funcp, memory_order_relaxed) == NULL)
		return;
	func = atomic_exchange(funcp, NULL);
	if (func != NULL)
		func(*argp);
}

/*
 * A reset is complete when HCE reads 0.  From then on the model must not use
 * guest memory.  Called where it is about to do so, or has just done it.
 */
static void
check_enabled(struct tctx *t)
{

	if (atomic_load_explicit(&env.unchecked, memory_order_relaxed))
		return;
	ATF_REQUIRE_MSG(t->pi->pi_d->pe_barread(t->pi, 0, T_REG(hce), 4) != 0,
	    "the model uses guest memory after a reset");
}

static struct tctx *
sc_tctx(struct pci_ufshci_softc *sc)
{

	return ((struct tctx *)ufshci_devinst(sc)->pi_vmctx);
}

/* The device that a request to block_if comes from */
static struct tctx *
blk_tctx(const struct blockif_req *breq)
{

	return (sc_tctx(((const struct ufs_task *)breq->br_param)->dev->sc));
}

/* Checks that no request of the device is left. */
static void
check_idle(struct tctx *t)
{
	const struct ufs_dev *dev;
	int i;

	pthread_mutex_lock(&env.blk_mtx);
	for (i = 0; i < env.nblk; i++)
		ATF_REQUIRE_MSG(blk_tctx(env.blk[i].breq) != t,
		    "block_if has a request after a reset");
	pthread_mutex_unlock(&env.blk_mtx);
	for (i = 0; i < T_MAX_OWNED; i++) {
		dev = atomic_load_explicit(&env.owned[i].dev,
		    memory_order_relaxed);
		ATF_REQUIRE_MSG(dev == NULL || sc_tctx(dev->sc) != t,
		    "the device layer has a request after a reset");
	}
}

/* libvmmapi */

static uint64_t
t_ucd(int slot)
{

	return (T_UCD + (uint64_t)slot * T_UCD_SIZE);
}

/* Turns *gpa into an offset and returns the range of memory that it is in. */
static uint8_t *
t_range(struct tctx *t, uint64_t *gpa)
{

	if (*gpa < T_HIGH)
		return (t->mem);
	*gpa -= T_HIGH;
	return (t->high);
}

void *
vm_map_gpa(struct vmctx *ctx, vm_paddr_t gaddr, size_t len)
{
	uint8_t *mem;
	struct tctx *t = (struct tctx *)ctx;
	int slot;

	check_unlocked();
	call_once(&env.map_func, &env.map_arg);
	check_enabled(t);

	mem = t_range(t, &gaddr);
	if (gaddr > T_MEM_SIZE || len > T_MEM_SIZE - gaddr)
		return (NULL);

	for (slot = 0; slot < T_SLOTS; slot++) {
		if (gaddr == t_ucd(slot) && atomic_load_explicit(
		    &t->order[slot], memory_order_relaxed) == 0)
			atomic_store_explicit(&t->order[slot],
			    atomic_fetch_add_explicit(&t->norder, 1,
			    memory_order_relaxed) + 1, memory_order_relaxed);
	}

	return (mem + gaddr);
}

void
t_on_map(void (*func)(void *), void *arg)
{

	env.map_arg = arg;
	env.map_func = func;
}

/* pci_emul.c */

void
pci_emul_alloc_bar(struct pci_devinst *pi, int idx, enum pcibar_type type,
    uint64_t size)
{

	pi->pi_bar[idx].type = type;
	pi->pi_bar[idx].size = size;
}

int
pci_emul_add_msicap(struct pci_devinst *pi, int msgnum)
{

	pi->pi_msi.maxmsgnum = msgnum;
	return (0);
}

int
pci_emul_add_msixcap(struct pci_devinst *pi, int msgnum, int barnum)
{

	pi->pi_msix.table_bar = barnum;
	pi->pi_msix.pba_bar = barnum;
	pi->pi_msix.table_count = msgnum;
	pi->pi_msix.table = calloc(msgnum, MSIX_TABLE_ENTRY_SIZE);
	if (pi->pi_msix.table == NULL)
		return (-1);
	pci_emul_alloc_bar(pi, barnum, PCIBAR_MEM32, 8192);
	return (0);
}

int
pci_msix_table_bar(struct pci_devinst *pi)
{

	return (pi->pi_msix.table != NULL ? pi->pi_msix.table_bar : -1);
}

int
pci_msix_pba_bar(struct pci_devinst *pi)
{

	return (pi->pi_msix.table != NULL ? pi->pi_msix.pba_bar : -1);
}

int
pci_emul_msix_twrite(struct pci_devinst *pi __unused, uint64_t offset __unused,
    int size __unused, uint64_t value __unused)
{

	ATF_REQUIRE_MSG(false, "the MSI-X table is not emulated");
	return (-1);
}

uint64_t
pci_emul_msix_tread(struct pci_devinst *pi __unused, uint64_t offset __unused,
    int size __unused)
{

	ATF_REQUIRE_MSG(false, "the MSI-X table is not emulated");
	return (0);
}

int
pci_msi_enabled(struct pci_devinst *pi)
{

	return (pi->pi_msi.enabled);
}

int
pci_msi_maxmsgnum(struct pci_devinst *pi)
{

	return (pi->pi_msi.enabled ? pi->pi_msi.maxmsgnum : 0);
}

int
pci_msix_enabled(struct pci_devinst *pi)
{

	return (pi->pi_msix.enabled && !pi->pi_msi.enabled);
}

void
pci_generate_msi(struct pci_devinst *pi, int index)
{
	struct tctx *t = (struct tctx *)pi->pi_vmctx;

	if (pci_msi_enabled(pi) && index < pci_msi_maxmsgnum(pi))
		atomic_fetch_add_explicit(&t->nirqs, 1, memory_order_relaxed);
}

void
pci_generate_msix(struct pci_devinst *pi, int index)
{
	struct tctx *t = (struct tctx *)pi->pi_vmctx;

	if (pci_msix_enabled(pi) && index < pi->pi_msix.table_count)
		atomic_fetch_add_explicit(&t->nirqs, 1, memory_order_relaxed);
}

void
pci_lintr_request(struct pci_devinst *pi)
{

	pi->pi_lintr.pin = 1;
	pci_set_cfgdata8(pi, PCIR_INTPIN, 1);
}

void
pci_lintr_assert(struct pci_devinst *pi)
{
	struct tctx *t = (struct tctx *)pi->pi_vmctx;

	ATF_REQUIRE(pi->pi_lintr.pin > 0);
	t->lintr = true;
}

void
pci_lintr_deassert(struct pci_devinst *pi)
{
	struct tctx *t = (struct tctx *)pi->pi_vmctx;

	ATF_REQUIRE(pi->pi_lintr.pin > 0);
	t->lintr = false;
}

uint32_t
pci_config_read_reg(const struct pci_conf *host_conf __unused, nvlist_t *nvl,
    uint32_t reg, uint8_t size __unused, uint32_t def)
{
	const nvlist_t *regs;
	const char *value;

	ATF_REQUIRE(reg == PCIR_VENDOR || reg == PCIR_DEVICE);
	regs = find_relative_config_node(nvl, "pcireg");
	if (regs == NULL)
		return (def);
	value = get_config_value_node(regs,
	    reg == PCIR_VENDOR ? "vendor" : "device");
	return (value != NULL ? strtol(value, NULL, 16) : def);
}

/* A copy of the function in pci_emul.c.  Keep the two the same. */
int
pci_parse_legacy_config(nvlist_t *nvl, const char *opt)
{
	char *config, *name, *tofree, *value;

	if (opt == NULL)
		return (0);

	config = tofree = strdup(opt);
	ATF_REQUIRE(tofree != NULL);
	while ((name = strsep(&config, ",")) != NULL) {
		value = strchr(name, '=');
		if (value != NULL) {
			*value++ = '\0';
			set_config_value_node(nvl, name, value);
		} else
			set_config_bool_node(nvl, name, true);
	}
	free(tofree);
	return (0);
}

/* block_if.c */

const struct config_option_set blockif_config_option_set;

void
t_disk(struct t_disk *disk)
{

	ATF_REQUIRE(env.ndisks < T_MAX_DISKS);
	disk->bootindex = -1;
	env.disks[env.ndisks++] = disk;
}

/* A copy of the function in block_if.c.  Keep the two the same. */
int
blockif_legacy_config(nvlist_t *nvl, const char *opts)
{
	const char *cp;
	char *path;

	if (opts == NULL)
		return (0);

	cp = strchr(opts, ',');
	if (cp == NULL) {
		set_config_value_node(nvl, "path", opts);
		return (0);
	}
	path = strndup(opts, cp - opts);
	ATF_REQUIRE(path != NULL);
	set_config_value_node(nvl, "path", path);
	free(path);
	return (pci_parse_legacy_config(nvl, cp + 1));
}

struct blockif_ctxt *
blockif_open(nvlist_t *nvl, const char *ident)
{
	struct blockif_ctxt *bc;
	struct t_disk *disk;
	const char *path, *value;
	int i;

	path = get_config_value_node(nvl, "path");
	if (path == NULL)
		return (NULL);
	disk = &default_disk;
	for (i = 0; i < env.ndisks; i++) {
		if (strcmp(path, env.disks[i]->path) == 0)
			disk = env.disks[i];
	}
	if (disk->size == 0)
		return (NULL);
	bc = calloc(1, sizeof(*bc));
	ATF_REQUIRE(bc != NULL);
	bc->disk = disk;
	bc->ro = disk->ro || get_config_bool_node_default(nvl, "ro", false);
	value = get_config_value_node(nvl, "bootindex");
	bc->bootindex = value != NULL ? atoi(value) : -1;
	ATF_REQUIRE(strrchr(ident, ':') != NULL);
	bc->lun = atoi(strrchr(ident, ':') + 1);
	strlcpy(disk->ident, ident, sizeof(disk->ident));
	return (bc);
}

int
blockif_add_boot_device(struct pci_devinst *pi, struct blockif_ctxt *bc)
{
	int i;

	ATF_REQUIRE(pi->pi_d != NULL);
	for (i = 0; i < env.ndisks; i++) {
		if (env.disks[i] == bc->disk)
			env.disks[i]->bootindex = bc->bootindex;
	}
	return (0);
}

off_t
blockif_size(struct blockif_ctxt *bc)
{

	return (bc->disk->size);
}

int
blockif_sectsz(struct blockif_ctxt *bc)
{

	return (bc->disk->sectsz);
}

void
blockif_psectsz(struct blockif_ctxt *bc, int *size, int *off)
{

	*size = bc->disk->sectsz;
	*off = 0;
}

int
blockif_is_ro(struct blockif_ctxt *bc)
{

	return (bc->ro);
}

int
blockif_candelete(struct blockif_ctxt *bc)
{

	return (bc->disk->candelete);
}

/*
 * False while the controller runs in this thread and has not called the device
 * layer.  It ends some requests itself then, which are not in env.owned.
 */
static _Thread_local bool in_device = true;

/* Checks what block_if.c or the file behind it requires from a request. */
static void
blk_check(const struct blockif_ctxt *bc, const struct blockif_req *breq,
    enum blk_op op)
{
	const struct iovec *iov = breq->br_iov;
	size_t len;
	int i;

	check_unlocked();
	ATF_REQUIRE(breq->br_callback != NULL);
	ATF_REQUIRE(op == BLK_READ || !bc->ro);
	if (op == BLK_FLUSH) {
		ATF_REQUIRE_EQ(0, breq->br_resid);
		return;
	}
	ATF_REQUIRE(op != BLK_DELETE || bc->disk->candelete);
	ATF_REQUIRE(breq->br_iovcnt > 0 && breq->br_iovcnt <= BLOCKIF_IOV_MAX);
	len = 0;
	for (i = 0; i < breq->br_iovcnt; i++) {
		ATF_REQUIRE(iov[i].iov_len > 0);
		ATF_REQUIRE(iov[i].iov_base != NULL || op == BLK_DELETE);
		len += iov[i].iov_len;
	}
	ATF_REQUIRE_EQ(len, (size_t)breq->br_resid);
	ATF_REQUIRE_EQ(0, len % bc->disk->sectsz);
	ATF_REQUIRE(breq->br_offset >= 0);
	ATF_REQUIRE_EQ(0, breq->br_offset % bc->disk->sectsz);
	ATF_REQUIRE(breq->br_offset + (off_t)len <= bc->disk->size);
}

static int
blk_queue(struct blockif_ctxt *bc, struct blockif_req *breq, enum blk_op op)
{
	int error, i;

	blk_check(bc, breq, op);
	check_enabled(blk_tctx(breq));

	pthread_mutex_lock(&env.blk_mtx);
	for (i = 0; i < env.nblk; i++)
		ATF_REQUIRE_MSG(env.blk[i].breq != breq,
		    "block_if already has this request");
	error = env.blk_error;
	env.blk_error = 0;
	if (error == 0 && bc->nreqs == T_BLK_LIMIT)
		error = E2BIG;
	if (error != 0) {
		pthread_mutex_unlock(&env.blk_mtx);
		return (error);
	}
	bc->nreqs++;
	env.blk_count++;
	env.blk_seq++;
	if (env.blk_sync) {
		pthread_mutex_unlock(&env.blk_mtx);
		breq->br_resid = 0;
		breq->br_callback(breq, 0);
		pthread_mutex_lock(&env.blk_mtx);
		bc->nreqs--;
	} else {
		ATF_REQUIRE(env.nblk < T_MAX_BLK);
		env.blk[env.nblk++] = (struct t_blk){ bc, breq, op, bc->lun,
		    env.blk_seq };
	}
	pthread_mutex_unlock(&env.blk_mtx);
	return (0);
}

int
blockif_read(struct blockif_ctxt *bc, struct blockif_req *breq)
{

	return (blk_queue(bc, breq, BLK_READ));
}

int
blockif_write(struct blockif_ctxt *bc, struct blockif_req *breq)
{

	return (blk_queue(bc, breq, BLK_WRITE));
}

int
blockif_flush(struct blockif_ctxt *bc, struct blockif_req *breq)
{

	return (blk_queue(bc, breq, BLK_FLUSH));
}

int
blockif_delete(struct blockif_ctxt *bc, struct blockif_req *breq)
{

	return (blk_queue(bc, breq, BLK_DELETE));
}

int
blockif_close(struct blockif_ctxt *bc)
{

	free(bc);
	return (0);
}

int
blk_npending(void)
{
	int n;

	pthread_mutex_lock(&env.blk_mtx);
	n = env.nblk;
	pthread_mutex_unlock(&env.blk_mtx);
	return (n);
}

int
blk_count(void)
{
	int n;

	pthread_mutex_lock(&env.blk_mtx);
	n = env.blk_count;
	env.blk_count = 0;
	pthread_mutex_unlock(&env.blk_mtx);
	return (n);
}

static struct t_blk
blk_get(int i)
{
	struct t_blk blk;

	pthread_mutex_lock(&env.blk_mtx);
	ATF_REQUIRE_MSG(i >= 0 && i < env.nblk, "block_if has no request %d",
	    i);
	blk = env.blk[i];
	pthread_mutex_unlock(&env.blk_mtx);
	return (blk);
}

struct blockif_req *
blk_req(int i)
{

	return (blk_get(i).breq);
}

enum blk_op
blk_op(int i)
{

	return (blk_get(i).op);
}

int
blk_lun(int i)
{

	return (blk_get(i).bc->lun);
}

uint64_t
blk_seq(void)
{
	uint64_t seq;

	pthread_mutex_lock(&env.blk_mtx);
	seq = env.blk_seq;
	pthread_mutex_unlock(&env.blk_mtx);
	return (seq);
}

bool
blk_take(uint32_t i, struct t_blk *blk)
{
	bool found;

	pthread_mutex_lock(&env.blk_mtx);
	found = env.nblk > 0;
	if (found) {
		i %= env.nblk;
		*blk = env.blk[i];
		env.nblk--;
		memmove(&env.blk[i], &env.blk[i + 1],
		    (env.nblk - i) * sizeof(env.blk[0]));
	}
	pthread_mutex_unlock(&env.blk_mtx);
	return (found);
}

void
blk_end(const struct t_blk *blk, int err, ssize_t resid)
{
	bool saved = in_device;

	in_device = true;
	blk->breq->br_resid = resid;
	blk->breq->br_callback(blk->breq, err);
	in_device = saved;
	check_unlocked();

	/* As block_if.c, which frees its slot after the callback. */
	pthread_mutex_lock(&env.blk_mtx);
	blk->bc->nreqs--;
	pthread_mutex_unlock(&env.blk_mtx);
}

void
blk_done(int i, int err, ssize_t resid)
{
	struct t_blk blk;

	(void)blk_get(i);	/* checks i */
	ATF_REQUIRE(blk_take(i, &blk));
	blk_end(&blk, err, resid);
}

void
blk_fail(int err)
{

	pthread_mutex_lock(&env.blk_mtx);
	env.blk_error = err;
	pthread_mutex_unlock(&env.blk_mtx);
}

void
blk_sync(bool sync)
{

	pthread_mutex_lock(&env.blk_mtx);
	env.blk_sync = sync;
	pthread_mutex_unlock(&env.blk_mtx);
}

/* mevent.c, timers only */

/* kqueue(2) runs a timer of 0 ms every 1 ms and refuses a negative time. */
static int
timer_validate(int msecs)
{

	ATF_REQUIRE_MSG(msecs >= 0, "a timer of %d ms", msecs);
	return (MAX(msecs, 1));
}

static struct mevent *
timer_add(int msecs, enum ev_type type,
    void (*func)(int, enum ev_type, void *), void *param, bool enabled)
{
	struct mevent *evp;
	int i;

	ATF_REQUIRE(type == EVF_TIMER);
	if (env.timer_fail || msecs < 0 || func == NULL)
		return (NULL);
	for (i = 0; i < T_MAX_TIMERS; i++) {
		evp = &env.timers[i];
		if (evp->used)
			continue;
		evp->func = func;
		evp->param = param;
		evp->msecs = timer_validate(msecs);
		evp->used = true;
		evp->enabled = enabled;
		if (enabled)
			env.timer_starts++;
		return (evp);
	}
	ATF_REQUIRE_MSG(false, "out of fake timers");
	return (NULL);
}

struct mevent *
mevent_add(int msecs, enum ev_type type,
    void (*func)(int, enum ev_type, void *), void *param)
{

	return (timer_add(msecs, type, func, param, true));
}

struct mevent *
mevent_add_disabled(int msecs, enum ev_type type,
    void (*func)(int, enum ev_type, void *), void *param)
{

	return (timer_add(msecs, type, func, param, false));
}

int
mevent_timer_update(struct mevent *evp, int msecs)
{

	ATF_REQUIRE(evp->used);
	evp->msecs = timer_validate(msecs);
	if (evp->enabled)
		env.timer_starts++;
	return (0);
}

int
mevent_enable(struct mevent *evp)
{

	ATF_REQUIRE(evp->used);
	if (!evp->enabled)
		env.timer_starts++;
	evp->enabled = true;
	return (0);
}

int
mevent_disable(struct mevent *evp)
{

	ATF_REQUIRE(evp->used);
	evp->enabled = false;
	return (0);
}

int
mevent_delete(struct mevent *evp)
{

	ATF_REQUIRE(evp->used);
	evp->used = false;
	return (0);
}

void
timer_select(const struct tctx *t)
{

	env.timer_owner = t;
}

/* Returns the first timer, or the first one that runs. */
static struct mevent *
timer_find(bool armed)
{
	struct mevent *evp;
	int i;

	for (i = 0; i < T_MAX_TIMERS; i++) {
		evp = &env.timers[i];
		if (evp->used && (evp->enabled || !armed) &&
		    (env.timer_owner == NULL ||
		    env.timer_owner == sc_tctx(evp->param)))
			return (evp);
	}
	return (NULL);
}

/* The callback gets the time in place of a descriptor, as in mevent.c. */
void
timer_fire(void)
{
	struct mevent *evp;

	evp = timer_find(true);
	ATF_REQUIRE_MSG(evp != NULL, "no timer is armed");
	evp->func(evp->msecs, EVF_TIMER, evp->param);
}

void
timer_fire_late(void)
{
	struct mevent *evp;

	evp = timer_find(false);
	ATF_REQUIRE_MSG(evp != NULL, "there is no timer");
	evp->func(evp->msecs, EVF_TIMER, evp->param);
}

int
timer_msecs(void)
{
	struct mevent *evp;

	evp = timer_find(true);
	return (evp != NULL ? evp->msecs : 0);
}

int
timer_period(void)
{
	struct mevent *evp;

	evp = timer_find(false);
	ATF_REQUIRE_MSG(evp != NULL, "there is no timer");
	return (evp->msecs);
}

int
timer_count(void)
{
	int i, n;

	n = 0;
	for (i = 0; i < T_MAX_TIMERS; i++)
		n += env.timers[i].used;
	return (n);
}

int
timer_starts(void)
{
	int n;

	n = env.timer_starts;
	env.timer_starts = 0;
	return (n);
}

void
timer_fail(void)
{

	env.timer_fail = true;
}

/*
 * The calls between the controller and the device layer, by means of the
 * linker's --wrap.  Every request that the device layer gets has to end once.
 */

void	__real_ufs_dev_submit(struct ufs_dev *, struct ufs_task *);
void	__wrap_ufs_dev_submit(struct ufs_dev *, struct ufs_task *);
void	__real_ufs_dev_task_mgmt(struct ufs_dev *, struct ufs_tm *);
void	__wrap_ufs_dev_task_mgmt(struct ufs_dev *, struct ufs_tm *);
void	__real_ufs_dev_cancel(struct ufs_dev *);
void	__wrap_ufs_dev_cancel(struct ufs_dev *);
void	__real_ufs_dev_reset(struct ufs_dev *, enum ufs_reset);
void	__wrap_ufs_dev_reset(struct ufs_dev *, enum ufs_reset);
void	__real_ufshci_task_done(struct pci_ufshci_softc *, struct ufs_task *);
void	__wrap_ufshci_task_done(struct pci_ufshci_softc *, struct ufs_task *);
void	__real_ufshci_tm_done(struct pci_ufshci_softc *, struct ufs_tm *);
void	__wrap_ufshci_tm_done(struct pci_ufshci_softc *, struct ufs_tm *);

/* The device layer gets a request. */
static void
add_owned(const struct ufs_dev *dev, const void *req)
{
	const struct ufs_dev *none;
	int i;

	for (i = 0; i < T_MAX_OWNED; i++)
		ATF_REQUIRE_MSG(atomic_load_explicit(&env.owned[i].req,
		    memory_order_relaxed) != req,
		    "a request was submitted twice");
	for (i = 0; i < T_MAX_OWNED; i++) {
		none = NULL;
		if (atomic_compare_exchange_strong_explicit(&env.owned[i].dev,
		    &none, dev, memory_order_relaxed, memory_order_relaxed)) {
			atomic_store_explicit(&env.owned[i].req, req,
			    memory_order_relaxed);
			return;
		}
	}
	ATF_REQUIRE_MSG(false, "too many requests");
}

/* The device layer ends a request. */
static void
remove_owned(const void *req)
{
	const void *old;
	int i;

	for (i = 0; i < T_MAX_OWNED; i++) {
		old = req;
		if (atomic_compare_exchange_strong_explicit(&env.owned[i].req,
		    &old, NULL, memory_order_relaxed, memory_order_relaxed)) {
			atomic_store_explicit(&env.owned[i].dev, NULL,
			    memory_order_relaxed);
			return;
		}
	}
	ATF_REQUIRE_MSG(false,
	    "a request ended that the device layer does not have");
}

int
t_nowned(void)
{
	int i, n;

	n = 0;
	for (i = 0; i < T_MAX_OWNED; i++)
		n += env.owned[i].dev != NULL;
	return (n);
}

void
__wrap_ufs_dev_submit(struct ufs_dev *dev, struct ufs_task *task)
{
	bool saved = in_device;

	atomic_store_explicit(&env.dev, dev, memory_order_relaxed);
	add_owned(dev, task);
	if (!env.hold) {
		in_device = true;
		__real_ufs_dev_submit(dev, task);
		in_device = saved;
		return;
	}
	ATF_REQUIRE(env.nheld < T_SLOTS);
	env.held[env.nheld++] = task;
	if (env.hold_func != NULL)
		env.hold_func(env.hold_arg);
}

void
__wrap_ufs_dev_task_mgmt(struct ufs_dev *dev, struct ufs_tm *tm)
{
	bool saved = in_device;

	atomic_store_explicit(&env.dev, dev, memory_order_relaxed);
	add_owned(dev, tm);
	in_device = true;
	__real_ufs_dev_task_mgmt(dev, tm);
	in_device = saved;
}

void
__wrap_ufs_dev_cancel(struct ufs_dev *dev)
{
	bool saved = in_device;

	check_unlocked();
	call_once(&env.cancel_func, &env.cancel_arg);
	in_device = true;
	__real_ufs_dev_cancel(dev);
	in_device = saved;
}

void
__wrap_ufs_dev_reset(struct ufs_dev *dev, enum ufs_reset kind)
{
	struct tctx *t = sc_tctx(dev->sc);

	check_unlocked();
	check_enabled(t);
	check_idle(t);
	pthread_mutex_lock(&dev->mtx);
	ATF_REQUIRE_EQ(0, dev->nactive);
	ATF_REQUIRE(dev->mode_change == NULL);
	pthread_mutex_unlock(&dev->mtx);
	atomic_fetch_add(&env.resets, 1);
	call_once(&env.reset_func, &env.reset_arg);
	__real_ufs_dev_reset(dev, kind);
	check_enabled(t);
	was_reset = true;
}

void
__wrap_ufshci_task_done(struct pci_ufshci_softc *sc, struct ufs_task *task)
{

	check_unlocked();
	check_enabled(sc_tctx(sc));
	if (in_device)
		remove_owned(task);
	__real_ufshci_task_done(sc, task);
	call_once(&env.done_func, &env.done_arg);
	check_enabled(sc_tctx(sc));
}

void
__wrap_ufshci_tm_done(struct pci_ufshci_softc *sc, struct ufs_tm *tm)
{

	check_unlocked();
	check_enabled(sc_tctx(sc));
	if (in_device)
		remove_owned(tm);
	__real_ufshci_tm_done(sc, tm);
	check_enabled(sc_tctx(sc));
}

void
t_on_done(void (*func)(void *), void *arg)
{

	env.done_arg = arg;
	env.done_func = func;
}

void
t_on_cancel(void (*func)(void *), void *arg)
{

	env.cancel_arg = arg;
	env.cancel_func = func;
}

void
t_on_reset(void (*func)(void *), void *arg)
{

	env.reset_arg = arg;
	env.reset_func = func;
}

void
t_check_hce(bool on)
{

	env.unchecked = !on;
}

void
t_yield(bool on)
{

	env.yield = on;
}

int
t_resets(void)
{

	return (atomic_exchange(&env.resets, 0));
}

void
t_hold(void (*func)(void *), void *arg)
{

	env.hold = true;
	env.hold_func = func;
	env.hold_arg = arg;
}

struct ufs_task *
t_held(int i)
{

	return (i >= 0 && i < env.nheld ? env.held[i] : NULL);
}

struct ufs_dev *
t_dev(void)
{

	return (env.dev);
}

/* The guest side */

/*
 * Options with a dot in their name are "bhyve -o" variables of the device,
 * the rest is the option string of "bhyve -s".
 */
static int
t_config(const struct pci_devemu *pde, nvlist_t *nvl, const char *node,
    const char *opts)
{
	char path[128], *copy, *opt, *rest, *tofree, *value;
	const char *legacy;
	int error;

	copy = tofree = strdup(opts);
	rest = calloc(1, strlen(opts) + 1);
	ATF_REQUIRE(tofree != NULL && rest != NULL);
	while ((opt = strsep(&copy, ",")) != NULL) {
		value = strchr(opt, '=');
		if (value != NULL &&
		    memchr(opt, '.', value - opt) != NULL) {
			*value++ = '\0';
			snprintf(path, sizeof(path), "%s.%s", node, opt);
			set_config_value(path, value);
		} else if (*opt != '\0') {
			if (*rest != '\0')
				strcat(rest, ",");
			strcat(rest, opt);
		}
	}

	legacy = *rest != '\0' ? rest : NULL;
	if (pde->pe_legacy_config != NULL)
		error = pde->pe_legacy_config(nvl, legacy);
	else
		error = pci_parse_legacy_config(nvl, legacy);
	free(rest);
	free(tofree);
	return (error);
}

/* An access beyond the end of a range of guest memory ends the test. */
static uint8_t *
new_range(void)
{
	uint8_t *mem;

	mem = mmap(NULL, T_MEM_SIZE + getpagesize(), PROT_READ | PROT_WRITE,
	    MAP_ANON | MAP_PRIVATE, -1, 0);
	ATF_REQUIRE(mem != MAP_FAILED);
	ATF_REQUIRE_EQ(0, mprotect(mem + T_MEM_SIZE, getpagesize(),
	    PROT_NONE));
	return (mem);
}

struct tctx *
t_new(const char *opts)
{
	struct pci_devemu **pdep, *pde;
	struct pci_devinst *pi;
	struct tctx *t;
	char node[32];
	nvlist_t *nvl;
	static bool initialized;

	if (!initialized) {
		init_config();
		set_config_value("name", "ufshci_test");
		initialized = true;
	}

	pde = NULL;
	SET_FOREACH(pdep, pci_devemu_set) {
		if (strcmp((*pdep)->pe_emu, "ufshci") == 0)
			pde = *pdep;
	}
	ATF_REQUIRE_MSG(pde != NULL, "no ufshci device model");

	t = calloc(1, sizeof(*t));
	pi = calloc(1, sizeof(*pi));
	ATF_REQUIRE(t != NULL && pi != NULL);
	t->pi = pi;
	t->mem = new_range();

	pi->pi_d = pde;
	pi->pi_vmctx = (struct vmctx *)t;
	pi->pi_slot = env.next_slot++;
	pi->pi_msix.enabled = 1;

	snprintf(node, sizeof(node), "pci.0.%d.0", pi->pi_slot);
	nvl = create_config_node(node);
	ATF_REQUIRE(nvl != NULL);
	set_config_value_node(nvl, "device", pde->pe_emu);

	if (t_config(pde, nvl, node, opts) != 0 || pde->pe_init(pi, nvl) != 0) {
		(void)munmap(t->mem, T_MEM_SIZE + getpagesize());
		free(pi);
		free(t);
		return (NULL);
	}
	t->high = new_range();
	return (t);
}

uint32_t
t_rd(struct tctx *t, uint32_t off)
{
	uint32_t value;

	value = t->pi->pi_d->pe_barread(t->pi, 0, off, 4);
	if (off == T_REG(hce) && value == 0)
		check_idle(t);
	return (value);
}

void
t_wr(struct tctx *t, uint32_t off, uint32_t val)
{
	bool saved = in_device;

	in_device = false;
	t->pi->pi_d->pe_barwrite(t->pi, 0, off, 4, val);
	in_device = saved;
	check_unlocked();
}

uint32_t
t_uic(struct tctx *t, uint8_t op, uint32_t arg1, uint32_t arg3)
{
	uint32_t result;

	t_wr(t, T_REG(ucmdarg1), arg1);
	/*
	 * IS.UCCS may still be set from an earlier command.  A preset
	 * reserved result code shows a command that the model ignored.
	 */
	t_wr(t, T_REG(ucmdarg2), T_UIC_NO_RESULT);
	t_wr(t, T_REG(ucmdarg3), arg3);
	t_wr(t, T_REG(uiccmd), op);
	/* IS is left alone for the interrupt tests. */
	ATF_REQUIRE_MSG((t_rd(t, T_REG(is)) &
	    UFSHCIM(UFSHCI_IS_REG_UCCS)) != 0,
	    "UIC command %#x did not complete", op);
	result = UFSHCIV(UFSHCI_UICCMDARG2_REG_ERROR_CODE,
	    t_rd(t, T_REG(ucmdarg2)));
	ATF_REQUIRE_MSG(result != T_UIC_NO_RESULT,
	    "UIC command %#x gave no result", op);
	return (result);
}

void
t_up(struct tctx *t)
{
	uint32_t ie;

	t_wr(t, T_REG(hce), 1);
	ATF_REQUIRE_EQ(1, t_rd(t, T_REG(hce)));
	ATF_REQUIRE_EQ(0, t_uic(t, UFSHCI_DME_LINK_STARTUP, 0, 0));
	ATF_REQUIRE((t_rd(t, T_REG(hcs)) & UFSHCIM(UFSHCI_HCS_REG_DP)) != 0);
	t_wr(t, T_REG(is), UFSHCIM(UFSHCI_IS_REG_UCCS));

	t_wr(t, T_REG(utrlba), T_UTRL);
	t_wr(t, T_REG(utrlbau), t->base >> 32);
	t_wr(t, T_REG(utmrlba), T_UTMRL);
	t_wr(t, T_REG(utmrlbau), t->base >> 32);
	t_wr(t, T_REG(utrlrsr), 1);
	t_wr(t, T_REG(utmrlrsr), 1);

	/* The bits that ufshci(4) enables. */
	ie = UFSHCIM(UFSHCI_IE_REG_UTRCE) | UFSHCIM(UFSHCI_IE_REG_UEE) |
	    UFSHCIM(UFSHCI_IE_REG_UTMRCE) | UFSHCIM(UFSHCI_IE_REG_DFEE) |
	    UFSHCIM(UFSHCI_IE_REG_UTPEE) | UFSHCIM(UFSHCI_IE_REG_HCFEE) |
	    UFSHCIM(UFSHCI_IE_REG_SBFEE) | UFSHCIM(UFSHCI_IE_REG_CEFEE);
	t_wr(t, T_REG(ie), ie);
}

void *
t_mem(struct tctx *t, uint64_t gpa)
{
	uint64_t off = gpa;
	uint8_t *mem = t_range(t, &off);

	ATF_REQUIRE_MSG(off < T_MEM_SIZE, "no guest memory at %#jx",
	    (uintmax_t)gpa);
	return (mem + off);
}

struct ufshci_utp_xfer_req_desc *
t_utrd(struct tctx *t, int slot)
{

	ATF_REQUIRE(slot >= 0 && slot < T_SLOTS);
	return (t_mem(t, t->base +
	    T_UTRL + slot * sizeof(struct ufshci_utp_xfer_req_desc)));
}

uint8_t *
t_resp(struct tctx *t, int slot)
{

	ATF_REQUIRE(slot >= 0 && slot < T_SLOTS);
	return (t_mem(t, t->base + t_ucd(slot) + T_RESP_OFF));
}

/* Set up the UTRD of a slot and return its cleared request UPIU. */
static void *
t_request(struct tctx *t, int slot, int dir, uint8_t trans_type)
{
	struct ufshci_utp_xfer_req_desc *utrd;
	struct ufshci_upiu_header *header;

	utrd = t_utrd(t, slot);
	memset(utrd, 0, sizeof(*utrd));
	utrd->command_type = UFSHCI_COMMAND_TYPE_UFS_STORAGE;
	utrd->data_direction = dir;
	utrd->interrupt = 1;
	utrd->overall_command_status = UFSHCI_UTR_OCS_INVALID;
	utrd->utp_command_descriptor_base_address = t_ucd(slot);
	utrd->utp_command_descriptor_base_address_upper = t->base >> 32;
	utrd->response_upiu_offset = T_RESP_OFF / 4;
	utrd->response_upiu_length = UFSHCI_UTP_XFER_RESP_SIZE / 4;
	utrd->prdt_offset = T_PRDT_OFF / 4;

	header = t_mem(t, t->base + t_ucd(slot));
	memset(header, 0, T_PRDT_OFF);
	header->trans_type = trans_type;
	header->task_tag = slot;
	return (header);
}

void
t_nop(struct tctx *t, int slot)
{

	t_request(t, slot, UFSHCI_DATA_DIRECTION_NO_DATA_TRANSFER,
	    UFSHCI_UPIU_TRANSACTION_CODE_NOP_OUT);
}

void
t_query(struct tctx *t, int slot, uint8_t func, uint8_t opcode, uint8_t idn,
    uint8_t index, uint8_t sel, uint64_t value)
{
	struct ufshci_query_request_upiu *upiu;

	upiu = t_request(t, slot, UFSHCI_DATA_DIRECTION_NO_DATA_TRANSFER,
	    UFSHCI_UPIU_TRANSACTION_CODE_QUERY_REQUEST);
	upiu->header.ext_iid_or_function = func;
	upiu->opcode = opcode;
	upiu->idn = idn;
	upiu->index = index;
	upiu->selector = sel;
	/* For a descriptor the value is its length. */
	if (opcode == UFSHCI_QUERY_OPCODE_READ_DESCRIPTOR)
		upiu->length = htobe16(value);
	else if (opcode == UFSHCI_QUERY_OPCODE_WRITE_DESCRIPTOR) {
		upiu->length = htobe16(value);
		upiu->header.data_segment_length = htobe16(value);
	} else
		upiu->value_64 = htobe64(value);
}

void
t_cdb(struct tctx *t, int slot, uint8_t lun, const uint8_t cdb[16], int dir,
    uint64_t buf, uint32_t len)
{
	struct ufshci_cmd_command_upiu *upiu;

	upiu = t_request(t, slot, dir, UFSHCI_UPIU_TRANSACTION_CODE_COMMAND);
	if (dir == UFSHCI_DATA_DIRECTION_FROM_TGT_TO_SYS)
		upiu->header.operational_flags = UFSHCI_OPERATIONAL_FLAG_R;
	else if (dir == UFSHCI_DATA_DIRECTION_FROM_SYS_TO_TGT)
		upiu->header.operational_flags = UFSHCI_OPERATIONAL_FLAG_W;
	upiu->header.lun = lun;
	upiu->header.cmd_set_type = UFSHCI_COMMAND_SET_TYPE_SCSI;
	upiu->expected_data_transfer_length = htobe32(len);
	memcpy(upiu->cdb, cdb, sizeof(upiu->cdb));

	/* A PRDT entry counts in Dwords. */
	if (len > 0)
		t_prdt(t, slot, 1, buf, roundup2(len, 4), 0);
}

void
t_prdt(struct tctx *t, int slot, int n, uint64_t addr, uint32_t len,
    uint64_t stride)
{
	struct ufshci_prdt_entry *prdt;
	int i;

	ATF_REQUIRE(n >= 0 && (size_t)n <= T_MAX_PRDT);
	prdt = t_mem(t, t->base + t_ucd(slot) + T_PRDT_OFF);
	for (i = 0; i < n; i++, addr += stride) {
		memset(&prdt[i], 0, sizeof(prdt[i]));
		prdt[i].data_base_address = addr;
		prdt[i].data_base_address_upper = addr >> 32;
		prdt[i].data_byte_count = len - 1;
	}
	t_utrd(t, slot)->prdt_length = n;
}

void
t_ring(struct tctx *t, uint32_t slots)
{

	t_wr(t, T_REG(utrldbr), slots);
}

struct ufshci_utp_task_mgmt_req_desc *
t_utmrd(struct tctx *t, int slot)
{

	ATF_REQUIRE(slot >= 0 && slot < T_TM_SLOTS);
	return (t_mem(t, t->base +
	    T_UTMRL + slot * sizeof(struct ufshci_utp_task_mgmt_req_desc)));
}

void
t_tm_put(struct tctx *t, int slot, uint8_t func, uint8_t lun, uint8_t tag)
{
	struct ufshci_utp_task_mgmt_req_desc *utmrd;
	struct ufshci_task_mgmt_request_upiu *upiu;

	utmrd = t_utmrd(t, slot);
	memset(utmrd, 0, sizeof(*utmrd));
	utmrd->interrupt = 1;
	utmrd->overall_command_status = UFSHCI_UTMR_OCS_INVALID;

	upiu = (void *)utmrd->request_upiu;
	upiu->header.trans_type =
	    UFSHCI_UPIU_TRANSACTION_CODE_TASK_MANAGEMENT_REQUEST;
	upiu->header.lun = lun;
	upiu->header.task_tag = slot;
	upiu->header.ext_iid_or_function = func;
	upiu->input_param1 = htobe32(lun);
	upiu->input_param2 = htobe32(tag);
}

void
t_tm(struct tctx *t, int slot, uint8_t func, uint8_t lun, uint8_t tag)
{

	t_tm_put(t, slot, func, lun, tag);
	t_wr(t, T_REG(utmrldbr), 1u << slot);
}

int
tm_service(struct tctx *t, int slot)
{
	struct ufshci_utp_task_mgmt_req_desc *utmrd;
	struct ufshci_task_mgmt_response_upiu *upiu;

	utmrd = t_utmrd(t, slot);
	if (utmrd->overall_command_status == UFSHCI_UTMR_OCS_INVALID)
		return (-1);
	ATF_REQUIRE_EQ(UFSHCI_UTMR_OCS_SUCCESS, utmrd->overall_command_status);
	upiu = (void *)utmrd->response_upiu;
	ATF_REQUIRE_EQ(UFSHCI_UPIU_TRANSACTION_CODE_TASK_MANAGEMENT_RESPONSE,
	    upiu->header.trans_type);
	return (be32toh(upiu->output_param1) & 0xff);
}

uint64_t
t_bar_size(struct tctx *t, int bar)
{

	ATF_REQUIRE(bar >= 0 && bar <= PCI_BARMAX);
	return (t->pi->pi_bar[bar].size);
}

int
t_map_order(struct tctx *t, int slots[], int max)
{
	int n, slot;

	n = atomic_exchange(&t->norder, 0);
	for (slot = 0; slot < T_SLOTS; slot++) {
		if (t->order[slot] != 0 && t->order[slot] <= max)
			slots[t->order[slot] - 1] = slot;
		t->order[slot] = 0;
	}
	return (MIN(max, n));
}

int
t_irqs(struct tctx *t)
{

	return (atomic_exchange_explicit(&t->nirqs, 0, memory_order_relaxed));
}

/*
 * t->lintr is what the model asked for.  As in pci_emul.c, the pin stays low
 * while MSI or MSI-X is on or INTx is disabled.
 */
bool
t_lintr(struct tctx *t)
{
	struct pci_devinst *pi = t->pi;

	return (t->lintr && !pi->pi_msi.enabled && !pi->pi_msix.enabled &&
	    (pci_get_cfgdata16(pi, PCIR_COMMAND) & PCIM_CMD_INTxDIS) == 0);
}
