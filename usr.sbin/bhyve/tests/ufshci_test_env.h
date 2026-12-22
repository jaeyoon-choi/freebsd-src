/*-
 * Copyright (c) 2026 Samsung Electronics Co., Ltd.
 * Written by Jaeyoon Choi
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#ifndef _UFSHCI_TEST_ENV_H_
#define	_UFSHCI_TEST_ENV_H_

#include <sys/types.h>

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <dev/ufshci/ufshci.h>
#include <dev/ufshci/ufshci_reg.h>

#include "block_if.h"
#include "pci_emul.h"
#include "pci_ufshci.h"

/* Guest memory has two ranges of this size, at 0 and at T_HIGH. */
#define	T_MEM_SIZE	(16 * 1024 * 1024)
#define	T_HIGH		(1ull << 32)
/* The helpers own guest memory below this address, from tctx.base on. */
#define	T_DATA		0x400000
#define	T_SLOTS		32
#define	T_TM_SLOTS	8
#define	T_REG(reg)	offsetof(struct ufshci_registers, reg)

struct tctx {
	struct pci_devinst *pi;	/* MSI-X is on, MSI and INTx are off */
	/*
	 * Where the helpers put the lists and the command descriptors: 0 or
	 * T_HIGH.  A test sets this before t_up().
	 */
	uint64_t	base;
	uint8_t		*high;	/* guest memory at T_HIGH */
	uint8_t		*mem;
	atomic_int	nirqs;
	bool		lintr;
	/* For t_map_order(): the place of a slot from 1 on, or 0 */
	atomic_int	order[T_SLOTS];
	atomic_int	norder;
};

/*
 * A fake disk image.  A path that has none is a 64 MiB disk with 512-byte
 * sectors that is writable and can delete.
 */
struct t_disk {
	const char	*path;
	off_t		size;		/* 0: it cannot be opened */
	int		sectsz;
	bool		ro;		/* the file has no write permission */
	bool		candelete;
	char		ident[32];	/* of blockif_open(), set by the fake */
	int		bootindex;	/* the same, -1 for none */
};

void	t_disk(struct t_disk *);
struct tctx *t_new(const char *opts);	/* pe_init only; NULL when it fails */
/* Sets HCE, starts the link, and sets up the lists, the run bits, and IE. */
void	t_up(struct tctx *);
/*
 * When HCE reads 0, this checks that no request is left in the device layer or
 * block_if.
 */
uint32_t t_rd(struct tctx *, uint32_t off);
void	t_wr(struct tctx *, uint32_t off, uint32_t val);
void	*t_mem(struct tctx *, uint64_t gpa);
struct ufshci_utp_xfer_req_desc *t_utrd(struct tctx *, int slot);
uint8_t	*t_resp(struct tctx *, int slot);	/* response UPIU of the slot */
void	t_nop(struct tctx *, int slot);
void	t_query(struct tctx *, int slot, uint8_t func, uint8_t opcode,
	    uint8_t idn, uint8_t index, uint8_t sel, uint64_t value);
/* The task tag is the slot, and the PRDT has one entry. */
void	t_cdb(struct tctx *, int slot, uint8_t lun, const uint8_t cdb[16],
	    int dir, uint64_t buf, uint32_t len);
void	t_prdt(struct tctx *, int slot, int n, uint64_t addr, uint32_t len,
	    uint64_t stride);
void	t_ring(struct tctx *, uint32_t slots);
struct ufshci_utp_task_mgmt_req_desc *t_utmrd(struct tctx *, int slot);
void	t_tm_put(struct tctx *, int slot, uint8_t func, uint8_t lun,
	    uint8_t tag);			/* without the doorbell */
void	t_tm(struct tctx *, int slot, uint8_t func, uint8_t lun, uint8_t tag);
uint64_t t_bar_size(struct tctx *, int bar);
uint32_t t_uic(struct tctx *, uint8_t op, uint32_t arg1, uint32_t arg3);
				/* returns the result code in UCMDARG2 */
int	t_map_order(struct tctx *, int slots[], int max);
				/* slots in the order their UPIU was read */
/*
 * From now on the device layer gets no task.  The test completes them with
 * ufshci_task_done().  func, unless it is NULL, runs inside every submission.
 */
void	t_hold(void (*func)(void *), void *arg);
struct ufs_task *t_held(int i);	/* i-th held task, NULL past the last one */
struct ufs_dev *t_dev(void);	/* device layer of the last request */
int	t_nowned(void);		/* requests that the device layer has */
/* func runs once, when the model next maps guest memory. */
void	t_on_map(void (*func)(void *), void *arg);
/*
 * func runs once, when the controller has finished the next task but the device
 * layer has not returned from ufshci_task_done().
 */
void	t_on_done(void (*func)(void *), void *arg);
/*
 * func runs once, when the controller next tells the device layer to cancel
 * tasks, or to reset itself.
 */
void	t_on_cancel(void (*func)(void *), void *arg);
void	t_on_reset(void (*func)(void *), void *arg);
int	t_resets(void);			/* of the device, since the last call */
/*
 * Whether HCE is read each time the model uses guest memory, which must not
 * happen after a reset.  This is on at first.  The read takes the lock of the
 * controller, so it can hide a race from the thread sanitizer.
 */
void	t_check_hce(bool on);
/*
 * Lets a thread sometimes yield after it unlocks a mutex, so that others run
 * between two lock sections of the model more often.  A thread that has reset
 * the device sleeps then, so that the guest can go on before it returns.
 */
void	t_yield(bool on);
int	tm_service(struct tctx *, int slot);	/* -1 before the answer */
int	t_irqs(struct tctx *);		/* interrupts since the last call */
bool	t_lintr(struct tctx *);	/* INTx level */
enum blk_op { BLK_READ, BLK_WRITE, BLK_FLUSH, BLK_DELETE };
struct t_blk {
	struct blockif_ctxt *bc;
	struct blockif_req *breq;
	enum blk_op	op;
	int		lun;
	uint64_t	seq;	/* blk_seq() when block_if got it */
};
int	blk_npending(void);		/* requests that block_if has */
int	blk_count(void);		/* requests since the last call */
struct blockif_req *blk_req(int i);
enum blk_op blk_op(int i);
int	blk_lun(int i);			/* LU whose disk has the request */
void	blk_done(int i, int err, ssize_t resid);	/* runs the callback */
/*
 * The two halves of blk_done(), for tests with several threads.  blk_take()
 * takes request i modulo their number and returns false when there is none.
 */
bool	blk_take(uint32_t i, struct t_blk *);
void	blk_end(const struct t_blk *, int err, ssize_t resid);
uint64_t blk_seq(void);			/* requests until now */
void	blk_fail(int err);			/* refuses the next request */
/* Requests succeed from now on before block_if returns to the model. */
void	blk_sync(bool);
/* The functions below use only timers of this device.  NULL means all. */
void	timer_select(const struct tctx *);
void	timer_fire(void);		/* runs the armed mevent timer */
int	timer_msecs(void);		/* 0 when no timer is armed */
/* An expiry that was due before the timer was stopped or started again */
void	timer_fire_late(void);
int	timer_starts(void);			/* starts since the last call */
int	timer_period(void);			/* also of a stopped timer */
int	timer_count(void);			/* created and not deleted */
void	timer_fail(void);			/* no timer can be created */

#endif /* _UFSHCI_TEST_ENV_H_ */
