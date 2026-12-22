/*-
 * Copyright (c) 2026 Samsung Electronics Co., Ltd.
 * Written by Jaeyoon Choi
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * UFS host controller (UFSHCI 4.1) emulation: PCI interface, registers, UIC
 * commands and interrupts.
 */

#include <sys/param.h>
#include <sys/linker_set.h>

#include <dev/ufshci/ufshci_reg.h>

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "config_schema.h"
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
	pthread_mutex_t		mtx;	/* controller lock */
	struct ufshci_registers	regs;
	/* Attribute values: local and peer */
	uint32_t		uic_attr[nitems(ufshci_uic_attrs)][2];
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

/* Puts the registers and the link attributes in their reset state. */
static void
pci_ufshci_reset(struct pci_ufshci_softc *sc)
{
	size_t i;

	memset(&sc->regs, 0, sizeof(sc->regs));
	pci_ufshci_init_regs(sc);
	for (i = 0; i < nitems(ufshci_uic_attrs); i++) {
		sc->uic_attr[i][0] = ufshci_uic_attrs[i].reset;
		sc->uic_attr[i][1] = ufshci_uic_attrs[i].reset;
	}
	pci_ufshci_update_lintr(sc);
}

static void
pci_ufshci_write_hce(struct pci_ufshci_softc *sc, uint32_t value)
{
	bool enable, enabled;

	enable = UFSHCIV(UFSHCI_HCE_REG_HCE, value) != 0;
	enabled = UFSHCIV(UFSHCI_HCE_REG_HCE, sc->regs.hce) != 0;
	if (enable == enabled)
		return;

	if (enable) {
		sc->regs.hce = UFSHCIM(UFSHCI_HCE_REG_HCE);
		sc->regs.hcs = UFSHCIM(UFSHCI_HCS_REG_UCRDY);
	} else
		pci_ufshci_reset(sc);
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

/* A UIC command completes before the write of UICCMD returns. */
static void
pci_ufshci_uic_cmd(struct pci_ufshci_softc *sc, uint32_t value)
{
	uint32_t is;
	uint8_t opcode, result;

	if (UFSHCIV(UFSHCI_HCS_REG_UCRDY, sc->regs.hcs) == 0)
		return;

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
		sc->regs.hcs |= UFSHCIM(UFSHCI_HCS_REG_DP) |
		    UFSHCIM(UFSHCI_HCS_REG_UTRLRDY) |
		    UFSHCIM(UFSHCI_HCS_REG_UTMRLRDY);
		break;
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
	case UFSHCI_DME_RESET:
	case UFSHCI_DME_ENDPOINT_RESET:
	case UFSHCI_DME_TEST_MODE:
	default:
		result = UIC_FAILURE;
		break;
	}

	sc->regs.ucmdarg2 &= ~UFSHCIM(UFSHCI_UICCMDARG2_REG_ERROR_CODE);
	sc->regs.ucmdarg2 |= result;
	ufshci_raise(sc, is);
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

	pthread_mutex_lock(&sc->mtx);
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
		pci_ufshci_write_hce(sc, value);
		break;
	case offsetof(struct ufshci_registers, uiccmd):
		pci_ufshci_uic_cmd(sc, value);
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
	pthread_mutex_unlock(&sc->mtx);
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

static int
pci_ufshci_init(struct pci_devinst *pi, nvlist_t *nvl)
{
	struct pci_ufshci_softc *sc;

	sc = calloc(1, sizeof(*sc));
	if (sc == NULL)
		return (-1);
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
	    pci_emul_add_msicap(pi, 1) != 0) {
		pthread_mutex_destroy(&sc->mtx);
		free(sc);
		return (-1);
	}

	return (0);
}

static const struct pci_devemu pci_de_ufshci = {
	.pe_emu =	"ufshci",
	.pe_init =	pci_ufshci_init,
	.pe_barwrite =	pci_ufshci_write,
	.pe_barread =	pci_ufshci_read,
};
PCI_EMUL_SET(pci_de_ufshci);
