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

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include <dev/ufshci/ufshci.h>

#define	UFSHCI_NUTRS		32
#define	UFSHCI_NUTMRS		8
#define	UFS_MAX_LU		8
#define	UFS_BLOCK_SIZE		4096
#define	UFS_UPIU_SIZE		32	/* a UPIU without a data segment */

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

struct pci_ufshci_softc;

struct ufs_lu_info {
	bool		present;
	bool		ro;
	bool		unmap;
	uint64_t	blocks;		/* of UFS_BLOCK_SIZE bytes */
};

struct ufs_dev {
	struct pci_ufshci_softc	*sc;
	/* These two do not change after the guest starts. */
	struct ufs_lu_info	lus[UFS_MAX_LU];
	char			serial[UFS_SERIAL_LEN + 1];

	/* Protects the rest, never held while the controller is called. */
	pthread_mutex_t		mtx;
	bool			flags[UFS_NFLAGS];	/* by IDN */
	uint32_t		attrs[UFS_NATTRS];	/* by IDN */
	uint32_t		flags_written;		/* a bit for each IDN */
	uint32_t		attrs_written;
};

enum ufs_outcome {
	UFS_OUT_RESPONSE,	/* resp[] holds a response UPIU */
	UFS_OUT_OCS,		/* no response, report ocs */
	UFS_OUT_ABORTED,	/* removed, nothing is written to the guest */
};

struct ufs_task {
	uint8_t		req[UFSHCI_UTP_XFER_REQ_SIZE];
	uint8_t		resp[UFSHCI_UTP_XFER_RESP_SIZE];
	uint16_t	resp_len;
	enum ufs_outcome outcome;
	uint8_t		ocs;

	/* Controller private */
	struct ufshci_utp_xfer_req_desc utrd;	/* copy of the guest's */
	struct ufshci_utp_xfer_req_desc *guest_utrd;	/* to write the OCS */
};

/* Device layer, called by the controller.  The nvlist must have "ser". */
struct ufs_dev *ufs_dev_create(struct pci_ufshci_softc *, nvlist_t *);
void	ufs_dev_submit(struct ufs_dev *, struct ufs_task *);

/*
 * Controller, called by the device layer with no locks held.  The controller
 * may use the task for a new request before ufshci_task_done() returns.
 */
void	ufshci_task_done(struct pci_ufshci_softc *, struct ufs_task *);

/*
 * Query and SCSI, called by the device layer.  ufs_query_exec() only fills in
 * the response.  ufs_scsi_submit() completes the task itself, maybe before it
 * returns.
 */
void	ufs_query_init(struct ufs_dev *);
void	ufs_query_exec(struct ufs_dev *, struct ufs_task *);
void	ufs_query_reset(struct ufs_dev *);
void	ufs_scsi_submit(struct ufs_dev *, struct ufs_task *);

/* Device layer, called by query and SCSI. */
/* Starts a response UPIU that has no data segment. */
void	*ufs_dev_response(struct ufs_task *, uint8_t type);
/* Never NULL for lun < UFS_MAX_LU. */
const struct ufs_lu_info *ufs_dev_lu_info(struct ufs_dev *, int lun);
/* bCurrentPowerMode */
uint8_t	ufs_dev_power_mode(struct ufs_dev *);
void	ufs_dev_set_power_mode(struct ufs_dev *, uint8_t);

#endif /* _PCI_UFSHCI_H_ */
