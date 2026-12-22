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

#include <stdint.h>

#include <dev/ufshci/ufshci.h>

#define	UFSHCI_NUTRS		32
#define	UFSHCI_NUTMRS		8
#define	UFS_UPIU_SIZE		32	/* a UPIU without a data segment */

struct pci_ufshci_softc;
struct ufs_dev;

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

/* Device layer, called by the controller. */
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
void	ufs_query_exec(struct ufs_dev *, struct ufs_task *);
void	ufs_scsi_submit(struct ufs_dev *, struct ufs_task *);

#endif /* _PCI_UFSHCI_H_ */
