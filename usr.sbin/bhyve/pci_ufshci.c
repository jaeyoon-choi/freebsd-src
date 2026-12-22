/*-
 * Copyright (c) 2026 Samsung Electronics Co., Ltd.
 * Written by Jaeyoon Choi
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * UFS host controller (UFSHCI 4.1) emulation: PCI interface and registers.
 */

#include <sys/param.h>
#include <sys/linker_set.h>

#include <dev/ufshci/ufshci_reg.h>

#include <pthread.h>
#include <stdlib.h>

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

struct pci_ufshci_softc {
	struct pci_devinst	*pi;
	pthread_mutex_t		mtx;	/* controller lock */
	struct ufshci_registers	regs;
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
	pci_ufshci_init_regs(sc);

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
	pci_lintr_request(pi);

	return (0);
}

static const struct pci_devemu pci_de_ufshci = {
	.pe_emu =	"ufshci",
	.pe_init =	pci_ufshci_init,
	.pe_barwrite =	pci_ufshci_write,
	.pe_barread =	pci_ufshci_read,
};
PCI_EMUL_SET(pci_de_ufshci);
