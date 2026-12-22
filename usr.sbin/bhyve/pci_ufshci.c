/*-
 * Copyright (c) 2026 Samsung Electronics Co., Ltd.
 * Written by Jaeyoon Choi
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * UFS host controller (UFSHCI 4.1) emulation: PCI interface, registers, UIC
 * commands, interrupts, the transfer request list, the PRDT and the task
 * management request list.
 *
 * There is no MCQ, inline encryption or Write Booster.  These parts of UFS 2.2
 * are mandatory, but they are missing as well: the RPMB commands (10.8.5), the
 * firmware update (11.3.28.2), purge (12.2.2.4), PA_MaxDataLanes, and the
 * UniPro network and transport attributes (table 9-2).
 *
 * Behavior that differs from UFSHCI 5.0 or that it does not define:
 * - 5: registers support only accesses of 4 and 8 bytes
 * - 5.3.4: a hibernate enter or exit always succeeds and does not stop commands
 * - 5.3.4, 7.4: a power mode change never fails
 * - 5.3.5: HCE stays 1 until all host I/O has ended, without a time limit
 * - 5.3.11: the aggregation timeout is rounded up to milliseconds
 * - 5.4.3: a request that is sent without a link is lost and keeps its bit
 * - 5.4.3, 5.5.3: requests that two vCPUs send at once can start in any order
 * - 5.5.3: an abort can miss a command whose doorbell write has not returned
 * - 5.4.4, 5.5.4: a cleared request keeps its doorbell bit until it has ended
 * - 5.4.6: UTRLCLR also sets the bit in UTRLCNR
 * - 5.6.2: GenSelectorIndex, ResetMode, and ResetLevel are ignored
 * - 5.6.3: DME_SET ignores AttrSetType and accepts every value
 * - 6.1.1: the Data Direction of a request is not checked
 * - 6.1.2: the low two bits of a byte count in the PRDT are read as 11b
 *
 * Behavior that differs from UFS 2.2 or that it does not define:
 * - 7.1.3: DME_ENDPOINTRESET succeeds without a link as well
 * - 7.4.1: START STOP UNIT fails while another one changes the power mode
 * - 7.4.1: a power mode change is undone when it is cleared or its flush fails
 * - 7.4.2: START STOP UNIT with IMMED is answered after the change as well
 * - 7.4.4: an LU stays stopped when the stop is cleared or its flush fails
 * - 10.9.8.4: LOGICAL UNIT RESET restores the saved mode pages
 * - 11.3.3: a MODE SELECT whose flush fails keeps the new values
 * - 11.3.18: FORMAT UNIT writes zeros and leaves the blocks mapped
 * - 11.3.26: an UNMAP that fails or is reset can delete a part of its range
 * - 11.4.1, table 7-3: saved mode pages and settings last until bhyve exits
 * - 11.4.2.1, 11.4.2.3: a reset that restores SWP 1 or WCE 0 does not flush
 * - 11.4.2.3: with RCD a read may still come from the cache of the host
 * - 13.1.3: all requests work before fDeviceInit is set
 */

#include <sys/param.h>
#include <sys/endian.h>
#include <sys/linker_set.h>

#include <dev/ufshci/ufshci_reg.h>

#include <machine/atomic.h>

#include <limits.h>
#include <md5.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <vmmapi.h>

#include "config.h"
#include "config_schema.h"
#include "debug.h"
#include "mevent.h"
#include "pci_emul.h"
#include "pci_ufshci.h"

#define	UFSHCI_PCI_VENDOR	0xFB5D
#define	UFSHCI_PCI_DEVICE	0x0F50

#define	UFSHCI_REG_BAR		0
#define	UFSHCI_REG_BAR_SIZE	(64 * 1024)
#define	UFSHCI_MSIX_BAR		4

/* UFSHCI 4.1, not in ufshci_reg.h: section 5.9.1, CONFIG */
#define	UFSHCI_CONFIG_2DWPRDTEN	(1u << 2)

/* The IE bits of section 5.3.2.  Bits 15:13 are reserved. */
#define	UFSHCI_IE_VALID		0x003f1fffu

/* UIC result codes, section 5.6.3.  Not in ufshci_reg.h. */
#define	UIC_SUCCESS			0x00
#define	UIC_INVALID_MIB_ATTRIBUTE	0x01	/* ConfigResultCode */
#define	UIC_READ_ONLY_MIB_ATTRIBUTE	0x03	/* ConfigResultCode */
#define	UIC_PEER_COMMUNICATION_FAILURE	0x08	/* ConfigResultCode */
#define	UIC_FAILURE			0x01	/* GenericErrorCode */

/* HCS.UPMCRS, section 5.3.4 */
#define	UFSHCI_UPMCRS_PWR_LOCAL		1

/* The run bit of UTRLRSR and UTMRLRSR, sections 5.4.5 and 5.5.5 */
#define	UFSHCI_RUN_STOP			1u

/* The resets that a guest can request, see pci_ufshci_softc.resets */
#define	UFSHCI_RESET_HCE		0x01	/* HCE = 0 */
#define	UFSHCI_RESET_ENDPOINT		0x02	/* DME_ENDPOINTRESET */
#define	UFSHCI_RESET_UNIPRO		0x04	/* DME_RESET */

/* The bits of UTMRLDBR that have a slot, section 5.5.3 */
#define	UFSHCI_UTMRL_SLOTS		((1u << UFSHCI_NUTMRS) - 1)

/* The address bits of UTRLBA, UTMRLBA and a UTRD, sections 5.4.1 and 6.1.1 */
#define	UFSHCI_LIST_BASE_MASK		0xfffffc00u
#define	UFSHCI_UCD_BASE_MASK		0xffffff80u

/* PRDT entries and their lengths, sections 6.1.1 and 6.1.2 */
#define	UFSHCI_PRDT_DBC_MASK		0x3ffffu
#define	UFSHCI_PRDT_DBC_LOW_BITS	0x3u
#define	UFSHCI_PRDT_2DW_SIZE		8
#define	UFSHCI_CDS_UNIT			4096
#define	UFSHCI_CDS_MAX			64

#define	UFSHCI_HCS_LISTS_READY	\
	(UFSHCIM(UFSHCI_HCS_REG_UTRLRDY) | UFSHCIM(UFSHCI_HCS_REG_UTMRLRDY))

/* The fields of UTRIACR, section 5.3.11.  Not in ufshci_reg.h. */
#define	UFSHCI_UTRIACR_REG_IATOVAL_SHIFT	(0)
#define	UFSHCI_UTRIACR_REG_IATOVAL_MASK		(0xFF)
#define	UFSHCI_UTRIACR_REG_IACTH_SHIFT		(8)
#define	UFSHCI_UTRIACR_REG_IACTH_MASK		(0x1F)
#define	UFSHCI_UTRIACR_REG_CTR_SHIFT		(16)
#define	UFSHCI_UTRIACR_REG_CTR_MASK		(0x1)
#define	UFSHCI_UTRIACR_REG_IASB_SHIFT		(20)
#define	UFSHCI_UTRIACR_REG_IASB_MASK		(0x1)
#define	UFSHCI_UTRIACR_REG_IAPWEN_SHIFT		(24)
#define	UFSHCI_UTRIACR_REG_IAPWEN_MASK		(0x1)
#define	UFSHCI_UTRIACR_REG_IAEN_SHIFT		(31)
#define	UFSHCI_UTRIACR_REG_IAEN_MASK		(0x1u)

#define	UFSHCI_IATOVAL_USEC	40

/* A disabled timer still expires in the kernel, so make that rare. */
#define	UFSHCI_IA_IDLE_MSEC	INT_MAX

/* What the aggregation timer waits for, section 5.3.11 */
enum ufshci_ia_state {
	UFSHCI_IA_RESET,	/* the first response */
	UFSHCI_IA_WAITING,	/* the time in IATOVAL, unless it is off */
	UFSHCI_IA_EXPIRED,	/* a reset by the guest */
};

/*
 * UIC attributes with their reset values.  They describe a link with 2 lanes
 * and HS-Gear 5 that is still in its initial PWM gear.
 */
static const struct ufshci_uic_attr {
	uint16_t	id;
	uint32_t	reset;
	bool		writable;
} ufshci_uic_attrs[] = {
	{ PA_AvailTxDataLanes,		2,	false },
	{ PA_AvailRxDataLanes,		2,	false },
	{ PA_ActiveTxDataLanes,		2,	true },
	{ PA_ConnectedTxDataLanes,	2,	false },
	{ PA_TxGear,			1,	true },
	{ PA_TxTermination,		0,	true },
	{ PA_HSSeries,			UFSHCI_HS_SERIES_A,	true },
	{ PA_PWRMode,			0x55,	true },	/* SlowAuto */
	{ PA_ActiveRxDataLanes,		2,	true },
	{ PA_ConnectedRxDataLanes,	2,	false },
	{ PA_RxGear,			1,	true },
	{ PA_RxTermination,		0,	true },
	{ PA_MaxRxHSGear,		5,	false },
	{ PA_RemoteVerInfo,		6,	false },	/* UniPro 2.0 */
	{ PA_TActivate,			2,	true },
	{ PA_LocalVerInfo,		6,	false },
	{ PA_Granularity,		1,	false },	/* 1 us */
	{ PA_PWRModeUserData0, DL_FC0ProtectionTimeOutVal_Default, true },
	{ PA_PWRModeUserData1, DL_TC0ReplayTimeOutVal_Default, true },
	{ PA_PWRModeUserData2, DL_AFC0ReqTimeOutVal_Default, true },
	{ PA_PWRModeUserData3, DL_FC0ProtectionTimeOutVal_Default, true },
	{ PA_PWRModeUserData4, DL_TC0ReplayTimeOutVal_Default, true },
	{ PA_PWRModeUserData5, DL_AFC0ReqTimeOutVal_Default, true },
	{ PA_TxHsAdaptType,		PA_NO_ADAPT,	true },
	{ DME_LocalFC0ProtectionTimeOutVal,
	    DL_FC0ProtectionTimeOutVal_Default, true },
	{ DME_LocalTC0ReplayTimeOutVal,
	    DL_TC0ReplayTimeOutVal_Default, true },
	{ DME_LocalAFC0ReqTimeOutVal,
	    DL_AFC0ReqTimeOutVal_Default, true },
};

struct pci_ufshci_softc {
	struct pci_devinst	*pi;
	struct ufs_dev		*dev;
	pthread_mutex_t		mtx;	/* controller lock */
	struct ufshci_registers	regs;
	bool			bus_error;	/* until an HCE reset */
	uint32_t		running;	/* slots whose task is in use */
	uint32_t		clearing;	/* running and in UTRLCLR */
	/* The same for the task management request list */
	uint32_t		tm_running;
	uint32_t		tm_clearing;
	/*
	 * A reset is complete when no slot is running and only one thread is
	 * left in the device layer.  That one finishes the reset.  Until then
	 * no request is accepted, and those that run are dropped.
	 */
	uint8_t			resets;		/* UFSHCI_RESET_* */
	int			threads;	/* in the device layer */
	struct mevent		*ia_timer;	/* on iff ufshci_ia_timing() */
	enum ufshci_ia_state	ia_state;
	uint8_t			ia_count;	/* UTRIACR.IASB is count > 0 */
	/* Attribute values: local and peer */
	uint32_t		uic_attr[nitems(ufshci_uic_attrs)][2];
	/* One per slot, owned by the thread or layer that runs the slot */
	struct ufs_task		tasks[UFSHCI_NUTRS];
	struct ufs_tm		tms[UFSHCI_NUTMRS];
};

static const struct config_option pci_ufshci_config_options[] = {
	{ "ser", CONFIG_OPTION_STRING },
};

static const struct config_option_set pci_ufshci_config_option_set = {
	.prefix = "pci.B.S.F.",
	.options = pci_ufshci_config_options,
	.count = nitems(pci_ufshci_config_options),
};
CONFIG_OPTION_SET(pci_ufshci_config_option_set);

static const struct config_option_set pci_ufshci_lun_config_option_set = {
	.prefix = "pci.B.S.F.lun.N.",
	.base = &blockif_config_option_set,
};
CONFIG_OPTION_SET(pci_ufshci_lun_config_option_set);

static void
pci_ufshci_init_regs(struct pci_ufshci_softc *sc)
{

	sc->regs.cap =
	    UFSHCIF(UFSHCI_CAP_REG_NUTRS, UFSHCI_NUTRS - 1) |
	    UFSHCIF(UFSHCI_CAP_REG_NORTT, 0x1f) |
	    UFSHCIF(UFSHCI_CAP_REG_NUTMRS, UFSHCI_NUTMRS - 1) |
	    UFSHCIF(UFSHCI_CAP_REG_AUTOH8, 1) |
	    UFSHCIF(UFSHCI_CAP_REG_64AS, 1);
	sc->regs.ver = UFSHCIF(UFSHCI_VER_REG_MJR, 4) |
	    UFSHCIF(UFSHCI_VER_REG_MNR, 1);
}

/* INTx is a level that follows IS & IE.  Called with the lock held. */
static void
pci_ufshci_update_lintr(struct pci_ufshci_softc *sc)
{

	if ((sc->regs.is & sc->regs.ie) != 0)
		pci_lintr_assert(sc->pi);
	else
		pci_lintr_deassert(sc->pi);
}

/* Does nothing when MSI-X and MSI are both off. */
static void
pci_ufshci_send_msg(struct pci_ufshci_softc *sc)
{

	if (pci_msix_enabled(sc->pi))
		pci_generate_msix(sc->pi, 0);
	else
		pci_generate_msi(sc->pi, 0);
}

/*
 * Sets IS bits and interrupts for the enabled ones, also when they are
 * already set.  Called with the lock held.
 */
static void
ufshci_raise(struct pci_ufshci_softc *sc, uint32_t bits)
{

	sc->regs.is |= bits;
	if ((bits & sc->regs.ie) != 0)
		pci_ufshci_send_msg(sc);
	pci_ufshci_update_lintr(sc);
}

/*
 * Interrupt aggregation, sections 5.3.11 and 7.2.3.  All of these functions
 * but the timer callback are called with the lock held.
 */

static bool
ufshci_ia_timing(const struct pci_ufshci_softc *sc)
{

	return (sc->ia_state == UFSHCI_IA_WAITING &&
	    UFSHCIV(UFSHCI_UTRIACR_REG_IAEN, sc->regs.utriacr) != 0 &&
	    UFSHCIV(UFSHCI_UTRIACR_REG_IATOVAL, sc->regs.utriacr) != 0);
}

/* True when the count is not below IACTH, unless IACTH is 0. */
static bool
ufshci_ia_reached(const struct pci_ufshci_softc *sc)
{
	uint32_t iacth;

	iacth = UFSHCIV(UFSHCI_UTRIACR_REG_IACTH, sc->regs.utriacr);
	return (UFSHCIV(UFSHCI_UTRIACR_REG_IAEN, sc->regs.utriacr) != 0 &&
	    iacth != 0 && sc->ia_count >= iacth);
}

static void
ufshci_ia_start_timer(struct pci_ufshci_softc *sc)
{
	uint32_t iatoval;

	iatoval = UFSHCIV(UFSHCI_UTRIACR_REG_IATOVAL, sc->regs.utriacr);
	mevent_timer_update(sc->ia_timer,
	    howmany(iatoval * UFSHCI_IATOVAL_USEC, 1000));
	mevent_enable(sc->ia_timer);
}

static void
ufshci_ia_stop_timer(struct pci_ufshci_softc *sc)
{

	mevent_disable(sc->ia_timer);
	mevent_timer_update(sc->ia_timer, UFSHCI_IA_IDLE_MSEC);
}

static void
ufshci_ia_timeout(int fd __unused, enum ev_type type __unused, void *arg)
{
	struct pci_ufshci_softc *sc = arg;

	pthread_mutex_lock(&sc->mtx);
	/*
	 * The timer may have been stopped after it expired.  If it was also
	 * started again, the interrupt comes early.
	 */
	if (ufshci_ia_timing(sc)) {
		ufshci_ia_stop_timer(sc);
		sc->ia_state = UFSHCI_IA_EXPIRED;
		ufshci_raise(sc, UFSHCIM(UFSHCI_IS_REG_UTRCS));
	}
	pthread_mutex_unlock(&sc->mtx);
}

/* Counts a completion.  Returns true when it is the one that reaches IACTH. */
static bool
ufshci_ia_complete(struct pci_ufshci_softc *sc, const struct ufs_task *t)
{
	const struct ufshci_upiu_header *resp = (const void *)t->resp;

	if (UFSHCIV(UFSHCI_UTRIACR_REG_IAEN, sc->regs.utriacr) == 0 ||
	    t->utrd.interrupt != 0)
		return (false);
	if (t->outcome == UFS_OUT_RESPONSE &&
	    (resp->trans_type == UFSHCI_UPIU_TRANSACTION_CODE_NOP_IN ||
	    resp->trans_type == UFSHCI_UPIU_TRANSACTION_CODE_QUERY_RESPONSE))
		return (false);

	if (sc->ia_state == UFSHCI_IA_RESET) {
		sc->ia_state = UFSHCI_IA_WAITING;
		if (ufshci_ia_timing(sc))
			ufshci_ia_start_timer(sc);
	}
	/* The counter stops at IACTH. */
	if (sc->ia_count >= UFSHCIV(UFSHCI_UTRIACR_REG_IACTH, sc->regs.utriacr))
		return (false);
	sc->ia_count++;
	sc->regs.utriacr |= UFSHCIM(UFSHCI_UTRIACR_REG_IASB);
	return (ufshci_ia_reached(sc));
}

static void
pci_ufshci_write_utriacr(struct pci_ufshci_softc *sc, uint32_t value)
{
	const uint32_t params = UFSHCIM(UFSHCI_UTRIACR_REG_IACTH) |
	    UFSHCIM(UFSHCI_UTRIACR_REG_IATOVAL);
	uint32_t written;
	bool reached, timing;

	reached = ufshci_ia_reached(sc);
	timing = ufshci_ia_timing(sc);

	written = UFSHCIM(UFSHCI_UTRIACR_REG_IAEN);
	if (UFSHCIV(UFSHCI_UTRIACR_REG_IAPWEN, value) != 0)
		written |= params;
	sc->regs.utriacr = (sc->regs.utriacr & ~written) | (value & written);
	if (UFSHCIV(UFSHCI_UTRIACR_REG_CTR, value) != 0) {
		sc->ia_state = UFSHCI_IA_RESET;
		sc->ia_count = 0;
		sc->regs.utriacr &= ~UFSHCIM(UFSHCI_UTRIACR_REG_IASB);
	}

	if (ufshci_ia_timing(sc)) {
		if (!timing || (written & params) != 0)
			ufshci_ia_start_timer(sc);
	} else if (timing)
		ufshci_ia_stop_timer(sc);
	if (!reached && ufshci_ia_reached(sc))
		ufshci_raise(sc, UFSHCIM(UFSHCI_IS_REG_UTRCS));
}

static void
pci_ufshci_write_ie(struct pci_ufshci_softc *sc, uint32_t value)
{
	uint32_t enabled;

	value &= UFSHCI_IE_VALID;
	enabled = value & ~sc->regs.ie;
	sc->regs.ie = value;
	/*
	 * Send it also when another cause is pending.  The handler for that
	 * one may have read IS already.
	 */
	if ((sc->regs.is & enabled) != 0)
		pci_ufshci_send_msg(sc);
	pci_ufshci_update_lintr(sc);
}

static void
ufshci_reset_uic_attrs(struct pci_ufshci_softc *sc)
{
	size_t i;

	for (i = 0; i < nitems(ufshci_uic_attrs); i++) {
		sc->uic_attr[i][0] = ufshci_uic_attrs[i].reset;
		sc->uic_attr[i][1] = ufshci_uic_attrs[i].reset;
	}
}

/* Puts the registers and the link attributes in their reset state. */
static void
pci_ufshci_reset(struct pci_ufshci_softc *sc)
{

	if (ufshci_ia_timing(sc))
		ufshci_ia_stop_timer(sc);
	sc->ia_state = UFSHCI_IA_RESET;
	sc->ia_count = 0;
	memset(&sc->regs, 0, sizeof(sc->regs));
	pci_ufshci_init_regs(sc);
	sc->bus_error = false;
	sc->clearing = 0;
	sc->tm_clearing = 0;
	ufshci_reset_uic_attrs(sc);
	pci_ufshci_update_lintr(sc);
}

/*
 * Section 5.3.5.  The registers get their reset values at once, except for HCE,
 * which reads 1 until the reset is complete.  Returns true if it started one.
 */
static bool
pci_ufshci_write_hce(struct pci_ufshci_softc *sc, uint32_t value)
{
	bool enable, enabled;

	enable = UFSHCIV(UFSHCI_HCE_REG_HCE, value) != 0;
	enabled = UFSHCIV(UFSHCI_HCE_REG_HCE, sc->regs.hce) != 0;
	if (enable == enabled)
		return (false);

	if (enable)
		sc->regs.hcs = UFSHCIM(UFSHCI_HCS_REG_UCRDY);
	else {
		pci_ufshci_reset(sc);
		sc->resets |= UFSHCI_RESET_HCE;
	}
	sc->regs.hce = UFSHCIM(UFSHCI_HCE_REG_HCE);
	return (!enable);
}

/*
 * A list that runs is ready while it has a free slot.  A list that was stopped
 * is not ready before its last request has ended, so no slot gets a second one.
 */
static bool
ufshci_list_ready(uint32_t run, uint32_t doorbell, uint32_t slots,
    uint32_t running)
{

	if (run != 0 && doorbell == slots)
		return (false);
	if (run == 0 && running != 0)
		return (false);
	return (true);
}

/* HCS.UTRLRDY and UTMRLRDY, section 5.3.4 */
static void
ufshci_update_ready(struct pci_ufshci_softc *sc)
{

	sc->regs.hcs &= ~UFSHCI_HCS_LISTS_READY;
	if (sc->bus_error || UFSHCIV(UFSHCI_HCS_REG_DP, sc->regs.hcs) == 0)
		return;
	if (ufshci_list_ready(sc->regs.utrlrsr, sc->regs.utrldbr, UINT32_MAX,
	    sc->running))
		sc->regs.hcs |= UFSHCIM(UFSHCI_HCS_REG_UTRLRDY);
	if (ufshci_list_ready(sc->regs.utmrlrsr, sc->regs.utmrldbr,
	    UFSHCI_UTMRL_SLOTS, sc->tm_running))
		sc->regs.hcs |= UFSHCIM(UFSHCI_HCS_REG_UTMRLRDY);
}

/*
 * DME_GET, DME_SET and their PEER forms.  Returns the ConfigResultCode and
 * may add IS bits.
 */
static uint8_t
pci_ufshci_uic_config(struct pci_ufshci_softc *sc, uint8_t opcode,
    uint32_t *is)
{
	uint16_t id;
	size_t i;
	int peer;

	peer = opcode == UFSHCI_DME_PEER_GET || opcode == UFSHCI_DME_PEER_SET;
	if (peer && UFSHCIV(UFSHCI_HCS_REG_DP, sc->regs.hcs) == 0)
		return (UIC_PEER_COMMUNICATION_FAILURE);

	id = UFSHCIV(UFSHCI_UICCMDARG1_REG_MIB_ATTR, sc->regs.ucmdarg1);
	for (i = 0; i < nitems(ufshci_uic_attrs); i++) {
		if (ufshci_uic_attrs[i].id == id)
			break;
	}
	if (i == nitems(ufshci_uic_attrs))
		return (UIC_INVALID_MIB_ATTRIBUTE);

	if (opcode == UFSHCI_DME_GET || opcode == UFSHCI_DME_PEER_GET) {
		sc->regs.ucmdarg3 = sc->uic_attr[i][peer];
		return (UIC_SUCCESS);
	}

	if (!ufshci_uic_attrs[i].writable)
		return (UIC_READ_ONLY_MIB_ATTRIBUTE);
	sc->uic_attr[i][peer] = sc->regs.ucmdarg3;

	/* Writing the local PA_PWRMode changes the power mode, section 7.4. */
	if (id == PA_PWRMode && !peer) {
		sc->regs.hcs &= ~UFSHCIM(UFSHCI_HCS_REG_UPMCRS);
		sc->regs.hcs |= UFSHCIF(UFSHCI_HCS_REG_UPMCRS,
		    UFSHCI_UPMCRS_PWR_LOCAL);
		*is |= UFSHCIM(UFSHCI_IS_REG_UPMS);
	}
	return (UIC_SUCCESS);
}

/*
 * A UIC command completes before the write of UICCMD returns, except for
 * DME_RESET and DME_ENDPOINTRESET.  Returns true if it started one of these.
 */
static bool
pci_ufshci_uic_cmd(struct pci_ufshci_softc *sc, uint32_t value)
{
	uint32_t is;
	uint8_t opcode, result;

	if (UFSHCIV(UFSHCI_HCS_REG_UCRDY, sc->regs.hcs) == 0)
		return (false);

	opcode = UFSHCIV(UFSHCI_UICCMD_REG_CMDOP, value);
	sc->regs.uiccmd = opcode;
	is = UFSHCIM(UFSHCI_IS_REG_UCCS);
	result = UIC_SUCCESS;

	switch (opcode) {
	case UFSHCI_DME_GET:
	case UFSHCI_DME_SET:
	case UFSHCI_DME_PEER_GET:
	case UFSHCI_DME_PEER_SET:
		result = pci_ufshci_uic_config(sc, opcode, &is);
		break;
	case UFSHCI_DME_LINK_STARTUP:
		sc->regs.hcs |= UFSHCIM(UFSHCI_HCS_REG_DP);
		break;
	case UFSHCI_DME_RESET:
	case UFSHCI_DME_ENDPOINT_RESET:
		sc->regs.hcs &= ~UFSHCIM(UFSHCI_HCS_REG_UCRDY);
		sc->resets |= opcode == UFSHCI_DME_RESET ?
		    UFSHCI_RESET_UNIPRO : UFSHCI_RESET_ENDPOINT;
		return (true);
	case UFSHCI_DME_HIBERNATE_ENTER:
	case UFSHCI_DME_HIBERNATE_EXIT:
		sc->regs.hcs &= ~UFSHCIM(UFSHCI_HCS_REG_UPMCRS);
		sc->regs.hcs |= UFSHCIF(UFSHCI_HCS_REG_UPMCRS,
		    UFSHCI_UPMCRS_PWR_LOCAL);
		is |= opcode == UFSHCI_DME_HIBERNATE_ENTER ?
		    UFSHCIM(UFSHCI_IS_REG_UHES) :
		    UFSHCIM(UFSHCI_IS_REG_UHXS);
		break;
	case UFSHCI_DME_ENABLE:
		break;
	case UFSHCI_DME_POWER_ON:
	case UFSHCI_DME_POWER_OFF:
	case UFSHCI_DME_TEST_MODE:
	default:
		result = UIC_FAILURE;
		break;
	}

	sc->regs.ucmdarg2 &= ~UFSHCIM(UFSHCI_UICCMDARG2_REG_ERROR_CODE);
	sc->regs.ucmdarg2 |= result;
	ufshci_raise(sc, is);
	return (false);
}

void
ufshci_dev_enter(struct pci_ufshci_softc *sc)
{

	pthread_mutex_lock(&sc->mtx);
	sc->threads++;
	pthread_mutex_unlock(&sc->mtx);
}

/*
 * Called with the lock held, when the device is reset.  A UIC command leaves
 * the lists running, but they need the link before they are ready again.
 */
static void
ufshci_finish_reset(struct pci_ufshci_softc *sc)
{
	uint32_t is;

	if ((sc->resets & UFSHCI_RESET_HCE) != 0)
		sc->regs.hce = 0;
	else {
		ufshci_reset_uic_attrs(sc);
		sc->regs.hcs &= ~UFSHCIM(UFSHCI_HCS_REG_DP);
		sc->regs.hcs |= UFSHCIM(UFSHCI_HCS_REG_UCRDY);
		ufshci_update_ready(sc);
		sc->regs.ucmdarg2 &= ~UFSHCIM(UFSHCI_UICCMDARG2_REG_ERROR_CODE);
		is = UFSHCIM(UFSHCI_IS_REG_UCCS);
		/* The device drops the link and starts it, UFS 2.2 7.1.3. */
		if ((sc->resets & UFSHCI_RESET_ENDPOINT) != 0)
			is |= UFSHCIM(UFSHCI_IS_REG_ULLS) |
			    UFSHCIM(UFSHCI_IS_REG_ULSS);
		ufshci_raise(sc, is);
	}
	sc->resets = 0;
}

/*
 * A slot stops running only in a thread that is in the device layer, so the
 * last thread that leaves sees that all requests have ended.
 */
void
ufshci_dev_leave(struct pci_ufshci_softc *sc)
{
	enum ufs_reset kind;

	pthread_mutex_lock(&sc->mtx);
	if (sc->resets != 0 && sc->threads == 1 && sc->running == 0 &&
	    sc->tm_running == 0) {
		kind = (sc->resets & UFSHCI_RESET_ENDPOINT) != 0 ?
		    UFS_RESET_ENDPOINT : UFS_RESET_WARM;
		pthread_mutex_unlock(&sc->mtx);
		ufs_dev_reset(sc->dev, kind);
		pthread_mutex_lock(&sc->mtx);
		/*
		 * A thread that wrote HCE = 0 since then may still be there.
		 * It finishes both resets.
		 */
		if (sc->threads == 1)
			ufshci_finish_reset(sc);
	}
	sc->threads--;
	pthread_mutex_unlock(&sc->mtx);
}

/*
 * Reports a guest address that cannot be used, section 8.2.1.  The lists stay
 * stopped until an HCE reset.  Called with the lock held, and not for a request
 * that was dropped.
 */
static void
ufshci_stop_lists(struct pci_ufshci_softc *sc)
{

	sc->bus_error = true;
	sc->regs.utrlrsr = 0;
	sc->regs.utmrlrsr = 0;
	sc->regs.hcs &= ~UFSHCI_HCS_LISTS_READY;
	ufshci_raise(sc, UFSHCIM(UFSHCI_IS_REG_SBFES));
}

/* Whether the guest gave up a running slot.  Called with the lock held. */
static bool
ufshci_dropped(const struct pci_ufshci_softc *sc, uint32_t bit)
{

	return (sc->resets != 0 || (sc->clearing & bit) != 0);
}

/* A bus error of the transfer request with this slot bit */
static void
ufshci_bus_error(struct pci_ufshci_softc *sc, uint32_t bit)
{

	pthread_mutex_lock(&sc->mtx);
	if (!ufshci_dropped(sc, bit))
		ufshci_stop_lists(sc);
	pthread_mutex_unlock(&sc->mtx);
}

static uint32_t
ufshci_task_bit(const struct pci_ufshci_softc *sc, const struct ufs_task *t)
{

	return (1u << (t - sc->tasks));
}

bool
ufshci_task_dropped(struct pci_ufshci_softc *sc, const struct ufs_task *t)
{
	bool dropped;

	pthread_mutex_lock(&sc->mtx);
	dropped = ufshci_dropped(sc, ufshci_task_bit(sc, t));
	pthread_mutex_unlock(&sc->mtx);
	return (dropped);
}

/* Gives slots back to the guest, section 5.4.6.  Called with the lock held. */
static void
ufshci_free_slots(struct pci_ufshci_softc *sc, uint32_t slots)
{

	sc->regs.utrldbr &= ~slots;
	sc->regs.utrlcnr |= slots;
}

static uint64_t
ufshci_task_ucd(const struct ufs_task *t)
{

	return ((uint64_t)t->utrd.utp_command_descriptor_base_address_upper <<
	    32 | (t->utrd.utp_command_descriptor_base_address &
	    UFSHCI_UCD_BASE_MASK));
}

/*
 * The only way a running task ends.  Without an answer (UFS_OUT_ABORTED, a
 * bus error, a reset) the UTRLDBR bit stays set until the guest clears it.
 */
void
ufshci_task_done(struct pci_ufshci_softc *sc, struct ufs_task *t)
{
	enum ufs_outcome outcome;
	uint32_t bit;
	void *resp;
	bool ia_due;
	uint8_t ocs;

	outcome = t->outcome;
	ocs = UFSHCI_UTR_OCS_SUCCESS;
	bit = ufshci_task_bit(sc, t);

	pthread_mutex_lock(&sc->mtx);
	if (ufshci_dropped(sc, bit))
		outcome = UFS_OUT_ABORTED;
	pthread_mutex_unlock(&sc->mtx);

	if (outcome == UFS_OUT_OCS)
		ocs = t->ocs;
	else if (outcome == UFS_OUT_RESPONSE &&
	    t->resp_len > t->utrd.response_upiu_length * 4)
		ocs = UFSHCI_UTR_OCS_MISMATCH_RESPONSE_UPIU_SIZE;
	else if (outcome == UFS_OUT_RESPONSE) {
		/* The request UPIU was mapped, so the sum cannot wrap. */
		resp = vm_map_gpa(sc->pi->pi_vmctx, ufshci_task_ucd(t) +
		    t->utrd.response_upiu_offset * 4, t->resp_len);
		if (resp != NULL)
			memcpy(resp, t->resp, t->resp_len);
		else {
			ufshci_bus_error(sc, bit);
			outcome = UFS_OUT_ABORTED;
		}
	}

	if (outcome != UFS_OUT_ABORTED) {
		t->guest_utrd->overall_command_status = ocs;
		/* The guest reads both after it sees the registers change. */
		atomic_thread_fence_rel();
	}

	pthread_mutex_lock(&sc->mtx);
	sc->running &= ~bit;
	if ((sc->clearing & bit) != 0) {
		sc->clearing &= ~bit;
		ufshci_free_slots(sc, bit);
	} else if (sc->resets == 0 && outcome != UFS_OUT_ABORTED) {
		ufshci_free_slots(sc, bit);
		/* Sections 5.3.1 and 7.2.3 */
		ia_due = ufshci_ia_complete(sc, t);
		if (t->utrd.interrupt != 0 || ocs != UFSHCI_UTR_OCS_SUCCESS ||
		    ia_due)
			ufshci_raise(sc, UFSHCIM(UFSHCI_IS_REG_UTRCS));
	}
	ufshci_update_ready(sc);
	pthread_mutex_unlock(&sc->mtx);
}

static uint32_t
ufshci_tm_bit(const struct pci_ufshci_softc *sc, const struct ufs_tm *tm)
{

	return (1u << (tm - sc->tms));
}

/* As ufshci_dropped(), for a task management request */
static bool
ufshci_tm_dropped(const struct pci_ufshci_softc *sc, uint32_t bit)
{

	return (sc->resets != 0 || (sc->tm_clearing & bit) != 0);
}

/*
 * The only way a task management request ends.  Without a descriptor there is
 * no answer, and the UTMRLDBR bit stays set.
 */
void
ufshci_tm_done(struct pci_ufshci_softc *sc, struct ufs_tm *tm)
{
	struct ufshci_utp_task_mgmt_req_desc *utmrd = tm->guest_utmrd;
	const uint32_t bit = ufshci_tm_bit(sc, tm);

	pthread_mutex_lock(&sc->mtx);
	sc->tm_running &= ~bit;
	if ((sc->tm_clearing & bit) != 0) {
		sc->tm_clearing &= ~bit;
		sc->regs.utmrldbr &= ~bit;
	} else if (sc->resets == 0 && utmrd != NULL) {
		memcpy(utmrd->response_upiu, tm->resp, sizeof(tm->resp));
		utmrd->overall_command_status = UFSHCI_UTMR_OCS_SUCCESS;
		atomic_thread_fence_rel();
		sc->regs.utmrldbr &= ~bit;
		if (tm->interrupt)
			ufshci_raise(sc, UFSHCIM(UFSHCI_IS_REG_UTMRCS));
	}
	ufshci_update_ready(sc);
	pthread_mutex_unlock(&sc->mtx);
}

/* Maps the PRDT or data of a task.  Returns NULL after handling a bus error. */
static void *
ufshci_task_map(struct pci_ufshci_softc *sc, const struct ufs_task *t,
    uint64_t gpa, size_t len)
{
	void *addr;

	addr = vm_map_gpa(sc->pi->pi_vmctx, gpa, len);
	if (addr == NULL)
		ufshci_bus_error(sc, ufshci_task_bit(sc, t));
	return (addr);
}

/* Section 6.1.2.  An invalid entry gets a length of 0. */
static struct ufs_seg
ufshci_decode_prdt(const struct ufs_task *t, int index,
    const struct ufshci_prdt_entry *entry)
{
	struct ufs_seg seg;

	seg.addr = (uint64_t)entry->data_base_address_upper << 32 |
	    entry->data_base_address;
	/*
	 * Bits 1:0 shall be 11b.  The standard does not say what a controller
	 * does with other values.
	 */
	if (!t->prdt_2dw)
		seg.len = ((entry->data_byte_count & UFSHCI_PRDT_DBC_MASK) |
		    UFSHCI_PRDT_DBC_LOW_BITS) + 1;
	else if (index == t->utrd.prdt_length - 1)
		seg.len = (t->utrd.last_data_byte_count + 1) * 4;
	else if (t->utrd.common_data_size <= UFSHCI_CDS_MAX)
		seg.len = t->utrd.common_data_size * UFSHCI_CDS_UNIT;
	else
		seg.len = 0;

	/* Bit 0 of the address marks a hash entry, which needs CAP.CS. */
	if (seg.addr % 4 != 0)
		seg.len = 0;
	return (seg);
}

/*
 * Fills up segs[] with the next PRDT entries.  Every entry is read only once,
 * because the guest can change it at any time.
 */
static enum ufs_xfer
ufshci_task_read_prdt(struct pci_ufshci_softc *sc, struct ufs_task *t)
{
	struct ufshci_prdt_entry entry;
	const uint8_t *prdt;
	size_t size;
	int n;

	memmove(t->segs, &t->segs[t->seg], t->nsegs * sizeof(t->segs[0]));
	t->seg = 0;
	n = MIN(t->utrd.prdt_length - t->prdt_next,
	    BLOCKIF_IOV_MAX - t->nsegs);
	if (n == 0)
		return (UFS_XFER_OK);

	size = t->prdt_2dw ? UFSHCI_PRDT_2DW_SIZE : sizeof(entry);
	/* The request UPIU was mapped, so the sum cannot wrap. */
	prdt = ufshci_task_map(sc, t, ufshci_task_ucd(t) +
	    t->utrd.prdt_offset * 4 + t->prdt_next * size, n * size);
	if (prdt == NULL)
		return (UFS_XFER_BUS_ERROR);
	for (; n > 0; n--, prdt += size) {
		memcpy(&entry, prdt, size);
		t->segs[t->nsegs++] = ufshci_decode_prdt(t, t->prdt_next++,
		    &entry);
	}
	return (UFS_XFER_OK);
}

/*
 * Maps at most max bytes of the first entry in segs[] and advances the
 * position past them.
 */
static enum ufs_xfer
ufshci_task_advance(struct pci_ufshci_softc *sc, struct ufs_task *t, size_t max,
    struct iovec *iov)
{
	struct ufs_seg *seg = &t->segs[t->seg];

	if (seg->len == 0)
		return (UFS_XFER_BAD_PRDT);
	iov->iov_len = MIN(max, seg->len);
	iov->iov_base = ufshci_task_map(sc, t, seg->addr, iov->iov_len);
	if (iov->iov_base == NULL)
		return (UFS_XFER_BUS_ERROR);

	seg->addr += iov->iov_len;
	seg->len -= iov->iov_len;
	if (seg->len == 0) {
		t->seg++;
		t->nsegs--;
	}
	return (UFS_XFER_OK);
}

enum ufs_xfer
ufshci_task_iov(struct pci_ufshci_softc *sc, struct ufs_task *t, size_t want,
    struct iovec *iov, int *iovcnt, size_t *len)
{
	enum ufs_xfer error;
	size_t done, total;
	int i;

	*iovcnt = 0;
	*len = 0;
	error = ufshci_task_read_prdt(sc, t);
	if (error != UFS_XFER_OK)
		return (error);

	total = 0;
	for (i = 0; i < t->nsegs && total < want; i++) {
		if (t->segs[i].len == 0)
			return (UFS_XFER_BAD_PRDT);
		total += t->segs[i].len;
	}
	if (total < want && t->prdt_next == t->utrd.prdt_length)
		return (UFS_XFER_SHORT);

	total = rounddown2(MIN(total, want), UFS_BLOCK_SIZE);
	i = 0;
	for (done = 0; done < total; done += iov[i++].iov_len) {
		error = ufshci_task_advance(sc, t, total - done, &iov[i]);
		if (error != UFS_XFER_OK)
			return (error);
	}
	*iovcnt = i;
	*len = total;
	return (UFS_XFER_OK);
}

enum ufs_xfer
ufshci_task_copy(struct pci_ufshci_softc *sc, struct ufs_task *t, void *buf,
    size_t len, bool to_guest)
{
	struct iovec iov;
	enum ufs_xfer error;
	uint8_t *p;

	for (p = buf; len > 0; p += iov.iov_len, len -= iov.iov_len) {
		if (t->nsegs == 0) {
			error = ufshci_task_read_prdt(sc, t);
			if (error != UFS_XFER_OK)
				return (error);
			if (t->nsegs == 0)
				return (UFS_XFER_SHORT);
		}
		error = ufshci_task_advance(sc, t, len, &iov);
		if (error != UFS_XFER_OK)
			return (error);
		if (to_guest)
			memcpy(iov.iov_base, p, iov.iov_len);
		else
			memcpy(p, iov.iov_base, iov.iov_len);
	}
	return (UFS_XFER_OK);
}

/*
 * Copies the request UPIU with its data segment, as far as req[] can hold it,
 * and clears the rest of req[].  Returns false when it is not in guest memory.
 */
static bool
pci_ufshci_fetch_upiu(struct pci_ufshci_softc *sc, struct ufs_task *t)
{
	const struct ufshci_upiu_header *header = (const void *)t->req;
	const uint8_t *upiu;
	size_t len;

	memset(t->req, 0, sizeof(t->req));
	upiu = vm_map_gpa(sc->pi->pi_vmctx, ufshci_task_ucd(t), UFS_UPIU_SIZE);
	if (upiu == NULL)
		return (false);
	memcpy(t->req, upiu, UFS_UPIU_SIZE);

	len = MIN(UFS_UPIU_SIZE + be16toh(header->data_segment_length),
	    sizeof(t->req));
	upiu = vm_map_gpa(sc->pi->pi_vmctx, ufshci_task_ucd(t), len);
	if (upiu == NULL)
		return (false);
	memcpy(t->req + UFS_UPIU_SIZE, upiu + UFS_UPIU_SIZE,
	    len - UFS_UPIU_SIZE);
	return (true);
}

/* Fetches the request of a slot that was accepted and runs it. */
static void
pci_ufshci_start_slot(struct pci_ufshci_softc *sc, int slot)
{
	struct ufs_task *t = &sc->tasks[slot];
	uint64_t utrl;
	uint32_t bit;
	bool dropped;

	bit = ufshci_task_bit(sc, t);
	pthread_mutex_lock(&sc->mtx);
	utrl = (uint64_t)sc->regs.utrlbau << 32 | sc->regs.utrlba;
	dropped = ufshci_dropped(sc, bit);
	/* The guest must not change it while a request runs, section 5.9.1. */
	t->prdt_2dw = (sc->regs.config & UFSHCI_CONFIG_2DWPRDTEN) != 0;
	pthread_mutex_unlock(&sc->mtx);
	t->prdt_next = 0;
	t->seg = 0;
	t->nsegs = 0;

	/* What the task ends with when it is not handed to the device. */
	t->outcome = UFS_OUT_ABORTED;
	if (dropped) {
		ufshci_task_done(sc, t);
		return;
	}

	t->guest_utrd = vm_map_gpa(sc->pi->pi_vmctx,
	    utrl + slot * sizeof(t->utrd), sizeof(t->utrd));
	if (t->guest_utrd == NULL) {
		ufshci_bus_error(sc, bit);
		ufshci_task_done(sc, t);
		return;
	}
	memcpy(&t->utrd, t->guest_utrd, sizeof(t->utrd));

	if (t->utrd.command_type != UFSHCI_COMMAND_TYPE_UFS_STORAGE) {
		t->outcome = UFS_OUT_OCS;
		t->ocs = UFSHCI_UTR_OCS_INVALID_COMMAND_TABLE_ATTRIBUTES;
		ufshci_task_done(sc, t);
		return;
	}
	if (!pci_ufshci_fetch_upiu(sc, t)) {
		ufshci_bus_error(sc, bit);
		ufshci_task_done(sc, t);
		return;
	}
	ufs_dev_submit(sc->dev, t);
}

/* The same for the task management request list, section 6.3.1 */
static void
pci_ufshci_start_tm(struct pci_ufshci_softc *sc, int slot)
{
	struct ufs_tm *tm = &sc->tms[slot];
	struct ufshci_utp_task_mgmt_req_desc *utmrd;
	const uint32_t bit = ufshci_tm_bit(sc, tm);
	uint64_t utmrl;
	bool dropped;

	pthread_mutex_lock(&sc->mtx);
	utmrl = (uint64_t)sc->regs.utmrlbau << 32 | sc->regs.utmrlba;
	dropped = ufshci_tm_dropped(sc, bit);
	pthread_mutex_unlock(&sc->mtx);

	tm->guest_utmrd = NULL;
	if (dropped) {
		ufshci_tm_done(sc, tm);
		return;
	}
	utmrd = vm_map_gpa(sc->pi->pi_vmctx, utmrl + slot * sizeof(*utmrd),
	    sizeof(*utmrd));
	if (utmrd == NULL) {
		pthread_mutex_lock(&sc->mtx);
		if (!ufshci_tm_dropped(sc, bit))
			ufshci_stop_lists(sc);
		pthread_mutex_unlock(&sc->mtx);
		ufshci_tm_done(sc, tm);
		return;
	}
	tm->guest_utmrd = utmrd;
	tm->interrupt = utmrd->interrupt != 0;
	memcpy(tm->req, utmrd->request_upiu, sizeof(tm->req));
	ufs_dev_task_mgmt(sc->dev, tm);
}

/*
 * A request that is sent during a reset or without a link is lost.  Its
 * doorbell bit stays set, and DME_LINKSTARTUP does not send it again.
 */
static bool
ufshci_can_send(const struct pci_ufshci_softc *sc)
{

	return (sc->resets == 0 &&
	    UFSHCIV(UFSHCI_HCS_REG_DP, sc->regs.hcs) != 0);
}

/* Returns the slots that a write of UTRLDBR hands to the controller. */
static uint32_t
pci_ufshci_accept_slots(struct pci_ufshci_softc *sc, uint32_t value)
{
	uint32_t slots;

	if (sc->regs.utrlrsr == 0)
		return (0);
	slots = value & ~(sc->regs.utrldbr | sc->running);
	sc->regs.utrldbr |= slots;
	if (!ufshci_can_send(sc))
		return (0);
	sc->running |= slots;
	return (slots);
}

/* The same for UTMRLDBR, section 5.5.3 */
static uint32_t
pci_ufshci_accept_tms(struct pci_ufshci_softc *sc, uint32_t value)
{
	uint32_t slots;

	if (sc->regs.utmrlrsr == 0)
		return (0);
	slots = value & UFSHCI_UTMRL_SLOTS &
	    ~(sc->regs.utmrldbr | sc->tm_running);
	sc->regs.utmrldbr |= slots;
	if (!ufshci_can_send(sc))
		return (0);
	sc->tm_running |= slots;
	return (slots);
}

/*
 * Section 5.4.4.  Host I/O may use the memory of a request that runs, so its
 * bit stays set until it has ended.  Returns true if there is such a request.
 */
static bool
pci_ufshci_write_utrlclr(struct pci_ufshci_softc *sc, uint32_t value)
{
	uint32_t slots;

	if (sc->regs.utrlrsr == 0)
		return (false);
	slots = ~value & sc->regs.utrldbr;
	ufshci_free_slots(sc, slots & ~sc->running);
	slots &= sc->running & ~sc->clearing;
	sc->clearing |= slots;
	return (slots != 0);
}

/* The same for UTMRLCLR, section 5.5.4.  The device goes on with a request. */
static void
pci_ufshci_write_utmrlclr(struct pci_ufshci_softc *sc, uint32_t value)
{
	uint32_t slots;

	if (sc->regs.utmrlrsr == 0)
		return;
	slots = ~value & sc->regs.utmrldbr;
	sc->regs.utmrldbr &= ~slots | sc->tm_running;
	sc->tm_clearing |= slots & sc->tm_running;
}

static void
pci_ufshci_write_utrlrsr(struct pci_ufshci_softc *sc, uint32_t value)
{

	value &= UFSHCI_RUN_STOP;
	if (value == sc->regs.utrlrsr ||
	    (value != 0 && UFSHCIV(UFSHCI_HCS_REG_UTRLRDY, sc->regs.hcs) == 0))
		return;
	/* Requests that run are still answered after a stop. */
	if (value != 0)
		sc->regs.utrlcnr = 0;
	else
		sc->regs.utrldbr = 0;
	sc->regs.utrlrsr = value;
}

static void
pci_ufshci_write_utmrlrsr(struct pci_ufshci_softc *sc, uint32_t value)
{

	value &= UFSHCI_RUN_STOP;
	if (value == sc->regs.utmrlrsr ||
	    (value != 0 && UFSHCIV(UFSHCI_HCS_REG_UTMRLRDY, sc->regs.hcs) == 0))
		return;
	if (value == 0)
		sc->regs.utmrldbr = 0;
	sc->regs.utmrlrsr = value;
}

/* 8 bytes come as two accesses of 4.  Shorter ones are not supported. */
static bool
pci_ufshci_reg_valid(uint64_t offset, int size)
{

	return (size == 4 && offset % 4 == 0 &&
	    offset < sizeof(struct ufshci_registers));
}

static void
pci_ufshci_reg_write(struct pci_ufshci_softc *sc, uint64_t offset,
    uint32_t value)
{
	uint32_t slots, tms;
	int slot;
	bool cancel;

	slots = 0;
	tms = 0;
	cancel = false;
	pthread_mutex_lock(&sc->mtx);
	if ((sc->resets & UFSHCI_RESET_HCE) != 0) {
		/* The registers keep their reset values. */
		pthread_mutex_unlock(&sc->mtx);
		return;
	}
	switch (offset) {
	case offsetof(struct ufshci_registers, is):
		/* Write 1 to clear */
		sc->regs.is &= ~value;
		pci_ufshci_update_lintr(sc);
		break;
	case offsetof(struct ufshci_registers, ie):
		pci_ufshci_write_ie(sc, value);
		break;
	case offsetof(struct ufshci_registers, hce):
		cancel = pci_ufshci_write_hce(sc, value);
		break;
	case offsetof(struct ufshci_registers, utriacr):
		pci_ufshci_write_utriacr(sc, value);
		break;
	case offsetof(struct ufshci_registers, utrlba):
		sc->regs.utrlba = value & UFSHCI_LIST_BASE_MASK;
		break;
	case offsetof(struct ufshci_registers, utrlbau):
		sc->regs.utrlbau = value;
		break;
	case offsetof(struct ufshci_registers, utrldbr):
		slots = pci_ufshci_accept_slots(sc, value);
		break;
	case offsetof(struct ufshci_registers, utrlclr):
		cancel = pci_ufshci_write_utrlclr(sc, value);
		break;
	case offsetof(struct ufshci_registers, utrlrsr):
		pci_ufshci_write_utrlrsr(sc, value);
		break;
	case offsetof(struct ufshci_registers, utrlcnr):
		/* Write 1 to clear */
		sc->regs.utrlcnr &= ~value;
		break;
	case offsetof(struct ufshci_registers, utmrlba):
		sc->regs.utmrlba = value & UFSHCI_LIST_BASE_MASK;
		break;
	case offsetof(struct ufshci_registers, utmrlbau):
		sc->regs.utmrlbau = value;
		break;
	case offsetof(struct ufshci_registers, utmrldbr):
		tms = pci_ufshci_accept_tms(sc, value);
		break;
	case offsetof(struct ufshci_registers, utmrlclr):
		pci_ufshci_write_utmrlclr(sc, value);
		break;
	case offsetof(struct ufshci_registers, utmrlrsr):
		pci_ufshci_write_utmrlrsr(sc, value);
		break;
	case offsetof(struct ufshci_registers, uiccmd):
		cancel = pci_ufshci_uic_cmd(sc, value);
		break;
	case offsetof(struct ufshci_registers, ucmdarg1):
		sc->regs.ucmdarg1 = value;
		break;
	case offsetof(struct ufshci_registers, ucmdarg2):
		sc->regs.ucmdarg2 = value;
		break;
	case offsetof(struct ufshci_registers, ucmdarg3):
		sc->regs.ucmdarg3 = value;
		break;
	case offsetof(struct ufshci_registers, ahit):
		sc->regs.ahit = value & (UFSHCIM(UFSHCI_AHIT_REG_AH8ITV) |
		    UFSHCIM(UFSHCI_AHIT_REG_TS));
		break;
	case offsetof(struct ufshci_registers, config):
		sc->regs.config = value & UFSHCI_CONFIG_2DWPRDTEN;
		break;
	default:
		break;
	}
	ufshci_update_ready(sc);
	if (!cancel && slots == 0 && tms == 0) {
		pthread_mutex_unlock(&sc->mtx);
		return;
	}
	sc->threads++;
	pthread_mutex_unlock(&sc->mtx);

	if (cancel)
		ufs_dev_cancel(sc->dev);
	/* The lowest slot goes first, section 7.5.1. */
	while (slots != 0) {
		slot = ffs(slots) - 1;
		slots &= slots - 1;
		pci_ufshci_start_slot(sc, slot);
	}
	while (tms != 0) {
		slot = ffs(tms) - 1;
		tms &= tms - 1;
		pci_ufshci_start_tm(sc, slot);
	}
	ufshci_dev_leave(sc);
}

static uint32_t
pci_ufshci_reg_read(struct pci_ufshci_softc *sc, uint64_t offset)
{
	uint32_t value;

	pthread_mutex_lock(&sc->mtx);
	value = *(const uint32_t *)(const void *)
	    ((const uint8_t *)&sc->regs + offset);
	pthread_mutex_unlock(&sc->mtx);
	return (value);
}

static void
pci_ufshci_write(struct pci_devinst *pi, int baridx, uint64_t offset, int size,
    uint64_t value)
{
	struct pci_ufshci_softc *sc = pi->pi_arg;

	if (baridx == pci_msix_table_bar(pi) ||
	    baridx == pci_msix_pba_bar(pi)) {
		pci_emul_msix_twrite(pi, offset, size, value);
		return;
	}

	if (baridx == UFSHCI_REG_BAR && pci_ufshci_reg_valid(offset, size))
		pci_ufshci_reg_write(sc, offset, value);
}

static uint64_t
pci_ufshci_read(struct pci_devinst *pi, int baridx, uint64_t offset, int size)
{
	struct pci_ufshci_softc *sc = pi->pi_arg;

	if (baridx == pci_msix_table_bar(pi) ||
	    baridx == pci_msix_pba_bar(pi))
		return (pci_emul_msix_tread(pi, offset, size));

	if (baridx == UFSHCI_REG_BAR && pci_ufshci_reg_valid(offset, size))
		return (pci_ufshci_reg_read(sc, offset));
	return (0);
}

struct pci_devinst *
ufshci_devinst(struct pci_ufshci_softc *sc)
{

	return (sc->pi);
}

/*
 * The path and the options of "bhyve -s" belong to LU 0, except those of the
 * device.
 */
static int
pci_ufshci_legacy_config(nvlist_t *nvl, const char *opts)
{
	nvlist_t *lun_nvl;
	const char *name;
	size_t i;
	int error;

	if (opts == NULL)
		return (0);
	lun_nvl = create_relative_config_node(nvl, "lun.0");
	if (lun_nvl == NULL)
		return (-1);
	error = blockif_legacy_config(lun_nvl, opts);
	if (error != 0)
		return (error);
	for (i = 0; i < nitems(pci_ufshci_config_options); i++) {
		name = pci_ufshci_config_options[i].name;
		if (!nvlist_exists_string(lun_nvl, name))
			continue;
		set_config_value_node(nvl, name,
		    nvlist_get_string(lun_nvl, name));
		nvlist_free_string(lun_nvl, name);
	}
	return (0);
}

/* Without "ser" the serial number depends on the VM and the PCI location. */
static void
pci_ufshci_default_serial(struct pci_devinst *pi, nvlist_t *nvl)
{
	MD5_CTX ctx;
	uint8_t digest[MD5_DIGEST_LENGTH];
	char buf[32];
	const char *name;

	if (get_config_value_node(nvl, "ser") != NULL)
		return;
	name = get_config_value("name");
	snprintf(buf, sizeof(buf), "%d:%d:%d", pi->pi_bus, pi->pi_slot,
	    pi->pi_func);
	MD5Init(&ctx);
	MD5Update(&ctx, name, strlen(name));
	MD5Update(&ctx, buf, strlen(buf));
	MD5Final(digest, &ctx);
	snprintf(buf, sizeof(buf), "BHYVE-%02X%02X-%02X%02X-%02X%02X",
	    digest[0], digest[1], digest[2], digest[3], digest[4], digest[5]);
	set_config_value_node(nvl, "ser", buf);
}

static int
pci_ufshci_init(struct pci_devinst *pi, nvlist_t *nvl)
{
	struct pci_ufshci_softc *sc;
	uint8_t *bounce;
	int i;

	sc = calloc(1, sizeof(*sc));
	bounce = calloc(UFSHCI_NUTRS, UFS_BLOCK_SIZE);
	if (sc == NULL || bounce == NULL) {
		free(bounce);
		free(sc);
		return (-1);
	}
	for (i = 0; i < UFSHCI_NUTRS; i++)
		sc->tasks[i].bounce = bounce + i * UFS_BLOCK_SIZE;
	sc->pi = pi;
	pi->pi_arg = sc;
	pthread_mutex_init(&sc->mtx, NULL);
	/* The reset drives INTx, so it needs the pin. */
	pci_lintr_request(pi);
	pci_ufshci_reset(sc);

	pci_set_cfgdata16(pi, PCIR_VENDOR, pci_config_read_reg(NULL, nvl,
	    PCIR_VENDOR, 2, UFSHCI_PCI_VENDOR));
	pci_set_cfgdata16(pi, PCIR_DEVICE, pci_config_read_reg(NULL, nvl,
	    PCIR_DEVICE, 2, UFSHCI_PCI_DEVICE));
	pci_set_cfgdata8(pi, PCIR_CLASS, PCIC_STORAGE);
	pci_set_cfgdata8(pi, PCIR_SUBCLASS, PCIS_STORAGE_UFS);
	pci_set_cfgdata8(pi, PCIR_PROGIF, PCIP_STORAGE_UFS_UFSHCI_1_0);

	pci_emul_alloc_bar(pi, UFSHCI_REG_BAR, PCIBAR_MEM64,
	    UFSHCI_REG_BAR_SIZE);
	if (pci_emul_add_msixcap(pi, 1, UFSHCI_MSIX_BAR) != 0 ||
	    pci_emul_add_msicap(pi, 1) != 0)
		goto fail;

	pci_ufshci_default_serial(pi, nvl);

	sc->ia_timer = mevent_add_disabled(UFSHCI_IA_IDLE_MSEC, EVF_TIMER,
	    ufshci_ia_timeout, sc);
	if (sc->ia_timer == NULL) {
		EPRINTLN("ufshci: cannot create the aggregation timer");
		goto fail;
	}

	sc->dev = ufs_dev_create(sc, nvl);
	if (sc->dev == NULL)
		goto fail;
	return (0);

fail:
	if (sc->ia_timer != NULL)
		mevent_delete(sc->ia_timer);
	pthread_mutex_destroy(&sc->mtx);
	free(bounce);
	free(sc);
	return (-1);
}

static const struct pci_devemu pci_de_ufshci = {
	.pe_emu =	"ufshci",
	.pe_init =	pci_ufshci_init,
	.pe_legacy_config = pci_ufshci_legacy_config,
	.pe_barwrite =	pci_ufshci_write,
	.pe_barread =	pci_ufshci_read,
};
PCI_EMUL_SET(pci_de_ufshci);
