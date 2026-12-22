/*-
 * Copyright (c) 2026 Samsung Electronics Co., Ltd.
 * Written by Jaeyoon Choi
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/* Interfaces between the layers of the ufshci device model. */

#ifndef _PCI_UFSHCI_H_
#define	_PCI_UFSHCI_H_

#include <sys/types.h>
#include <sys/nv.h>
#include <sys/queue.h>
#include <sys/uio.h>

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include <cam/scsi/scsi_all.h>
#include <cam/scsi/scsi_da.h>
#include <dev/ufshci/ufshci.h>

#include "block_if.h"

#define	UFSHCI_NUTRS		32
#define	UFSHCI_NUTMRS		8
#define	UFS_MAX_LU		8
#define	UFS_NUM_WLU		4
#define	UFS_BLOCK_SIZE		4096
#define	UFS_UPIU_SIZE		32	/* a UPIU without a data segment */
/* More requests than this would only wait in block_if. */
#define	UFS_LU_INFLIGHT		BLOCKIF_NUMTHR

/* INQUIRY and the string descriptors must report the same names. */
#define	UFS_VENDOR		"BHYVE"
#define	UFS_PRODUCT		"BHYVE UFS"
#define	UFS_REVISION		"0001"
#define	UFS_SERIAL_LEN		126	/* what a string descriptor can hold */

/* One more than the largest IDN whose value the model keeps */
#define	UFS_NFLAGS	(UFSHCI_FLAG_F_PERMANENTLY_DISABLE_FW_UPDATE + 1)
#define	UFS_NATTRS	(UFSHCI_ATTR_B_REF_CLK_GATING_WAIT_TIME + 1)
/* The IDN of qTimestamp, UFS 4.1.  Not in ufshci.h. */
#define	UFS_IDN_TIMESTAMP	0x30

/* bCurrentPowerMode, UFS 2.2 table 7-10 */
#define	UFS_POWER_ACTIVE	0x11
#define	UFS_POWER_SLEEP		0x22
#define	UFS_POWER_POWERDOWN	0x33
/* The mode on the way to another one, such as Pre-Sleep */
#define	UFS_POWER_PRE(mode)	((mode) & 0xf0)

struct pci_devinst;
struct pci_ufshci_softc;

struct ufs_lu_info {
	bool		present;
	bool		ro;
	bool		unmap;
	uint64_t	blocks;		/* of UFS_BLOCK_SIZE bytes */
};

/* The mode pages of an LU, in the order in which MODE SENSE returns them */
struct ufs_mode_pages {
	struct scsi_da_rw_recovery_page	rw_recovery;
	struct scsi_caching_page	caching;
	struct scsi_control_page	control;
};

TAILQ_HEAD(ufs_task_list, ufs_task);
TAILQ_HEAD(ufs_ending_list, ufs_ending);
TAILQ_HEAD(ufs_tm_list, ufs_tm);

/* An LU that is present, or a well-known LU */
struct ufs_lu {
	uint8_t			lun;	/* as in a UPIU */
	uint8_t			kind;	/* UFS_LU_* of the SCSI layer */
	/* NULL for a well-known LU */
	const struct ufs_lu_info *info;
	struct blockif_ctxt	*bc;

	/*
	 * Protects the rest.  Taken after the device lock, never held while
	 * block_if or a function of the controller is called, except for
	 * ufshci_task_dropped().  Several of them are taken in the order of
	 * the LU numbers.
	 */
	pthread_mutex_t		mtx;
	bool			ua;	/* power on or reset not reported */
	bool			stopped;	/* UFS 2.2 section 7.4.4 */
	struct ufs_mode_pages	mode;
	struct ufs_mode_pages	mode_saved;
	/*
	 * A task leaves running before the guest can see its response, and
	 * nrunning and nexclusive after that.
	 */
	struct ufs_task_list	waiting;	/* Head of Queue first */
	struct ufs_task_list	running;
	int			nrunning;	/* up to UFS_LU_INFLIGHT */
	int			nexclusive;	/* those that are not Simple */
	/*
	 * A task management request in tms waits for the commands that it
	 * cancels or asks for.  Such a command is in running, in aborted
	 * (removed from waiting and not completed yet) or, while the
	 * controller completes it, in ending.
	 */
	struct ufs_tm_list	tms;
	struct ufs_task_list	aborted;
	struct ufs_ending_list	ending;
	uint64_t		next_seq;	/* counts the commands */
};

struct ufs_dev {
	struct pci_ufshci_softc	*sc;
	/* These two do not change after the guest starts. */
	struct ufs_lu_info	lus[UFS_MAX_LU];
	char			serial[UFS_SERIAL_LEN + 1];

	/* A unit is valid only when its LU is present. */
	struct ufs_lu		units[UFS_MAX_LU];
	struct ufs_lu		wlus[UFS_NUM_WLU];

	/* Protects the rest, never held while the controller is called. */
	pthread_mutex_t		mtx;
	bool			flags[UFS_NFLAGS];	/* by IDN */
	uint32_t		attrs[UFS_NATTRS];	/* by IDN */
	uint32_t		flags_written;		/* a bit for each IDN */
	uint32_t		attrs_written;
	/* The running commands that only the Active mode allows */
	int			nactive;
	struct ufs_task		*mode_change;	/* waits until nactive is 0 */
};

/* The kinds of reset, UFS 2.2 tables 7-2 and 7-3 */
enum ufs_reset {
	UFS_RESET_WARM,		/* Host UniPro Warm Reset */
	UFS_RESET_ENDPOINT,	/* EndPointReset, which resets more */
};

enum ufs_outcome {
	UFS_OUT_RESPONSE,	/* resp[] holds a response UPIU */
	UFS_OUT_OCS,		/* no response, report ocs */
	UFS_OUT_ABORTED,	/* removed, nothing is written to the guest */
};

enum ufs_xfer {
	UFS_XFER_OK,
	UFS_XFER_BAD_PRDT,	/* OCS 02h */
	UFS_XFER_SHORT,		/* OCS 03h */
	UFS_XFER_BUS_ERROR,	/* IS.SBFES, raised by the controller */
};

/* The part of a PRDT entry that is not used yet.  len is 0 if it is invalid. */
struct ufs_seg {
	uint64_t	addr;
	uint32_t	len;
};

/* What a SCSI command does with t->total bytes from t->lba on */
enum ufs_io {
	UFS_IO_NONE,
	UFS_IO_READ,
	UFS_IO_WRITE,
	UFS_IO_VERIFY,		/* reads, but moves nothing to the guest */
	UFS_IO_UNMAP,
	UFS_IO_FORMAT,		/* writes zeros to all of the LUs in luns */
};

struct ufs_task {
	TAILQ_ENTRY(ufs_task) link;	/* owned by the device layer */
	uint8_t		req[UFSHCI_UTP_XFER_REQ_SIZE];
	uint8_t		resp[UFSHCI_UTP_XFER_RESP_SIZE];
	uint16_t	resp_len;
	enum ufs_outcome outcome;
	uint8_t		ocs;
	struct blockif_req breq;
	uint8_t		*bounce;	/* UFS_BLOCK_SIZE bytes */

	/* SCSI private */
	struct ufs_dev	*dev;
	struct ufs_lu	*lu;
	uint64_t	seq;		/* the order of arrival at lu */
	uint8_t		attr;		/* UFS_ATTR_* */
	uint64_t	lba;		/* the range in the CDB */
	uint32_t	blocks;
	enum ufs_io	io;
	struct blockif_ctxt *bc;	/* disk of the block_if requests */
	uint8_t		luns;		/* a bit for each LU left to do */
	bool		flush_first;	/* a flush before the data */
	bool		flush_last;	/* a flush after the data */
	bool		bounced;	/* the request uses bounce */
	bool		counted;	/* in dev->nactive */
	uint8_t		new_mode;	/* power mode when it ends, or 0 */
	uint8_t		old_mode;	/* the same for an error */
	uint64_t	total;		/* bytes to move */
	uint64_t	done;		/* bytes moved */
	uint64_t	len;		/* of the block_if request, 0: flush */
	/* These two are under lu->mtx. */
	uint64_t	end_lba;	/* where it ends on lu->bc, or 0 */
	bool		released;	/* a request up to lba has ended */

	/* Controller private */
	struct ufshci_utp_xfer_req_desc utrd;	/* copy of the guest's */
	struct ufshci_utp_xfer_req_desc *guest_utrd;	/* to write the OCS */
	/* The transfer position: segs[], then the PRDT from prdt_next on */
	struct ufs_seg	segs[BLOCKIF_IOV_MAX];
	int		seg;		/* first one that is left */
	int		nsegs;
	int		prdt_next;
	bool		prdt_2dw;	/* CONFIG.2DWPRDTEN of the request */
};

/* A task management request */
struct ufs_tm {
	TAILQ_ENTRY(ufs_tm) link;	/* owned by the device layer */
	uint8_t		req[UFSHCI_UTP_TASK_MGMT_REQ_SIZE];
	uint8_t		resp[UFSHCI_UTP_TASK_MGMT_RESP_SIZE];

	/* SCSI private */
	uint64_t	seq;		/* commands from here on are later */
	uint8_t		func;
	uint8_t		iid;
	uint8_t		tag;		/* of the command, not of req */

	/* Controller private */
	struct ufshci_utp_task_mgmt_req_desc *guest_utmrd;
	bool		interrupt;
};

/*
 * Device layer, called by the controller.  The nvlist must have "ser".
 * ufs_dev_create() prints why it fails and sets errno.
 */
struct ufs_dev *ufs_dev_create(struct pci_ufshci_softc *, nvlist_t *);
void	ufs_dev_submit(struct ufs_dev *, struct ufs_task *);
void	ufs_dev_task_mgmt(struct ufs_dev *, struct ufs_tm *);
/*
 * Ends the waiting tasks that ufshci_task_dropped() is true for.  A running one
 * ends after its block_if request.
 */
void	ufs_dev_cancel(struct ufs_dev *);
/* Resets the state of the device.  No request may be left in it. */
void	ufs_dev_reset(struct ufs_dev *, enum ufs_reset);

/*
 * Controller, called by the device layer with no locks held.  The controller
 * may use the task for a new request before ufshci_task_done() returns.
 */
void	ufshci_task_done(struct pci_ufshci_softc *, struct ufs_task *);
void	ufshci_tm_done(struct pci_ufshci_softc *, struct ufs_tm *);
/*
 * A block_if callback enters before it uses its task and leaves as the last
 * thing it does.  No reset is complete while a thread is in between.
 */
void	ufshci_dev_enter(struct pci_ufshci_softc *);
void	ufshci_dev_leave(struct pci_ufshci_softc *);
/*
 * Whether the guest gave up the task with a reset or UTRLCLR.  This stays so
 * until the task ends.  May be called with an LU lock held.
 */
bool	ufshci_task_dropped(struct pci_ufshci_softc *, const struct ufs_task *);
struct pci_devinst *ufshci_devinst(struct pci_ufshci_softc *);
/*
 * These two walk the data buffer of the task from its start and share the
 * position.  Only one thread at a time may call them for a task.  After an
 * error the task has to end, with UFS_OUT_ABORTED for UFS_XFER_BUS_ERROR,
 * which the controller has already handled.
 *
 * ufshci_task_iov() returns the next piece, up to BLOCKIF_IOV_MAX entries.
 * want is the number of bytes left, a nonzero multiple of UFS_BLOCK_SIZE.
 * *len is rounded down to UFS_BLOCK_SIZE.  When that gives 0, *iovcnt is 0 and
 * the caller moves one block with bounce and ufshci_task_copy().  An error also
 * sets both to 0, and it can come after earlier pieces were moved.
 *
 * ufshci_task_copy() moves exactly len bytes.  For UFS_XFER_SHORT it has moved
 * all bytes that the PRDT had left.  After another error it may have moved a
 * part of the data.
 */
enum ufs_xfer ufshci_task_iov(struct pci_ufshci_softc *, struct ufs_task *,
	    size_t want, struct iovec *, int *iovcnt, size_t *len);
enum ufs_xfer ufshci_task_copy(struct pci_ufshci_softc *, struct ufs_task *,
	    void *buf, size_t len, bool to_guest);

/*
 * Query and SCSI, called by the device layer.  ufs_query_exec() only fills in
 * the response.  ufs_scsi_submit() and ufs_scsi_task_mgmt() complete the
 * request themselves, maybe before they return.  ufs_scsi_init() comes before
 * ufs_scsi_add_lu(), which prints why it fails and returns an errno value.
 */
void	ufs_query_init(struct ufs_dev *);
void	ufs_query_exec(struct ufs_dev *, struct ufs_task *);
void	ufs_query_reset(struct ufs_dev *, enum ufs_reset);
void	ufs_scsi_init(struct ufs_dev *);
int	ufs_scsi_add_lu(struct ufs_dev *, int lun, nvlist_t *);
void	ufs_scsi_submit(struct ufs_dev *, struct ufs_task *);
void	ufs_scsi_task_mgmt(struct ufs_dev *, struct ufs_tm *);
void	ufs_scsi_cancel_dropped(struct ufs_dev *);
void	ufs_scsi_reset(struct ufs_dev *);
/* Whether an LU has a command that is not answered.  Takes the LU locks. */
bool	ufs_scsi_busy(struct ufs_dev *);

/* Device layer, called by query and SCSI. */
/* Starts a response UPIU that has no data segment. */
void	*ufs_dev_response(struct ufs_task *, uint8_t type);
/* Completes a task management request.  Called with no locks held. */
void	ufs_dev_tm_done(struct ufs_dev *, struct ufs_tm *, uint8_t service);
/* Never NULL for lun < UFS_MAX_LU. */
const struct ufs_lu_info *ufs_dev_lu_info(struct ufs_dev *, int lun);
/* bCurrentPowerMode */
uint8_t	ufs_dev_power_mode(struct ufs_dev *);
void	ufs_dev_set_power_mode(struct ufs_dev *, uint8_t);

#endif /* _PCI_UFSHCI_H_ */
