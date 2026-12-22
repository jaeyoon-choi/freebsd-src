/*-
 * Copyright (c) 2026 Samsung Electronics Co., Ltd.
 * Written by Jaeyoon Choi
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * Tests of the ufshci device model.  They use the register offsets and bits of
 * the standard as numbers, without the names in ufshci_reg.h.  The model uses
 * this header, so the tests can also find a mistake in it.  The structures and
 * codes in ufshci.h are shared with the model, so a wrong value there can stay
 * hidden.
 */

#include <sys/param.h>
#include <sys/endian.h>

#include <atf-c.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ufshci_test_env.h"

ATF_TC_WITHOUT_HEAD(pci_identity);
ATF_TC_BODY(pci_identity, tc)
{
	struct pci_devinst *pi;
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	pi = t->pi;

	ATF_CHECK_EQ(0xFB5D, pci_get_cfgdata16(pi, PCIR_VENDOR));
	ATF_CHECK_EQ(0x0F50, pci_get_cfgdata16(pi, PCIR_DEVICE));
	ATF_CHECK_EQ(0x01, pci_get_cfgdata8(pi, PCIR_CLASS));
	ATF_CHECK_EQ(0x09, pci_get_cfgdata8(pi, PCIR_SUBCLASS));
	ATF_CHECK_EQ(0x01, pci_get_cfgdata8(pi, PCIR_PROGIF));
	ATF_CHECK_EQ(65536, t_bar_size(t, 0));
	ATF_CHECK_EQ(PCIBAR_MEM64, pi->pi_bar[0].type);
	ATF_CHECK_EQ(4, pci_msix_table_bar(pi));
	ATF_CHECK_EQ(1, pi->pi_msix.table_count);
	ATF_CHECK_EQ(1, pi->pi_msi.maxmsgnum);
	ATF_CHECK_EQ(1, pci_get_cfgdata8(pi, PCIR_INTPIN));
}

ATF_TC_WITHOUT_HEAD(reg_reset_values);
ATF_TC_BODY(reg_reset_values, tc)
{
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);

	ATF_CHECK_EQ(0x01871F1F, t_rd(t, 0x00));	/* CAP */
	ATF_CHECK_EQ(0, t_rd(t, 0x04));			/* MCQCAP */
	ATF_CHECK_EQ(0x00000410, t_rd(t, 0x08));	/* VER 4.1 */
	ATF_CHECK_EQ(0, t_rd(t, 0x20));			/* IS */
	ATF_CHECK_EQ(0, t_rd(t, 0x30));			/* HCS */
	ATF_CHECK_EQ(0, t_rd(t, 0x34));			/* HCE */
}

/* The model supports only 4-byte aligned accesses. */
ATF_TC_WITHOUT_HEAD(reg_access_size);
ATF_TC_BODY(reg_access_size, tc)
{
	struct pci_devinst *pi;
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	pi = t->pi;

	pi->pi_d->pe_barwrite(pi, 0, 0x18, 2, 0xffff);
	ATF_CHECK_EQ(0, t_rd(t, 0x18));			/* AHIT unchanged */
	ATF_CHECK_EQ(0, pi->pi_d->pe_barread(pi, 0, 0x08, 2));
	ATF_CHECK_EQ(0, pi->pi_d->pe_barread(pi, 0, 0x02, 4));	/* in CAP */
	/* 1Ah is in the same dword slot as AHIT. */
	pi->pi_d->pe_barwrite(pi, 0, 0x1a, 4, 0xffffffff);
	ATF_CHECK_EQ(0, t_rd(t, 0x18));

	t_wr(t, 0x18, 0x1c01);
	ATF_CHECK_EQ(0x1c01, t_rd(t, 0x18));
}

ATF_TC_WITHOUT_HEAD(reg_read_only);
ATF_TC_BODY(reg_read_only, tc)
{
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);

	t_wr(t, 0x00, 0);
	ATF_CHECK_EQ(0x01871F1F, t_rd(t, 0x00));
	t_wr(t, 0x300, 0xffffffff);
	ATF_CHECK_EQ(0x4, t_rd(t, 0x300));		/* 2DWPRDTEN */
	t_wr(t, 0x18, 0xffffffff);
	ATF_CHECK_EQ(0x1fff, t_rd(t, 0x18));		/* AHIT */
}

ATF_TC_WITHOUT_HEAD(pcireg_override);
ATF_TC_BODY(pcireg_override, tc)
{
	struct tctx *t;

	t = t_new("/a.img,pcireg.vendor=0x144d,pcireg.device=0xc00c");
	ATF_REQUIRE(t != NULL);

	ATF_CHECK_EQ(0x144d, pci_get_cfgdata16(t->pi, PCIR_VENDOR));
	ATF_CHECK_EQ(0xc00c, pci_get_cfgdata16(t->pi, PCIR_DEVICE));
}

/* UFSHCI 5.3.4, 5.3.5 and 7.1.1 */
ATF_TC_WITHOUT_HEAD(hce_enable);
ATF_TC_BODY(hce_enable, tc)
{
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);

	/* No UIC command is taken while the controller is disabled. */
	t_wr(t, 0x90, 0x16);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_rd(t, 0x30));

	t_wr(t, 0x34, 1);
	ATF_CHECK_EQ(1, t_rd(t, 0x34));
	ATF_CHECK_EQ(0x8, t_rd(t, 0x30));		/* UCRDY */

	t_wr(t, 0x24, 0xffffffff);
	ATF_CHECK_EQ(0x003f1fff, t_rd(t, 0x24));	/* reserved bits */
	t_wr(t, 0x24, 1u << 10);
	t_wr(t, 0x18, 0x1c01);
	t_wr(t, 0x90, 0x16);
	/* Writing 1 again has no effect. */
	t_wr(t, 0x34, 1);
	ATF_CHECK_EQ(1u << 10, t_rd(t, 0x20));
	ATF_CHECK_EQ(1u << 10, t_rd(t, 0x24));
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));

	t_wr(t, 0x34, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x34));
	ATF_CHECK_EQ(0, t_rd(t, 0x30));
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_rd(t, 0x24));
	ATF_CHECK_EQ(0, t_rd(t, 0x18));
	ATF_CHECK_EQ(0, t_rd(t, 0x90));
	ATF_CHECK_EQ(0x01871F1F, t_rd(t, 0x00));
	ATF_CHECK_EQ(0x00000410, t_rd(t, 0x08));
}

/* UFSHCI 5.6.1 to 5.6.4 and 7.1.1 */
ATF_TC_WITHOUT_HEAD(link_startup);
ATF_TC_BODY(link_startup, tc)
{
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_wr(t, 0x34, 1);

	t_wr(t, 0x98, 0xff);
	t_wr(t, 0x90, 0x16);
	ATF_CHECK_EQ(1u << 10, t_rd(t, 0x20));		/* UCCS */
	ATF_CHECK_EQ(0, t_rd(t, 0x98) & 0xff);
	/* DP, UTRLRDY, UTMRLRDY, UCRDY */
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));

	/* IS bits are cleared by writing 1. */
	t_wr(t, 0x20, 0);
	t_wr(t, 0x20, ~(1u << 10));
	ATF_CHECK_EQ(1u << 10, t_rd(t, 0x20));
	t_wr(t, 0x20, 1u << 10);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
}

ATF_TC_WITHOUT_HEAD(dme_get);
ATF_TC_BODY(dme_get, tc)
{
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_wr(t, 0x9c, 0);
	t_wr(t, 0x94, 0x1587u << 16);		/* PA_MaxRxHSGear */
	t_wr(t, 0x98, 0xff);
	t_wr(t, 0x90, 0x01);
	ATF_CHECK_EQ(5, t_rd(t, 0x9c));
	ATF_CHECK_EQ(0, t_rd(t, 0x98) & 0xff);

	t_wr(t, 0x9c, 0);
	t_wr(t, 0x94, 0x1520u << 16);		/* PA_AvailTxDataLanes */
	t_wr(t, 0x90, 0x01);
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x1540u << 16, 0));
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));

	/* The peer's PA_TActivate is apart from the local one. */
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));
	ATF_CHECK_EQ(0, t_uic(t, 0x04, 0x15a8u << 16, 9));
	ATF_CHECK_EQ(0, t_uic(t, 0x03, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(9, t_rd(t, 0x9c));
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));

	/* A controller reset restores the values. */
	t_wr(t, 0x34, 0);
	t_up(t);
	ATF_CHECK_EQ(0, t_uic(t, 0x03, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));
}

/* UFSHCI 5.6.3: PEER_COMMUNICATION_FAILURE while HCS.DP is 0 */
ATF_TC_WITHOUT_HEAD(dme_peer_link);
ATF_TC_BODY(dme_peer_link, tc)
{
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_wr(t, 0x34, 1);

	ATF_CHECK_EQ(8, t_uic(t, 0x03, 0x15a8u << 16, 5));
	ATF_CHECK_EQ(5, t_rd(t, 0x9c));
	ATF_CHECK_EQ(8, t_uic(t, 0x04, 0x15a8u << 16, 9));
	/* Nothing reaches the peer, so the attribute does not matter. */
	ATF_CHECK_EQ(8, t_uic(t, 0x03, 0xffffu << 16, 0));
	ATF_CHECK_EQ(8, t_uic(t, 0x04, 0x1587u << 16, 1));

	/* The local attributes need no link. */
	ATF_CHECK_EQ(0, t_uic(t, 0x02, 0x15a8u << 16, 7));
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(7, t_rd(t, 0x9c));

	ATF_CHECK_EQ(0, t_uic(t, 0x16, 0, 0));
	ATF_CHECK_EQ(0, t_uic(t, 0x03, 0x15a8u << 16, 0));
	ATF_CHECK_EQ(2, t_rd(t, 0x9c));
	ATF_CHECK_EQ(1, t_uic(t, 0x03, 0xffffu << 16, 0));
}

ATF_TC_WITHOUT_HEAD(dme_errors);
ATF_TC_BODY(dme_errors, tc)
{
	/* The first three are optional, 5.6.1.  05h is reserved. */
	static const uint8_t bad_ops[] = {
		UFSHCI_DME_POWER_ON, UFSHCI_DME_POWER_OFF,
		UFSHCI_DME_TEST_MODE, 0x05
	};
	/* Lanes, gear, versions and PA_Granularity */
	static const uint16_t read_only[] = {
		0x1520, 0x1540, 0x1561, 0x1581, 0x1587, 0x15a0, 0x15a9, 0x15aa
	};
	uint32_t hcs;
	struct tctx *t;
	size_t i;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	/* INVALID_MIB_ATTRIBUTE */
	ATF_CHECK_EQ(1, t_uic(t, 0x01, 0xffffu << 16, 0));
	ATF_CHECK_EQ(1, t_uic(t, 0x02, 0xffffu << 16, 0));
	ATF_CHECK_EQ(1, t_uic(t, 0x03, 0xffffu << 16, 0));
	ATF_CHECK_EQ(1, t_uic(t, 0x04, 0xffffu << 16, 0));

	/* READ_ONLY_MIB_ATTRIBUTE, and the value stays */
	for (i = 0; i < nitems(read_only); i++) {
		ATF_CHECK_EQ_MSG(3, t_uic(t, 0x02,
		    (uint32_t)read_only[i] << 16, 9),
		    "attribute %#x", read_only[i]);
	}
	ATF_CHECK_EQ(3, t_uic(t, 0x04, 0x1587u << 16, 1));
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x1587u << 16, 0));
	ATF_CHECK_EQ(5, t_rd(t, 0x9c));

	/* These give FAILURE and change nothing. */
	hcs = t_rd(t, 0x30);
	for (i = 0; i < nitems(bad_ops); i++)
		ATF_CHECK_EQ_MSG(1, t_uic(t, bad_ops[i], 0, 0),
		    "opcode %#x", bad_ops[i]);
	ATF_CHECK_EQ(0, t_uic(t, UFSHCI_DME_ENABLE, 0, 0));
	ATF_CHECK_EQ(hcs, t_rd(t, 0x30));
}

/* The DME_SET sequence of ufshci(4), UFSHCI 7.4 */
ATF_TC_WITHOUT_HEAD(power_mode_change);
ATF_TC_BODY(power_mode_change, tc)
{
	static const struct {
		uint16_t	attr;
		uint32_t	value;
	} sets[] = {
		{ PA_ActiveTxDataLanes, 2 },
		{ PA_ActiveRxDataLanes, 2 },
		{ PA_TxGear, 5 },
		{ PA_RxGear, 5 },
		{ PA_TxTermination, 1 },
		{ PA_RxTermination, 1 },
		{ PA_HSSeries, UFSHCI_HS_SERIES_B },
		{ PA_TxHsAdaptType, PA_INITIAL_ADAPT },
		{ PA_PWRModeUserData0, DL_FC0ProtectionTimeOutVal_Default },
		{ PA_PWRModeUserData1, DL_TC0ReplayTimeOutVal_Default },
		{ PA_PWRModeUserData2, DL_AFC0ReqTimeOutVal_Default },
		{ PA_PWRModeUserData3, DL_FC0ProtectionTimeOutVal_Default },
		{ PA_PWRModeUserData4, DL_TC0ReplayTimeOutVal_Default },
		{ PA_PWRModeUserData5, DL_AFC0ReqTimeOutVal_Default },
		{ DME_LocalFC0ProtectionTimeOutVal,
		    DL_FC0ProtectionTimeOutVal_Default },
		{ DME_LocalTC0ReplayTimeOutVal,
		    DL_TC0ReplayTimeOutVal_Default },
		{ DME_LocalAFC0ReqTimeOutVal,
		    DL_AFC0ReqTimeOutVal_Default },
	};
	struct tctx *t;
	size_t i;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	for (i = 0; i < nitems(sets); i++) {
		ATF_CHECK_EQ_MSG(0, t_uic(t, 0x02,
		    (uint32_t)sets[i].attr << 16, sets[i].value),
		    "attribute %#x", sets[i].attr);
	}
	/* Setting PA_PWRMode of the peer changes no power mode. */
	ATF_CHECK_EQ(0, t_uic(t, 0x04, 0x1571u << 16, 0x22));
	ATF_CHECK_EQ(0, t_rd(t, 0x20) & (1u << 4));
	ATF_CHECK_EQ(0, (t_rd(t, 0x30) >> 8) & 7);

	ATF_CHECK_EQ(0, t_uic(t, 0x02, 0x1571u << 16, 0x11));
	ATF_CHECK((t_rd(t, 0x20) & (1u << 4)) != 0);	/* UPMS */
	ATF_CHECK_EQ(1, (t_rd(t, 0x30) >> 8) & 7);	/* PWR_LOCAL */
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x1571u << 16, 0));
	ATF_CHECK_EQ(0x11, t_rd(t, 0x9c));

	/* After a reset the link is in SlowAuto_Mode in both directions. */
	t_wr(t, 0x34, 0);
	t_up(t);
	ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x1571u << 16, 0));
	ATF_CHECK_EQ(0x55, t_rd(t, 0x9c));
}

ATF_TC_WITHOUT_HEAD(hibern8);
ATF_TC_BODY(hibern8, tc)
{
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	ATF_CHECK_EQ(0, t_uic(t, 0x17, 0, 0));
	ATF_CHECK_EQ((1u << 10) | (1u << 6), t_rd(t, 0x20));	/* UHES */
	ATF_CHECK_EQ(1, (t_rd(t, 0x30) >> 8) & 7);
	t_wr(t, 0x20, 0xffffffff);

	ATF_CHECK_EQ(0, t_uic(t, 0x18, 0, 0));
	ATF_CHECK_EQ((1u << 10) | (1u << 5), t_rd(t, 0x20));	/* UHXS */
	ATF_CHECK_EQ(1, (t_rd(t, 0x30) >> 8) & 7);
}

/* Every cause sends a message even when the IS bit is already 1. */
ATF_TC_WITHOUT_HEAD(irq_msix);
ATF_TC_BODY(irq_msix, tc)
{
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_wr(t, 0x34, 1);

	t_uic(t, 0x16, 0, 0);
	ATF_CHECK_EQ(0, t_irqs(t));		/* not enabled */
	t_wr(t, 0x20, 1u << 10);

	t_wr(t, 0x24, 1u << 10);
	t_uic(t, 0x16, 0, 0);
	t_uic(t, 0x16, 0, 0);
	ATF_CHECK_EQ(2, t_irqs(t));
	ATF_CHECK(!t_lintr(t));

	/* The same with MSI. */
	t->pi->pi_msix.enabled = 0;
	t->pi->pi_msi.enabled = 1;
	t_uic(t, 0x16, 0, 0);
	ATF_CHECK_EQ(1, t_irqs(t));
	ATF_CHECK(!t_lintr(t));
}

ATF_TC_WITHOUT_HEAD(irq_enable_late);
ATF_TC_BODY(irq_enable_late, tc)
{
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_wr(t, 0x34, 1);
	t_uic(t, 0x16, 0, 0);
	ATF_CHECK_EQ(0, t_irqs(t));

	t_wr(t, 0x24, 1u << 4);			/* not pending */
	ATF_CHECK_EQ(0, t_irqs(t));
	t_wr(t, 0x24, 1u << 10);
	ATF_CHECK_EQ(1, t_irqs(t));
	/* The same value enables nothing new. */
	t_wr(t, 0x24, 1u << 10);
	ATF_CHECK_EQ(0, t_irqs(t));

	/* UHES is pending but disabled, next to the enabled UCCS. */
	t_uic(t, 0x17, 0, 0);
	ATF_CHECK_EQ((1u << 10) | (1u << 6), t_rd(t, 0x20));
	ATF_CHECK_EQ(1, t_irqs(t));
	t_wr(t, 0x24, (1u << 10) | (1u << 6));
	ATF_CHECK_EQ(1, t_irqs(t));
	t_wr(t, 0x24, (1u << 10) | (1u << 6));
	ATF_CHECK_EQ(0, t_irqs(t));
	/* Disabling one cause sends nothing for the other. */
	t_wr(t, 0x24, 1u << 6);
	ATF_CHECK_EQ(0, t_irqs(t));
}

ATF_TC_WITHOUT_HEAD(irq_lintr);
ATF_TC_BODY(irq_lintr, tc)
{
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t->pi->pi_msix.enabled = 0;
	t_wr(t, 0x34, 1);
	t_wr(t, 0x24, 1u << 10);
	ATF_CHECK(!t_lintr(t));

	t_uic(t, 0x16, 0, 0);
	ATF_CHECK(t_lintr(t));
	ATF_CHECK_EQ(0, t_irqs(t));
	t_wr(t, 0x20, 1u << 10);
	ATF_CHECK(!t_lintr(t));

	/* The level follows IE as well. */
	t_uic(t, 0x16, 0, 0);
	t_wr(t, 0x24, 0);
	ATF_CHECK(!t_lintr(t));
	t_wr(t, 0x24, 1u << 10);
	ATF_CHECK(t_lintr(t));

	t_wr(t, 0x34, 0);
	ATF_CHECK(!t_lintr(t));
}

/*
 * Checks that slot was completed with ocs and is free again, and clears its
 * completion notification.
 */
static void
check_completed(struct tctx *t, int slot, uint8_t ocs)
{

	ATF_CHECK_EQ(ocs, t_utrd(t, slot)->overall_command_status);
	ATF_CHECK_EQ(0, t_rd(t, 0x58) & (1u << slot));		/* UTRLDBR */
	ATF_CHECK_EQ(1u << slot, t_rd(t, 0x64) & (1u << slot));	/* UTRLCNR */
	t_wr(t, 0x64, 1u << slot);
}

/* Checks that slot has no answer: OCS is untouched and the slot is not free. */
static void
check_unanswered(struct tctx *t, int slot)
{

	ATF_CHECK_EQ(0x0f, t_utrd(t, slot)->overall_command_status);
	ATF_CHECK_EQ(1u << slot, t_rd(t, 0x58) & (1u << slot));
	ATF_CHECK_EQ(0, t_rd(t, 0x64) & (1u << slot));
}

/* UFSHCI 5.4.1, 5.4.2, 5.4.5, 5.4.6 and 5.5.5 */
ATF_TC_WITHOUT_HEAD(list_registers);
ATF_TC_BODY(list_registers, tc)
{
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_wr(t, 0x34, 1);

	t_wr(t, 0x50, 0xffffffff);
	ATF_CHECK_EQ(0xfffffc00, t_rd(t, 0x50));	/* 1 KB aligned */
	t_wr(t, 0x54, 0x12345678);
	ATF_CHECK_EQ(0x12345678, t_rd(t, 0x54));

	/* The lists cannot run before HCS says that they are ready. */
	t_wr(t, 0x60, 1);
	t_wr(t, 0x80, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	ATF_CHECK_EQ(0, t_rd(t, 0x80));

	t_up(t);
	t_wr(t, 0x60, 0xffffffff);
	t_wr(t, 0x80, 0xffffffff);
	ATF_CHECK_EQ(1, t_rd(t, 0x60));
	ATF_CHECK_EQ(1, t_rd(t, 0x80));

	/* UTRLCNR is cleared by writing 1 and by starting the list. */
	t_nop(t, 0);
	t_nop(t, 4);
	t_ring(t, 0x11);
	ATF_CHECK_EQ(0x11, t_rd(t, 0x64));
	t_wr(t, 0x64, 0x01);
	ATF_CHECK_EQ(0x10, t_rd(t, 0x64));
	t_wr(t, 0x60, 1);				/* runs already */
	ATF_CHECK_EQ(0x10, t_rd(t, 0x64));
	t_wr(t, 0x60, 0);
	ATF_CHECK_EQ(0x10, t_rd(t, 0x64));
	t_wr(t, 0x60, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x64));

	t_wr(t, 0x34, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x50));
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	ATF_CHECK_EQ(0, t_rd(t, 0x80));
}

/* UFSHCI 5.4.3, 5.4.6 and 7.2.3, UFS 2.2 10.7.12 */
ATF_TC_WITHOUT_HEAD(nop);
ATF_TC_BODY(nop, tc)
{
	static const uint8_t nop_in[32] = { 0x20, 0, 0, 0xa5 };
	struct ufshci_upiu_header *header;
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	(void)t_irqs(t);

	t_nop(t, 3);
	/* The task tag need not be the slot number. */
	header = t_mem(t, t_utrd(t, 3)->utp_command_descriptor_base_address);
	header->task_tag = 0xa5;
	t_ring(t, 1u << 3);
	ATF_CHECK_EQ(0x20, t_resp(t, 3)[0] & 0x3f);	/* NOP IN */
	ATF_CHECK_EQ(0, memcmp(nop_in, t_resp(t, 3), sizeof(nop_in)));
	ATF_CHECK_EQ(0, t_utrd(t, 3)->overall_command_status);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));			/* UTRLDBR */
	ATF_CHECK_EQ(1u << 3, t_rd(t, 0x64));		/* UTRLCNR, W1C */
	ATF_CHECK((t_rd(t, 0x20) & 1) != 0);		/* UTRCS */
	ATF_CHECK_EQ(1, t_irqs(t));
	t_wr(t, 0x64, 1u << 3);
	ATF_CHECK_EQ(0, t_rd(t, 0x64));

	/* I = 0 and success: no UTRCS. */
	t_wr(t, 0x20, 1);
	t_nop(t, 3);
	t_utrd(t, 3)->interrupt = 0;
	t_ring(t, 1u << 3);
	check_completed(t, 3, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_irqs(t));
}

ATF_TC_WITHOUT_HEAD(ocs_command_type);
ATF_TC_BODY(ocs_command_type, tc)
{
	/* Reserved ones, and the nullified UTRD, which is valid only in MCQ. */
	static const uint8_t types[] = { 0x0, 0x2, 0xf };
	struct tctx *t;
	size_t i;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	for (i = 0; i < nitems(types); i++) {
		t_wr(t, 0x20, 1);
		(void)t_irqs(t);
		t_nop(t, 0);
		t_utrd(t, 0)->command_type = types[i];
		t_utrd(t, 0)->interrupt = 0;
		/* The other fields of such a UTRD mean nothing. */
		t_utrd(t, 0)->utp_command_descriptor_base_address_upper = 2;
		t_ring(t, 1);
		check_completed(t, 0, 0x01);
		ATF_CHECK_EQ(1, t_rd(t, 0x20));
		ATF_CHECK_EQ(1, t_irqs(t));
		ATF_CHECK_EQ(0, t_resp(t, 0)[0]);
	}
}

/* The response area is counted in Dwords, UFSHCI 6.1.1. */
ATF_TC_WITHOUT_HEAD(ocs_response_size);
ATF_TC_BODY(ocs_response_size, tc)
{
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_nop(t, 0);
	t_utrd(t, 0)->response_upiu_length = 4;
	t_utrd(t, 0)->interrupt = 0;
	t_ring(t, 1);
	check_completed(t, 0, 0x04);
	ATF_CHECK((t_rd(t, 0x20) & 1) != 0);
	ATF_CHECK_EQ(0, t_resp(t, 0)[0]);

	t_nop(t, 1);
	t_utrd(t, 1)->response_upiu_length = 7;
	t_nop(t, 2);
	t_utrd(t, 2)->response_upiu_length = 8;
	t_ring(t, 0x6);
	check_completed(t, 1, 0x04);
	check_completed(t, 2, 0);
	ATF_CHECK_EQ(0, t_resp(t, 1)[0]);
	ATF_CHECK_EQ(0x20, t_resp(t, 2)[0]);
}

ATF_TC_WITHOUT_HEAD(stopped_list);
ATF_TC_BODY(stopped_list, tc)
{
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_nop(t, 0);
	t_wr(t, 0x60, 0);
	t_ring(t, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(0, t_rd(t, 0x64));
	ATF_CHECK_EQ(0x0f, t_utrd(t, 0)->overall_command_status);

	/* The ignored doorbell write has no effect later. */
	t_wr(t, 0x60, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(0x0f, t_utrd(t, 0)->overall_command_status);
	t_ring(t, 1);
	check_completed(t, 0, 0);
}

/* UFSHCI 8.2.1 */
ATF_TC_WITHOUT_HEAD(bus_error);
ATF_TC_BODY(bus_error, tc)
{
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	(void)t_irqs(t);

	t_nop(t, 0);
	t_wr(t, 0x50, 0x40000000);			/* UTRLBA */
	t_ring(t, 1);
	ATF_CHECK((t_rd(t, 0x20) & (1u << 17)) != 0);	/* SBFES */
	ATF_CHECK_EQ(1, t_irqs(t));
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	ATF_CHECK_EQ(0, t_rd(t, 0x80));
	ATF_CHECK_EQ(0x9, t_rd(t, 0x30));		/* lists not ready */
	check_unanswered(t, 0);

	/* The lists stay stopped until a reset, whatever the guest does. */
	t_wr(t, 0x50, 0x1000);
	t_wr(t, 0x20, 0xffffffff);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	t_wr(t, 0x60, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	t_wr(t, 0x80, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x80));
	ATF_CHECK_EQ(0, t_uic(t, 0x16, 0, 0));
	ATF_CHECK_EQ(0x9, t_rd(t, 0x30));
	t_wr(t, 0x60, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	t_nop(t, 2);
	t_ring(t, 1u << 2);
	ATF_CHECK_EQ(1, t_rd(t, 0x58));
	ATF_CHECK_EQ(0x0f, t_utrd(t, 2)->overall_command_status);

	t_wr(t, 0x34, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	t_up(t);
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));
	t_ring(t, 1);
	check_completed(t, 0, 0);
}

/* Rings slot 0, whose addresses are bad, and slot 1, which is fine. */
static void
check_bad_address(struct tctx *t)
{

	t_nop(t, 1);
	t_ring(t, 0x3);
	ATF_CHECK((t_rd(t, 0x20) & (1u << 17)) != 0);
	check_unanswered(t, 0);
	/* An accepted request is still completed, UFSHCI 5.4.5. */
	check_completed(t, 1, 0);
	t_wr(t, 0x34, 0);
	t_up(t);
}

/* Puts a NOP OUT into slot 0 whose command descriptor is at ucd. */
static struct ufshci_utp_xfer_req_desc *
nop_at(struct tctx *t, uint64_t ucd)
{
	struct ufshci_utp_xfer_req_desc *utrd;

	t_nop(t, 0);
	utrd = t_utrd(t, 0);
	utrd->utp_command_descriptor_base_address = ucd;
	utrd->utp_command_descriptor_base_address_upper = ucd >> 32;
	/* A 32-byte request UPIU, then the response. */
	utrd->response_upiu_offset = 32 / 4;
	utrd->response_upiu_length = 32 / 4;
	return (utrd);
}

ATF_TC_WITHOUT_HEAD(request_addresses);
ATF_TC_BODY(request_addresses, tc)
{
	const uint64_t last = T_MEM_SIZE - 128;
	struct ufshci_upiu_header *header;
	struct ufshci_utp_xfer_req_desc *utrd;
	struct tctx *t;
	uint8_t *low;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	/* The last command descriptor in guest memory, no byte is spare. */
	utrd = nop_at(t, last);
	utrd->response_upiu_offset = (128 - 32) / 4;
	t_ring(t, 1);
	check_completed(t, 0, 0);
	ATF_CHECK_EQ(0x20, *(uint8_t *)t_mem(t, T_MEM_SIZE - 32));

	/* Bits 6:0 of the command descriptor address are reserved. */
	(void)nop_at(t, T_DATA + 0x7f);
	t_ring(t, 1);
	check_completed(t, 0, 0);
	ATF_CHECK_EQ(0x20, *(uint8_t *)t_mem(t, T_DATA + 32));

	/* The first address after guest memory, and one that needs 64 bits */
	(void)nop_at(t, T_MEM_SIZE);
	check_bad_address(t);
	(void)nop_at(t, 2 * T_HIGH + T_DATA);
	check_bad_address(t);

	/* Address + response offset wraps around to guest memory. */
	low = t_mem(t, 0);
	memset(low, 0xee, 128);
	utrd = nop_at(t, ~0ull);
	utrd->response_upiu_offset = 128 / 4;
	check_bad_address(t);
	ATF_CHECK_EQ(0xee, low[0]);

	/* The response ends 4 bytes after guest memory. */
	utrd = nop_at(t, last);
	utrd->response_upiu_offset = (128 - 28) / 4;
	memset(t_mem(t, T_MEM_SIZE - 28), 0xee, 28);
	check_bad_address(t);
	ATF_CHECK_EQ(0xee, *(uint8_t *)t_mem(t, T_MEM_SIZE - 28));
	utrd = nop_at(t, last);
	utrd->response_upiu_offset = 0xffff;
	utrd->response_upiu_length = 0xffff;
	check_bad_address(t);

	/* The data segment of the request ends after guest memory. */
	header = t_mem(t, last);
	header->data_segment_length = htobe16(96);
	(void)nop_at(t, last);
	t_ring(t, 1);
	check_completed(t, 0, 0);
	header->data_segment_length = htobe16(97);
	(void)nop_at(t, last);
	check_bad_address(t);
}

/* The list and the command descriptors above 4 GiB */
ATF_TC_WITHOUT_HEAD(high_memory);
ATF_TC_BODY(high_memory, tc)
{
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t->base = T_HIGH;
	t_up(t);
	t_nop(t, 0);
	t_nop(t, 31);
	t_ring(t, 0x80000001);
	check_completed(t, 0, 0);
	check_completed(t, 31, 0);
	ATF_CHECK_EQ(0x20, t_resp(t, 0)[0]);
	ATF_CHECK_EQ(0x20, t_resp(t, 31)[0]);
}

/* UFSHCI 7.5.1 */
ATF_TC_WITHOUT_HEAD(doorbell_order);
ATF_TC_BODY(doorbell_order, tc)
{
	struct tctx *t;
	int order[4];

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_nop(t, 9);
	t_nop(t, 1);
	t_nop(t, 5);
	t_ring(t, 0x222);
	ATF_REQUIRE_EQ(3, t_map_order(t, order, 4));
	ATF_CHECK(order[0] == 1 && order[1] == 5 && order[2] == 9);
	ATF_CHECK_EQ(0x222, t_rd(t, 0x64));

	/* Writing 0 changes nothing. */
	t_ring(t, 0);
	ATF_CHECK_EQ(0, t_map_order(t, order, 4));

	/* The first and the last slot */
	t_nop(t, 0);
	t_nop(t, 31);
	t_ring(t, 0x80000001);
	ATF_REQUIRE_EQ(2, t_map_order(t, order, 4));
	ATF_CHECK(order[0] == 0 && order[1] == 31);
	check_completed(t, 0, 0);
	check_completed(t, 31, 0);
}

/* Runs one query in slot 3 and checks what every response has in common. */
static const struct ufshci_query_response_upiu *
query(struct tctx *t, uint8_t func, uint8_t opcode, uint8_t idn, uint8_t index,
    uint8_t sel, uint64_t value)
{
	const struct ufshci_query_response_upiu *resp;

	t_query(t, 3, func, opcode, idn, index, sel, value);
	t_ring(t, 1u << 3);
	check_completed(t, 3, 0);
	resp = (const void *)t_resp(t, 3);
	ATF_CHECK_EQ(0x36, resp->header.trans_type);
	ATF_CHECK_EQ(3, resp->header.task_tag);
	ATF_CHECK_EQ(func, resp->header.ext_iid_or_function);
	ATF_CHECK_EQ(opcode, resp->opcode);
	ATF_CHECK_EQ(idn, resp->idn);
	ATF_CHECK_EQ(index, resp->index);
	ATF_CHECK_EQ(sel, resp->selector);
	if (opcode != UFSHCI_QUERY_OPCODE_READ_DESCRIPTOR ||
	    resp->header.response != 0)
		ATF_CHECK_EQ(0, resp->header.data_segment_length);
	if (resp->header.response != 0)
		ATF_CHECK_EQ(0, resp->value_64);
	return (resp);
}

/* Returns the Query Response code of an attribute or flag request. */
static uint8_t
query_code(struct tctx *t, uint8_t opcode, uint8_t idn, uint8_t index,
    uint8_t sel, uint32_t value)
{
	const struct ufshci_query_response_upiu *resp;
	uint8_t func;

	func = opcode == UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE ||
	    opcode == UFSHCI_QUERY_OPCODE_READ_FLAG ?
	    UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST :
	    UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST;
	resp = query(t, func, opcode, idn, index, sel, value);
	return (resp->header.response);
}

static uint32_t
read_attr(struct tctx *t, uint8_t idn)
{
	const struct ufshci_query_response_upiu *resp;

	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST,
	    UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE, idn, 0, 0, 0);
	ATF_CHECK_EQ_MSG(0, resp->header.response, "attribute %02xh", idn);
	/* The value is 32 bits wide, the 4 bytes before it are reserved. */
	ATF_CHECK_EQ(0, resp->reserved1[0]);
	ATF_CHECK_EQ(0, resp->length);
	return (be32toh(resp->value_32));
}

static uint8_t
write_attr(struct tctx *t, uint8_t idn, uint32_t value)
{
	const struct ufshci_query_response_upiu *resp;

	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST,
	    UFSHCI_QUERY_OPCODE_WRITE_ATTRIBUTE, idn, 0, 0, value);
	if (resp->header.response == 0)
		ATF_CHECK_EQ(value, be32toh(resp->value_32));
	return (resp->header.response);
}

static uint8_t
read_flag(struct tctx *t, uint8_t idn)
{
	const struct ufshci_query_response_upiu *resp;

	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST,
	    UFSHCI_QUERY_OPCODE_READ_FLAG, idn, 0, 0, 0);
	ATF_CHECK_EQ_MSG(0, resp->header.response, "flag %02xh", idn);
	return (resp->flag_value);
}

static uint8_t
write_flag(struct tctx *t, uint8_t opcode, uint8_t idn)
{
	const struct ufshci_query_response_upiu *resp;

	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST, opcode, idn,
	    0, 0, 0);
	/* The value that was written, also if the device clears the flag */
	if (resp->header.response == 0 &&
	    opcode != UFSHCI_QUERY_OPCODE_TOGGLE_FLAG)
		ATF_CHECK_EQ(opcode == UFSHCI_QUERY_OPCODE_SET_FLAG,
		    resp->flag_value);
	return (resp->header.response);
}

/* Returns the whole descriptor, or NULL when the device refuses it. */
static const uint8_t *
read_desc(struct tctx *t, uint8_t idn, uint8_t index)
{
	const struct ufshci_query_response_upiu *resp;

	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST,
	    UFSHCI_QUERY_OPCODE_READ_DESCRIPTOR, idn, index, 0, 255);
	if (resp->header.response != 0)
		return (NULL);
	ATF_CHECK_EQ(resp->command_data[0], be16toh(resp->length));
	ATF_CHECK_EQ(resp->length, resp->header.data_segment_length);
	ATF_CHECK_EQ(idn, resp->command_data[1]);
	return (resp->command_data);
}

static uint8_t
read_desc_code(struct tctx *t, uint8_t idn, uint8_t index, uint8_t sel)
{

	return (query(t, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST,
	    UFSHCI_QUERY_OPCODE_READ_DESCRIPTOR, idn, index, sel,
	    255)->header.response);
}

static struct tctx *
new_running(const char *opts)
{
	struct tctx *t;

	t = t_new(opts);
	ATF_REQUIRE(t != NULL);
	t_up(t);
	return (t);
}

#define	DEV_OFF(field)	offsetof(struct ufshci_device_descriptor, field)
#define	GEO_OFF(field)	offsetof(struct ufshci_geometry_descriptor, field)
#define	UNIT_OFF(field)	offsetof(struct ufshci_unit_descriptor, field)

/* UFS 2.2 table 14-4 */
ATF_TC_WITHOUT_HEAD(desc_device);
ATF_TC_BODY(desc_device, tc)
{
	const uint8_t *desc;
	uint32_t features;
	struct tctx *t;

	t = new_running("/a.img");
	desc = read_desc(t, UFSHCI_DESC_TYPE_DEVICE, 0);
	ATF_REQUIRE(desc != NULL);
	ATF_CHECK_EQ(89, desc[0]);			/* bLength */
	ATF_CHECK_EQ(0x0410, be16dec(&desc[DEV_OFF(wSpecVersion)]));
	ATF_CHECK_EQ(64, desc[DEV_OFF(bQueueDepth)]);
	ATF_CHECK_EQ(0, be16dec(&desc[DEV_OFF(wManufacturerID)]));
	ATF_CHECK_EQ(0x01, desc[DEV_OFF(bDeviceSubClass)]);
	ATF_CHECK_EQ(1, desc[DEV_OFF(bNumberLU)]);
	ATF_CHECK_EQ(4, desc[DEV_OFF(bNumberWLU)]);
	ATF_CHECK_EQ(0, desc[DEV_OFF(bBootEnable)]);
	ATF_CHECK_EQ(0x01, desc[DEV_OFF(bInitPowerMode)]);
	ATF_CHECK_EQ(0x7f, desc[DEV_OFF(bHighPriorityLUN)]);
	ATF_CHECK_EQ(0, desc[DEV_OFF(bSecurityLU)]);
	ATF_CHECK_EQ(0x16, desc[DEV_OFF(bUD0BaseOffset)]);
	ATF_CHECK_EQ(0x1a, desc[DEV_OFF(bUDConfigPLength)]);
	ATF_CHECK(desc[DEV_OFF(bDeviceRTTCap)] >= 2);
	ATF_CHECK(desc[DEV_OFF(bNumSecureWPArea)] >= desc[DEV_OFF(bNumberLU)]);
	ATF_CHECK(desc[DEV_OFF(bNumSecureWPArea)] <= 32);

	/* No Write Booster, no HID and none of the others */
	features = be32dec(&desc[DEV_OFF(dExtendedUfsFeaturesSupport)]);
	ATF_CHECK_EQ(0, features & UFSHCI_DESC_EXT_UFS_FEATURE_WRITE_BOOSTER);
	ATF_CHECK_EQ(0, features & UFSHCI_DESC_EXT_UFS_FEATURE_HID);
	ATF_CHECK_EQ(0, features);
	ATF_CHECK_EQ(0, desc[DEV_OFF(bUfsFeaturesSupport)]);
}

/* bLength of the tables in UFS 2.2 14.1.4.  UFS 4.1 adds 8 bytes to 09h. */
ATF_TC_WITHOUT_HEAD(desc_sizes);
ATF_TC_BODY(desc_sizes, tc)
{
	static const struct {
		uint8_t	idn;
		uint8_t	index;
		uint8_t	size;
	} sizes[] = {
		{ UFSHCI_DESC_TYPE_DEVICE,		0,	89 },
		{ UFSHCI_DESC_TYPE_CONFIGURATION,	0,	230 },
		{ UFSHCI_DESC_TYPE_UNIT,		0,	45 },
		{ UFSHCI_DESC_TYPE_UNIT,		0xc4,	35 },
		{ UFSHCI_DESC_TYPE_INTERCONNECT,	0,	6 },
		{ UFSHCI_DESC_TYPE_GEOMETRY,		0,	87 },
		{ UFSHCI_DESC_TYPE_POWER,		0,	98 },
		{ UFSHCI_DESC_TYPE_DEVICE_HEALTH,	0,	45 },
	};
	const uint8_t *desc;
	struct tctx *t;
	size_t i;

	t = new_running("/a.img");
	for (i = 0; i < nitems(sizes); i++) {
		desc = read_desc(t, sizes[i].idn, sizes[i].index);
		ATF_REQUIRE_MSG(desc != NULL, "descriptor %02xh", sizes[i].idn);
		ATF_CHECK_EQ_MSG(sizes[i].size, desc[0],
		    "descriptor %02xh has %u bytes", sizes[i].idn, desc[0]);
		ATF_CHECK_EQ_MSG(0xfb, read_desc_code(t, sizes[i].idn,
		    sizes[i].index, 1), "descriptor %02xh", sizes[i].idn);
		if (sizes[i].idn != UFSHCI_DESC_TYPE_UNIT)
			ATF_CHECK_EQ_MSG(0xfc, read_desc_code(t, sizes[i].idn,
			    1, 0), "descriptor %02xh", sizes[i].idn);
	}

	/* UniPro 2.0 and M-PHY 5.0, as the UIC attributes tell */
	desc = read_desc(t, UFSHCI_DESC_TYPE_INTERCONNECT, 0);
	ATF_REQUIRE(desc != NULL);
	ATF_CHECK_EQ(0x0200, be16dec(&desc[2]));
	ATF_CHECK_EQ(0x0500, be16dec(&desc[4]));
}

/* The limits are those of UFS 2.2 table 14-13 and section 13.2.3. */
ATF_TC_WITHOUT_HEAD(desc_geometry);
ATF_TC_BODY(desc_geometry, tc)
{
	const uint8_t *desc;
	struct tctx *t;

	t = new_running("/a.img");
	desc = read_desc(t, UFSHCI_DESC_TYPE_GEOMETRY, 0);
	ATF_REQUIRE(desc != NULL);
	/* 64 MB in units of 512 bytes */
	ATF_CHECK_EQ(131072,
	    be64dec(&desc[GEO_OFF(qTotalRawDeviceCapacity)]));
	ATF_CHECK_EQ(0, desc[GEO_OFF(bMaxNumberLU)]);		/* 8 LUs */
	ATF_CHECK(be32dec(&desc[GEO_OFF(dSegmentSize)]) > 0);
	ATF_CHECK(desc[GEO_OFF(bAllocationUnitSize)] > 0);
	ATF_CHECK_EQ(8, desc[GEO_OFF(bMinAddrBlockSize)]);	/* 4 KB */
	ATF_CHECK(desc[GEO_OFF(bOptimalWriteBlockSize)] >= 8);
	ATF_CHECK(desc[GEO_OFF(bMaxInBufferSize)] >= 8);
	ATF_CHECK(desc[GEO_OFF(bMaxOutBufferSize)] >= 8);
	ATF_CHECK(desc[GEO_OFF(bMaxContexIDNumber)] >= 5);
	ATF_CHECK_EQ(0x8001, be16dec(&desc[GEO_OFF(wSupportedMemoryTypes)]));
	ATF_CHECK_EQ(0,
	    be32dec(&desc[GEO_OFF(dWriteBoosterBufferMaxNAllocUnits)]));
}

/* An LU that is not configured has a descriptor too, UFS 2.2 13.2.3. */
ATF_TC_WITHOUT_HEAD(desc_unit);
ATF_TC_BODY(desc_unit, tc)
{
	const uint8_t *desc;
	struct tctx *t;
	int lun;

	t = new_running("/a.img");
	for (lun = 1; lun < 8; lun++) {
		desc = read_desc(t, UFSHCI_DESC_TYPE_UNIT, lun);
		ATF_REQUIRE_MSG(desc != NULL, "lun %d", lun);
		ATF_CHECK_EQ(lun, desc[UNIT_OFF(bUnitIndex)]);
		ATF_CHECK_EQ(0, desc[UNIT_OFF(bLUEnable)]);
		ATF_CHECK_EQ(0, desc[UNIT_OFF(bLUQueueDepth)]);
		ATF_CHECK_EQ(12, desc[UNIT_OFF(bLogicalBlockSize)]);
		ATF_CHECK_EQ(0, be64dec(&desc[UNIT_OFF(qLogicalBlockCount)]));
		ATF_CHECK_EQ(0, be64dec(&desc[UNIT_OFF(qPhyMemResourceCount)]));
		ATF_CHECK_EQ(0, desc[UNIT_OFF(bProvisioningType)]);
	}
	ATF_CHECK_EQ(0xfc, read_desc_code(t, UFSHCI_DESC_TYPE_UNIT, 8, 0));
	ATF_CHECK_EQ(0xfc, read_desc_code(t, UFSHCI_DESC_TYPE_UNIT, 0xd0, 0));
	ATF_CHECK_EQ(0xfc, read_desc_code(t, UFSHCI_DESC_TYPE_UNIT, 0xff, 0));

	/* RPMB, UFS 2.2 table 14-15 */
	desc = read_desc(t, UFSHCI_DESC_TYPE_UNIT, 0xc4);
	ATF_REQUIRE(desc != NULL);
	ATF_CHECK_EQ(0xc4, desc[UNIT_OFF(bUnitIndex)]);
	ATF_CHECK_EQ(0x01, desc[UNIT_OFF(bLUEnable)]);
	ATF_CHECK_EQ(0x0f, desc[UNIT_OFF(bMemoryType)]);
	ATF_CHECK_EQ(8, desc[UNIT_OFF(bLogicalBlockSize)]);
	ATF_CHECK_EQ(0, be64dec(&desc[UNIT_OFF(qLogicalBlockCount)]) % 512);
}

/* UFS 2.2 14.1.4.3: 22 bytes for the device and 26 bytes for each LU */
ATF_TC_WITHOUT_HEAD(desc_configuration);
ATF_TC_BODY(desc_configuration, tc)
{
	const uint8_t *desc, *unit;
	struct tctx *t;
	int i, lun;

	t = new_running("/a.img");
	desc = read_desc(t, UFSHCI_DESC_TYPE_CONFIGURATION, 0);
	ATF_REQUIRE(desc != NULL);
	ATF_CHECK_EQ(0, desc[0x02]);		/* bConfDescContinue */
	ATF_CHECK_EQ(0, desc[0x03]);		/* bBootEnable */
	ATF_CHECK_EQ(0x01, desc[0x05]);		/* bInitPowerMode */
	ATF_CHECK_EQ(0x7f, desc[0x06]);		/* bHighPriorityLUN */
	for (i = 0x07; i < 0x16; i++)
		ATF_CHECK_EQ_MSG(0, desc[i], "byte %d", i);
	for (lun = 1; lun < 8; lun++) {
		unit = &desc[0x16 + lun * 0x1a];
		for (i = 0; i < 0x1a; i++)	/* 09h: bLogicalBlockSize */
			ATF_CHECK_EQ_MSG(i == 9 ? 12 : 0, unit[i],
			    "lun %d, byte %d", lun, i);
	}
}

/* Reads string descriptor index as ASCII and returns its length. */
static size_t
read_string(struct tctx *t, uint8_t index, char buf[128])
{
	const uint8_t *desc;
	size_t i, len;

	desc = read_desc(t, UFSHCI_DESC_TYPE_STRING, index);
	ATF_REQUIRE_MSG(desc != NULL, "string %u", index);
	ATF_REQUIRE(desc[0] >= 2 && desc[0] % 2 == 0);
	len = (desc[0] - 2) / 2;
	for (i = 0; i < len; i++) {
		ATF_CHECK_EQ(0, desc[2 + i * 2]);
		buf[i] = desc[3 + i * 2];
	}
	buf[len] = '\0';
	return (len);
}

/* UFS 2.2 14.1.4.9 to 14.1.4.13 */
ATF_TC_WITHOUT_HEAD(desc_strings);
ATF_TC_BODY(desc_strings, tc)
{
	static const char prefix[] = "/a.img,ser=";
	const size_t len = sizeof(prefix) - 1;
	uint8_t dev[89];
	char buf[128], opts[140], serial[2][128];
	const uint8_t *desc;
	struct tctx *t;
	int i;

	t = new_running("/a.img,ser=X-1");
	desc = read_desc(t, UFSHCI_DESC_TYPE_DEVICE, 0);
	ATF_REQUIRE(desc != NULL);
	memcpy(dev, desc, sizeof(dev));

	/* These two have the fixed width of their INQUIRY fields. */
	ATF_CHECK_EQ(8, read_string(t, dev[DEV_OFF(iManufacturerName)], buf));
	ATF_CHECK_STREQ("BHYVE   ", buf);
	ATF_CHECK_EQ(16, read_string(t, dev[DEV_OFF(iProductName)], buf));
	ATF_CHECK_STREQ("BHYVE UFS       ", buf);
	ATF_CHECK_EQ(4,
	    read_string(t, dev[DEV_OFF(iProductRevisionLevel)], buf));
	ATF_CHECK_STREQ("0001", buf);
	ATF_CHECK_EQ(3, read_string(t, dev[DEV_OFF(iSerialNumber)], buf));
	ATF_CHECK_STREQ("X-1", buf);
	(void)read_string(t, dev[DEV_OFF(iOemID)], buf);

	ATF_CHECK_EQ(0xfc, read_desc_code(t, UFSHCI_DESC_TYPE_STRING, 0xff, 0));
	ATF_CHECK_EQ(0xfb, read_desc_code(t, UFSHCI_DESC_TYPE_STRING,
	    dev[DEV_OFF(iSerialNumber)], 1));

	/* The default depends on the PCI location. */
	for (i = 0; i < 2; i++) {
		t = new_running("/a.img");
		ATF_CHECK_EQ(20,
		    read_string(t, dev[DEV_OFF(iSerialNumber)], serial[i]));
	}
	ATF_CHECK(strcmp(serial[0], serial[1]) != 0);

	/* A descriptor has room for 126 characters. */
	memset(opts, 'S', sizeof(opts));
	memcpy(opts, prefix, len);
	opts[len + 127] = '\0';
	ATF_CHECK_EQ(NULL, t_new(opts));
	opts[len + 126] = '\0';
	t = new_running(opts);
	ATF_CHECK_EQ(126, read_string(t, dev[DEV_OFF(iSerialNumber)], buf));
	ATF_CHECK_STREQ(opts + len, buf);
}

/* UFS 2.2 10.7.9.6 for the length and 10.6.2 for the padding */
ATF_TC_WITHOUT_HEAD(desc_truncated);
ATF_TC_BODY(desc_truncated, tc)
{
	static const struct {
		uint16_t	asked;
		uint16_t	got;
	} lengths[] = {
		{ 2, 2 }, { 0, 0 }, { 1, 1 }, { 7, 7 }, { 88, 88 },
		{ 89, 89 }, { 90, 89 }, { 256, 89 }, { 0xffff, 89 },
	};
	const struct ufshci_query_response_upiu *resp;
	struct tctx *t;
	uint8_t *raw, whole[89];
	uint16_t got, padded;
	size_t i, j;

	t = new_running("/a.img");
	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST,
	    UFSHCI_QUERY_OPCODE_READ_DESCRIPTOR, UFSHCI_DESC_TYPE_DEVICE, 0, 0,
	    sizeof(whole));
	memcpy(whole, resp->command_data, sizeof(whole));
	ATF_REQUIRE_EQ(89, whole[0]);

	for (i = 0; i < nitems(lengths); i++) {
		got = lengths[i].got;
		padded = roundup2(got, 4);
		t_query(t, 0, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST,
		    UFSHCI_QUERY_OPCODE_READ_DESCRIPTOR,
		    UFSHCI_DESC_TYPE_DEVICE, 0, 0, lengths[i].asked);
		/* The smallest response area that is enough */
		t_utrd(t, 0)->response_upiu_length = (32 + padded) / 4;
		raw = t_resp(t, 0);
		memset(raw, 0xaa, UFSHCI_UTP_XFER_RESP_SIZE);
		t_ring(t, 1);
		check_completed(t, 0, 0);
		resp = (const void *)raw;
		ATF_CHECK_EQ(0, resp->header.response);
		ATF_CHECK_EQ(got, be16toh(resp->length));
		ATF_CHECK_EQ(got, be16toh(resp->header.data_segment_length));
		ATF_CHECK_EQ(0, memcmp(whole, raw + 32, got));
		for (j = got; j < padded; j++)
			ATF_CHECK_EQ(0, raw[32 + j]);
		ATF_CHECK_EQ(0xaa, raw[32 + padded]);
	}
}

/* UFS 2.2 14.2: the host sets it and the device clears it when it is ready. */
ATF_TC_WITHOUT_HEAD(flag_device_init);
ATF_TC_BODY(flag_device_init, tc)
{
	struct tctx *t;

	t = new_running("/a.img");
	ATF_CHECK_EQ(0, read_flag(t, 0x01));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x01));
	ATF_CHECK_EQ(0, read_flag(t, 0x01));
	ATF_CHECK_EQ(0xf7,
	    write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x01));
	ATF_CHECK_EQ(0xf7,
	    write_flag(t, UFSHCI_QUERY_OPCODE_TOGGLE_FLAG, 0x01));
}

/* UFS 2.2 tables 14-24 and 14-25 */
ATF_TC_WITHOUT_HEAD(flags);
ATF_TC_BODY(flags, tc)
{
	/* fPermanentWPEn, fPowerOnWPEn, fPermanentlyDisableFwUpdate */
	static const uint8_t once[] = { 0x02, 0x03, 0x0b };
	const struct ufshci_query_response_upiu *resp;
	struct tctx *t;
	size_t i;

	t = new_running("/a.img");

	/* fBackgroundOpsEn can be written any number of times. */
	ATF_CHECK_EQ(1, read_flag(t, 0x04));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x04));
	ATF_CHECK_EQ(0, read_flag(t, 0x04));
	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST,
	    UFSHCI_QUERY_OPCODE_TOGGLE_FLAG, 0x04, 0, 0, 0);
	ATF_CHECK_EQ(0, resp->header.response);
	ATF_CHECK_EQ(1, resp->flag_value);
	ATF_CHECK_EQ(1, read_flag(t, 0x04));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_TOGGLE_FLAG, 0x04));
	ATF_CHECK_EQ(0, read_flag(t, 0x04));
	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST,
	    UFSHCI_QUERY_OPCODE_SET_FLAG, 0x04, 0, 0, 0);
	ATF_CHECK_EQ(0, resp->header.response);
	ATF_CHECK_EQ(1, resp->flag_value);
	ATF_CHECK_EQ(1, read_flag(t, 0x04));

	/* These can be written once. */
	for (i = 0; i < nitems(once); i++) {
		ATF_CHECK_EQ(0, read_flag(t, once[i]));
		ATF_CHECK_EQ(0,
		    write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, once[i]));
		ATF_CHECK_EQ(1, read_flag(t, once[i]));
		ATF_CHECK_EQ(0xf8,
		    write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, once[i]));
		ATF_CHECK_EQ(0xf8,
		    write_flag(t, UFSHCI_QUERY_OPCODE_TOGGLE_FLAG, once[i]));
		ATF_CHECK_EQ(0xf8,
		    write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, once[i]));
		ATF_CHECK_EQ(1, read_flag(t, once[i]));
	}

	/* fPhyResourceRemoval cannot be cleared by the host. */
	ATF_CHECK_EQ(0, read_flag(t, 0x08));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x08));
	ATF_CHECK_EQ(1, read_flag(t, 0x08));
	ATF_CHECK_EQ(0xf7,
	    write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x08));
	ATF_CHECK_EQ(1, read_flag(t, 0x08));

	/* fBusyRTC is read only. */
	ATF_CHECK_EQ(0, read_flag(t, 0x09));
	ATF_CHECK_EQ(0xf7, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x09));

	/* Reserved, Write Booster and Device Life Span flags */
	ATF_CHECK_EQ(0xfd,
	    query_code(t, UFSHCI_QUERY_OPCODE_READ_FLAG, 0x00, 0, 0, 0));
	ATF_CHECK_EQ(0xfd,
	    query_code(t, UFSHCI_QUERY_OPCODE_READ_FLAG, 0x05, 0, 0, 0));
	for (i = 0x0c; i <= 0xff; i++) {
		ATF_CHECK_EQ(0xfd,
		    query_code(t, UFSHCI_QUERY_OPCODE_READ_FLAG, i, 0, 0, 0));
		ATF_CHECK_EQ(0xfd,
		    write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, i));
	}
}

/* The model cannot purge, so it reports a general failure once. */
ATF_TC_WITHOUT_HEAD(flag_purge);
ATF_TC_BODY(flag_purge, tc)
{
	struct tctx *t;

	t = new_running("/a.img");
	ATF_CHECK_EQ(0, read_attr(t, 0x06));
	ATF_CHECK_EQ(0xf6,
	    query_code(t, UFSHCI_QUERY_OPCODE_READ_FLAG, 0x06, 0, 0, 0));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x06));
	ATF_CHECK_EQ(0, read_attr(t, 0x06));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x06));
	ATF_CHECK_EQ(0x05, read_attr(t, 0x06));
	ATF_CHECK_EQ(0, read_attr(t, 0x06));
}

ATF_TC_WITHOUT_HEAD(attr_ref_clk);
ATF_TC_BODY(attr_ref_clk, tc)
{
	struct tctx *t;

	t = new_running("/a.img");
	ATF_CHECK_EQ(1, read_attr(t, 0x0a));		/* 26 MHz */
	ATF_CHECK_EQ(0, write_attr(t, 0x0a, 0));
	ATF_CHECK_EQ(0, read_attr(t, 0x0a));
	ATF_CHECK_EQ(0, write_attr(t, 0x0a, 3));
	ATF_CHECK_EQ(0xfa, write_attr(t, 0x0a, 4));
	ATF_CHECK_EQ(0xfa, write_attr(t, 0x0a, 0x100));
	ATF_CHECK_EQ(3, read_attr(t, 0x0a));
}

/* UFS 2.2 table 14-27 */
ATF_TC_WITHOUT_HEAD(attributes);
ATF_TC_BODY(attributes, tc)
{
	/* The largest valid value of those that are written like a variable */
	static const struct {
		uint8_t		idn;
		uint32_t	def;
		uint32_t	max;
	} rw[] = {
		{ 0x00,	0,	2 },		/* bBootLunEn */
		{ 0x03,	0,	0x0f },		/* bActiveICCLevel */
		{ 0x0a,	1,	3 },		/* bRefClkFreq */
		{ 0x0d,	0,	0xffff },	/* wExceptionEventControl */
	};
	static const uint8_t ro[] = {
		0x02, 0x05, 0x06, 0x09, 0x0e, 0x17
	};
	static const uint8_t absent[] = {
		0x01, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16
	};
	uint8_t dev[89], geo[87];
	const uint8_t *desc;
	struct tctx *t;
	uint32_t idn;
	size_t i;

	t = new_running("/a.img");
	desc = read_desc(t, UFSHCI_DESC_TYPE_DEVICE, 0);
	ATF_REQUIRE(desc != NULL);
	memcpy(dev, desc, sizeof(dev));
	desc = read_desc(t, UFSHCI_DESC_TYPE_GEOMETRY, 0);
	ATF_REQUIRE(desc != NULL);
	memcpy(geo, desc, sizeof(geo));

	for (i = 0; i < nitems(rw); i++) {
		ATF_CHECK_EQ(rw[i].def, read_attr(t, rw[i].idn));
		ATF_CHECK_EQ(0, write_attr(t, rw[i].idn, rw[i].max));
		ATF_CHECK_EQ(0xfa, write_attr(t, rw[i].idn, rw[i].max + 1));
		ATF_CHECK_EQ(0xfa, write_attr(t, rw[i].idn, 0xffffffff));
		ATF_CHECK_EQ(rw[i].max, read_attr(t, rw[i].idn));
	}

	/* bMaxDataInSize, bMaxDataOutSize and bMaxNumOfRTT */
	ATF_CHECK_EQ(geo[GEO_OFF(bMaxInBufferSize)], read_attr(t, 0x07));
	ATF_CHECK_EQ(0xfa,
	    write_attr(t, 0x07, geo[GEO_OFF(bMaxInBufferSize)] + 1));
	ATF_CHECK_EQ(0, write_attr(t, 0x07, 8));
	ATF_CHECK_EQ(8, read_attr(t, 0x07));
	ATF_CHECK_EQ(geo[GEO_OFF(bMaxOutBufferSize)], read_attr(t, 0x08));
	ATF_CHECK_EQ(0xfa,
	    write_attr(t, 0x08, geo[GEO_OFF(bMaxOutBufferSize)] + 1));
	ATF_CHECK_EQ(0, write_attr(t, 0x08, 8));
	ATF_CHECK_EQ(8, read_attr(t, 0x08));
	ATF_CHECK_EQ(2, read_attr(t, 0x0c));
	ATF_CHECK_EQ(0xfa,
	    write_attr(t, 0x0c, dev[DEV_OFF(bDeviceRTTCap)] + 1));
	ATF_CHECK_EQ(0, write_attr(t, 0x0c, dev[DEV_OFF(bDeviceRTTCap)]));
	ATF_CHECK_EQ(dev[DEV_OFF(bDeviceRTTCap)], read_attr(t, 0x0c));

	/* bOutOfOrderDataEn is written once. */
	ATF_CHECK_EQ(0, read_attr(t, 0x04));
	ATF_CHECK_EQ(0xfa, write_attr(t, 0x04, 2));
	ATF_CHECK_EQ(0, write_attr(t, 0x04, 1));
	ATF_CHECK_EQ(0xf8, write_attr(t, 0x04, 0));
	ATF_CHECK_EQ(1, read_attr(t, 0x04));

	/* bConfigDescrLock: the LUs are configured on the host. */
	ATF_CHECK_EQ(1, read_attr(t, 0x0b));
	ATF_CHECK_EQ(0xf8, write_attr(t, 0x0b, 0));
	ATF_CHECK_EQ(1, read_attr(t, 0x0b));

	/* dSecondsPassed is write only. */
	ATF_CHECK_EQ(0, write_attr(t, 0x0f, 0xffffffff));
	ATF_CHECK_EQ(0xf6,
	    query_code(t, UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE, 0x0f, 0, 0, 0));

	ATF_CHECK_EQ(0x11, read_attr(t, 0x02));		/* Active */
	for (i = 0; i < nitems(ro); i++) {
		ATF_CHECK_EQ(ro[i] == 0x02 ? 0x11 : 0, read_attr(t, ro[i]));
		ATF_CHECK_EQ_MSG(0xf7, write_attr(t, ro[i], 0),
		    "attribute %02xh", ro[i]);
	}

	/* Reserved ones and those of FFU, PSA and Write Booster */
	for (i = 0; i < nitems(absent); i++)
		ATF_CHECK_EQ_MSG(0xfd, query_code(t,
		    UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE, absent[i], 0, 0, 0),
		    "attribute %02xh", absent[i]);
	for (idn = 0x18; idn <= 0xff; idn++) {
		if (idn == 0x30)	/* see attr_timestamp */
			continue;
		ATF_CHECK_EQ_MSG(0xfd, query_code(t,
		    UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE, idn, 0, 0, 0),
		    "attribute %02xh", idn);
		ATF_CHECK_EQ_MSG(0xfd, write_attr(t, idn, 0),
		    "attribute %02xh", idn);
	}
}

/* Reads all attributes up to 17h, also the response codes. */
static void
read_all_attrs(struct tctx *t, uint64_t values[0x18])
{
	const struct ufshci_query_response_upiu *resp;
	int idn;

	for (idn = 0; idn < 0x18; idn++) {
		/* The SELECTOR of wContextConf starts at 1. */
		resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST,
		    UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE, idn, 0, idn == 0x10, 0);
		values[idn] = (uint64_t)resp->header.response << 32 |
		    be32toh(resp->value_32);
	}
}

/* UFS 4.1 qTimestamp, which is write only and has 8 bytes */
ATF_TC_WITHOUT_HEAD(attr_timestamp);
ATF_TC_BODY(attr_timestamp, tc)
{
	static const uint64_t times[] = {
		0x18843ec8c2d3a4b5, 0, 1, 0xffffffff, 0x100000000,
		0x8000000000000000, 0xffffffffffffffff
	};
	static const struct {
		uint8_t	index;
		uint8_t	sel;
		uint8_t	code;
	} refused[] = {
		{ 1, 0, 0xfc }, { 0xff, 0, 0xfc }, { 0, 1, 0xfb },
		{ 0, 0xff, 0xfb }
	};
	const uint8_t func = UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST;
	const uint8_t rd = UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE;
	const uint8_t wr = UFSHCI_QUERY_OPCODE_WRITE_ATTRIBUTE;
	const struct ufshci_query_response_upiu *resp;
	uint64_t before[0x18], after[0x18];
	struct tctx *t;
	size_t i;
	int idn;

	t = new_running("/a.img");
	ATF_CHECK_EQ(0, write_attr(t, 0x03, 5));	/* bActiveICCLevel */
	ATF_CHECK_EQ(0, write_attr(t, 0x0a, 3));	/* bRefClkFreq */
	read_all_attrs(t, before);

	/* The response has all 8 bytes of the request. */
	for (i = 0; i < nitems(times); i++) {
		resp = query(t, func, wr, 0x30, 0, 0, times[i]);
		ATF_CHECK_EQ_MSG(0, resp->header.response, "case %zu", i);
		ATF_CHECK_EQ_MSG(times[i], be64toh(resp->value_64),
		    "case %zu", i);
	}

	/* A refused request has a value too, but its response has 0. */
	for (i = 0; i < nitems(refused); i++) {
		resp = query(t, func, wr, 0x30, refused[i].index,
		    refused[i].sel, times[0]);
		ATF_CHECK_EQ_MSG(refused[i].code, resp->header.response,
		    "case %zu", i);
		ATF_CHECK_EQ_MSG(0, resp->value_64, "case %zu", i);
	}
	resp = query(t, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST, rd, 0x30, 0, 0,
	    times[0]);
	ATF_CHECK_EQ(0xf6, resp->header.response);
	ATF_CHECK_EQ(0, resp->value_64);

	/* The others around it, such as 34h qDeviceLevelExceptionID */
	for (idn = 0x2f; idn <= 0x34; idn++) {
		if (idn == 0x30)
			continue;
		ATF_CHECK_EQ_MSG(0xfd, query_code(t, rd, idn, 0, 0, 0),
		    "attribute %02xh", idn);
		ATF_CHECK_EQ_MSG(0xfd, query(t, func, wr, idn, 0, 0,
		    times[0])->header.response, "attribute %02xh", idn);
	}

	/* No other attribute changes, and 04h can still be written once. */
	read_all_attrs(t, after);
	for (idn = 0; idn < 0x18; idn++)
		ATF_CHECK_EQ_MSG(before[idn], after[idn],
		    "attribute %02xh", idn);
	ATF_CHECK_EQ(0, write_attr(t, 0x04, 1));
}

/* INDEX and SELECTOR of UFS 2.2 tables 14-25 and 14-27 */
ATF_TC_WITHOUT_HEAD(query_index_selector);
ATF_TC_BODY(query_index_selector, tc)
{
	const uint8_t rd = UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE;
	const uint8_t wr = UFSHCI_QUERY_OPCODE_WRITE_ATTRIBUTE;
	struct tctx *t;

	t = new_running("/a.img");

	/* One element for the device */
	ATF_CHECK_EQ(0xfc, query_code(t, rd, 0x0a, 1, 0, 0));
	ATF_CHECK_EQ(0xfb, query_code(t, rd, 0x0a, 0, 1, 0));
	ATF_CHECK_EQ(0xfc, query_code(t, wr, 0x0a, 0xff, 0, 0));
	ATF_CHECK_EQ(0xfb, query_code(t, wr, 0x0a, 0, 0xff, 0));
	ATF_CHECK_EQ(1, read_attr(t, 0x0a));
	ATF_CHECK_EQ(0xfc,
	    query_code(t, UFSHCI_QUERY_OPCODE_READ_FLAG, 0x04, 1, 0, 0));
	ATF_CHECK_EQ(0xfb,
	    query_code(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x04, 0, 1, 0));
	ATF_CHECK_EQ(1, read_flag(t, 0x04));

	/* dDynCapNeeded has one for each LU. */
	ATF_CHECK_EQ(0, query_code(t, rd, 0x09, 7, 0, 0));
	ATF_CHECK_EQ(0xfc, query_code(t, rd, 0x09, 8, 0, 0));
	ATF_CHECK_EQ(0xfb, query_code(t, rd, 0x09, 7, 1, 0));

	/* wContextConf: LUN and context ID 1 to 15.  No LU has contexts. */
	ATF_CHECK_EQ(0, query_code(t, rd, 0x10, 0, 1, 0));
	ATF_CHECK_EQ(0, query_code(t, rd, 0x10, 7, 15, 0));
	ATF_CHECK_EQ(0xfc, query_code(t, rd, 0x10, 8, 1, 0));
	ATF_CHECK_EQ(0xfb, query_code(t, rd, 0x10, 0, 0, 0));
	ATF_CHECK_EQ(0xfb, query_code(t, rd, 0x10, 0, 16, 0));
	ATF_CHECK_EQ(0, query_code(t, wr, 0x10, 0, 1, 0));
	ATF_CHECK_EQ(0xfa, query_code(t, wr, 0x10, 0, 1, 1));
}

/* UFS 2.2 table 10-42 */
ATF_TC_WITHOUT_HEAD(query_errors);
ATF_TC_BODY(query_errors, tc)
{
	static const uint8_t attrs[] = {
		0x7f, 0x18, 0x19, 0x1a, 0x1b, 0x2c, 0x2d, 0x2e, 0x2f
	};
	static const uint8_t funcs[] = { 0x00, 0x02, 0x40, 0x80, 0xc0, 0xff };
	const uint8_t rd = UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST;
	const uint8_t wr = UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST;
	struct tctx *t;
	size_t i;
	int op;

	t = new_running("/a.img");
	for (i = 0; i < nitems(attrs); i++)
		ATF_CHECK_EQ_MSG(0xfd, query_code(t,
		    UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE, attrs[i], 0, 0, 0),
		    "attribute %02xh", attrs[i]);
	ATF_CHECK_EQ(0xfd,
	    query_code(t, UFSHCI_QUERY_OPCODE_READ_FLAG, 0x07, 0, 0, 0));
	ATF_CHECK_EQ(0xfd,
	    query_code(t, UFSHCI_QUERY_OPCODE_READ_FLAG, 0x13, 0, 0, 0));
	ATF_CHECK_EQ(0xfd, read_desc_code(t, 0x0a, 0, 0));
	ATF_CHECK_EQ(0xfd, read_desc_code(t, 0x03, 0, 0));
	ATF_CHECK_EQ(0xfd, read_desc_code(t, 0x06, 0, 0));
	ATF_CHECK_EQ(0xfd, read_desc_code(t, 0xff, 0, 0));
	ATF_CHECK_EQ(0, read_attr(t, 0x17));
	ATF_CHECK_EQ(0xf7, write_attr(t, 0x17, 0));
	ATF_CHECK_EQ(0xf7, write_attr(t, 0x02, 0x11));
	ATF_CHECK_EQ(0xf7, query_code(t, UFSHCI_QUERY_OPCODE_WRITE_DESCRIPTOR,
	    UFSHCI_DESC_TYPE_CONFIGURATION, 0, 0, 230));
	ATF_CHECK_EQ(0xfc, read_desc_code(t, UFSHCI_DESC_TYPE_UNIT, 8, 0));

	/* The opcode does not fit the function. */
	for (op = UFSHCI_QUERY_OPCODE_READ_DESCRIPTOR; op <= 0xff; op++) {
		if (op != UFSHCI_QUERY_OPCODE_READ_DESCRIPTOR &&
		    op != UFSHCI_QUERY_OPCODE_READ_ATTRIBUTE &&
		    op != UFSHCI_QUERY_OPCODE_READ_FLAG)
			ATF_CHECK_EQ_MSG(0xfe, query(t, rd, op, 1, 0, 0,
			    0)->header.response, "opcode %02xh", op);
		if (op != UFSHCI_QUERY_OPCODE_WRITE_DESCRIPTOR &&
		    op != UFSHCI_QUERY_OPCODE_WRITE_ATTRIBUTE &&
		    (op < UFSHCI_QUERY_OPCODE_SET_FLAG ||
		    op > UFSHCI_QUERY_OPCODE_TOGGLE_FLAG))
			ATF_CHECK_EQ_MSG(0xfe, query(t, wr, op, 1, 0, 0,
			    0)->header.response, "opcode %02xh", op);
	}
	for (i = 0; i < nitems(funcs); i++)
		ATF_CHECK_EQ_MSG(0xff, query(t, funcs[i],
		    UFSHCI_QUERY_OPCODE_READ_FLAG, 1, 0, 0,
		    0)->header.response, "function %02xh", funcs[i]);

	/* NOP is valid with both functions. */
	ATF_CHECK_EQ(0, query(t, rd, UFSHCI_QUERY_OPCODE_NOP, 0, 0, 0,
	    0)->header.response);
	ATF_CHECK_EQ(0, query(t, wr, UFSHCI_QUERY_OPCODE_NOP, 0, 0, 0,
	    0)->header.response);
}

/* No descriptor can be written, whatever the lengths in the request are. */
ATF_TC_WITHOUT_HEAD(desc_write);
ATF_TC_BODY(desc_write, tc)
{
	static const uint16_t lengths[] = { 0, 1, 230, 256, 480, 481, 0xffff };
	const struct ufshci_query_response_upiu *resp;
	struct ufshci_query_request_upiu *req;
	uint8_t before[230];
	const uint8_t *desc;
	struct tctx *t;
	size_t i;
	int idn;

	t = new_running("/a.img");
	desc = read_desc(t, UFSHCI_DESC_TYPE_CONFIGURATION, 0);
	ATF_REQUIRE(desc != NULL);
	memcpy(before, desc, sizeof(before));

	for (i = 0; i < nitems(lengths); i++) {
		t_query(t, 0, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST,
		    UFSHCI_QUERY_OPCODE_WRITE_DESCRIPTOR,
		    UFSHCI_DESC_TYPE_CONFIGURATION, 0, 0, lengths[i]);
		req = t_mem(t,
		    t_utrd(t, 0)->utp_command_descriptor_base_address);
		memset(req->command_data, 0x01, UFSHCI_UTP_XFER_REQ_SIZE - 32);
		if (i % 2 != 0)		/* LENGTH need not match */
			req->length = htobe16(2);
		t_ring(t, 1);
		check_completed(t, 0, 0);
		resp = (const void *)t_resp(t, 0);
		ATF_CHECK_EQ(0xf7, resp->header.response);
		ATF_CHECK_EQ(0, resp->header.data_segment_length);
	}
	desc = read_desc(t, UFSHCI_DESC_TYPE_CONFIGURATION, 0);
	ATF_REQUIRE(desc != NULL);
	ATF_CHECK_EQ(0, memcmp(before, desc, sizeof(before)));

	/* The others that exist, and two that do not */
	for (idn = 0; idn <= 0x0a; idn++)
		ATF_CHECK_EQ_MSG(idn == 0x03 || idn == 0x06 || idn == 0x0a ?
		    0xfd : 0xf7, query_code(t,
		    UFSHCI_QUERY_OPCODE_WRITE_DESCRIPTOR, idn, 0, 0, 2),
		    "descriptor %02xh", idn);
}

/* UFS 2.2 table 7-3, Host UniPro Warm Reset and EndPointReset */
ATF_TC_WITHOUT_HEAD(query_reset);
ATF_TC_BODY(query_reset, tc)
{
	struct ufs_dev *dev;
	struct tctx *t;

	t = new_running("/a.img");

	/* Persistent, write once and power on reset */
	ATF_CHECK_EQ(0, write_attr(t, 0x0a, 0));	/* bRefClkFreq */
	ATF_CHECK_EQ(0, write_attr(t, 0x00, 1));	/* bBootLunEn */
	ATF_CHECK_EQ(0, write_attr(t, 0x07, 8));	/* bMaxDataInSize */
	ATF_CHECK_EQ(0, write_attr(t, 0x0c, 1));	/* bMaxNumOfRTT */
	ATF_CHECK_EQ(0, write_attr(t, 0x04, 1));	/* bOutOfOrderDataEn */
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x02));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x03));
	/* Volatile */
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x04));
	ATF_CHECK_EQ(0, write_attr(t, 0x03, 5));	/* bActiveICCLevel */
	ATF_CHECK_EQ(0, write_attr(t, 0x0d, 4));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x06));
	/* Persistent, but cleared by the device */
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x08));

	dev = t_dev();
	ATF_REQUIRE(dev != NULL);
	ATF_CHECK_EQ(0x11, ufs_dev_power_mode(dev));
	ufs_dev_set_power_mode(dev, 0x22);
	ATF_CHECK_EQ(0x22, ufs_dev_power_mode(dev));
	ATF_CHECK_EQ(0x22, read_attr(t, 0x02));

	ufs_query_reset(dev, UFS_RESET_WARM);

	ATF_CHECK_EQ(0, read_attr(t, 0x0a));
	ATF_CHECK_EQ(1, read_attr(t, 0x00));
	ATF_CHECK_EQ(8, read_attr(t, 0x07));
	ATF_CHECK_EQ(1, read_attr(t, 0x0c));
	ATF_CHECK_EQ(1, read_attr(t, 0x04));
	ATF_CHECK_EQ(0xf8, write_attr(t, 0x04, 0));
	ATF_CHECK_EQ(1, read_flag(t, 0x02));
	ATF_CHECK_EQ(1, read_flag(t, 0x03));
	ATF_CHECK_EQ(0xf8, write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x03));

	ATF_CHECK_EQ(1, read_flag(t, 0x04));
	ATF_CHECK_EQ(0, read_attr(t, 0x03));
	ATF_CHECK_EQ(0, read_attr(t, 0x0d));
	ATF_CHECK_EQ(0, read_attr(t, 0x06));
	ATF_CHECK_EQ(0x11, read_attr(t, 0x02));

	/* 13.4.6.1.2: the removal starts and ends with an EndPointReset. */
	ATF_CHECK_EQ(1, read_flag(t, 0x08));
	ATF_CHECK_EQ(0, write_attr(t, 0x03, 5));
	ufs_query_reset(dev, UFS_RESET_ENDPOINT);
	ATF_CHECK_EQ(0, read_flag(t, 0x08));
	ATF_CHECK_EQ(0, read_attr(t, 0x03));
	ATF_CHECK_EQ(8, read_attr(t, 0x07));
}

/* UFS 2.2 10.7.10 */
ATF_TC_WITHOUT_HEAD(reject_upiu);
ATF_TC_BODY(reject_upiu, tc)
{
	/* A reserved code, and NOP OUT with the DD and with the HD bit */
	static const uint8_t types[] = { 0x1f, 0x40, 0x80 };
	struct ufshci_upiu_header *header;
	struct tctx *t;
	const uint8_t *resp;
	size_t i;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	for (i = 0; i < nitems(types); i++) {
		t_nop(t, 0);
		header = t_mem(t,
		    t_utrd(t, 0)->utp_command_descriptor_base_address);
		header->trans_type = types[i];
		header->lun = 5;
		header->task_tag = 0x21;
		header->iid = 3;
		t_ring(t, 1);
		check_completed(t, 0, 0);
		resp = t_resp(t, 0);
		ATF_CHECK_EQ(0x3f, resp[0]);
		ATF_CHECK_EQ(5, resp[2]);
		ATF_CHECK_EQ(0x21, resp[3]);
		ATF_CHECK_EQ(0x30, resp[4]);
		ATF_CHECK_EQ(1, resp[6]);		/* Target Failure */
		ATF_CHECK_EQ(1, resp[12]);	/* Invalid Transaction Type */
	}
}

/* Ends a held task the way the device layer does. */
static void
finish(struct tctx *t, struct ufs_task *task, enum ufs_outcome outcome,
    uint8_t ocs)
{

	task->outcome = outcome;
	task->ocs = ocs;
	if (outcome == UFS_OUT_RESPONSE) {
		memset(task->resp, 0x77, UFS_UPIU_SIZE);
		task->resp_len = UFS_UPIU_SIZE;
	}
	ufshci_dev_enter(t->pi->pi_arg);
	ufshci_task_done(t->pi->pi_arg, task);
	ufshci_dev_leave(t->pi->pi_arg);
}

/* A slot belongs to the controller until its UTRLDBR bit is cleared. */
ATF_TC_WITHOUT_HEAD(slot_ownership);
ATF_TC_BODY(slot_ownership, tc)
{
	struct ufs_task *task;
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	(void)t_irqs(t);
	t_hold(NULL, NULL);

	t_nop(t, 0);
	t_ring(t, 1);
	task = t_held(0);
	ATF_REQUIRE(task != NULL);
	check_unanswered(t, 0);

	/* A second write of the bit starts nothing. */
	t_ring(t, 1);
	ATF_CHECK_EQ(NULL, t_held(1));
	t_nop(t, 1);
	t_ring(t, 0x3);
	ATF_REQUIRE(t_held(1) != NULL);
	ATF_CHECK(t_held(1) != task);
	ATF_CHECK_EQ(NULL, t_held(2));
	ATF_CHECK_EQ(0x3, t_rd(t, 0x58));

	/* Completions may come in any order. */
	finish(t, t_held(1), UFS_OUT_RESPONSE, 0);
	check_completed(t, 1, 0);
	check_unanswered(t, 0);
	finish(t, task, UFS_OUT_RESPONSE, 0);
	check_completed(t, 0, 0);
	ATF_CHECK_EQ(2, t_irqs(t));

	t_nop(t, 0);
	t_ring(t, 1);
	ATF_CHECK_EQ(task, t_held(2));
}

ATF_TC_WITHOUT_HEAD(task_outcomes);
ATF_TC_BODY(task_outcomes, tc)
{
	struct ufshci_utp_xfer_req_desc *utrd;
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	t_hold(NULL, NULL);

	/* The UTRD is not read again after the slot was accepted. */
	t_nop(t, 0);
	t_ring(t, 1);
	ATF_REQUIRE(t_held(0) != NULL);
	utrd = t_utrd(t, 0);
	utrd->interrupt = 0;
	utrd->utp_command_descriptor_base_address = T_MEM_SIZE;
	utrd->response_upiu_offset = 0xffff;
	utrd->response_upiu_length = 0;
	finish(t, t_held(0), UFS_OUT_RESPONSE, 0);
	check_completed(t, 0, 0);
	ATF_CHECK_EQ(0x77, t_resp(t, 0)[0]);
	ATF_CHECK_EQ(0x77, t_resp(t, 0)[31]);
	ATF_CHECK_EQ(0, t_resp(t, 0)[32]);
	ATF_CHECK_EQ(1, t_rd(t, 0x20));
	t_wr(t, 0x20, 1);

	/* An OCS without a response UPIU, and UTRCS although I = 0 */
	t_nop(t, 1);
	t_utrd(t, 1)->interrupt = 0;
	t_ring(t, 1u << 1);
	ATF_REQUIRE(t_held(1) != NULL);
	finish(t, t_held(1), UFS_OUT_OCS, 0x03);
	check_completed(t, 1, 0x03);
	ATF_CHECK_EQ(0, t_resp(t, 1)[0]);
	ATF_CHECK_EQ(1, t_rd(t, 0x20));
	t_wr(t, 0x20, 1);

	/* An aborted task leaves no trace but the doorbell bit. */
	(void)t_irqs(t);
	t_nop(t, 2);
	t_ring(t, 1u << 2);
	ATF_REQUIRE(t_held(2) != NULL);
	finish(t, t_held(2), UFS_OUT_ABORTED, 0);
	check_unanswered(t, 2);
	ATF_CHECK_EQ(0, t_resp(t, 2)[0]);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_irqs(t));
	t_ring(t, 1u << 2);
	ATF_CHECK_EQ(NULL, t_held(3));
}

/* The data segment is copied as far as the task can hold it. */
ATF_TC_WITHOUT_HEAD(request_copy);
ATF_TC_BODY(request_copy, tc)
{
	struct ufshci_query_request_upiu *upiu;
	struct ufs_task *task;
	struct tctx *t;
	int i;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	t_hold(NULL, NULL);

	t_query(t, 0, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST,
	    UFSHCI_QUERY_OPCODE_WRITE_DESCRIPTOR, 1, 0, 0, 0xffff);
	upiu = t_mem(t, t_utrd(t, 0)->utp_command_descriptor_base_address);
	memset(upiu->command_data, 0x5a, 480);
	t_ring(t, 1);
	task = t_held(0);
	ATF_REQUIRE(task != NULL);
	ATF_CHECK_EQ(0, memcmp(upiu, task->req, sizeof(task->req)));
	finish(t, task, UFS_OUT_RESPONSE, 0);
	check_completed(t, 0, 0);

	/* What the request does not have is 0, also after a longer one. */
	t_query(t, 0, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST,
	    UFSHCI_QUERY_OPCODE_WRITE_DESCRIPTOR, 1, 0, 0, 3);
	memset(upiu->command_data, 0x5a, 480);
	t_ring(t, 1);
	ATF_REQUIRE_EQ(task, t_held(1));
	ATF_CHECK_EQ(0, memcmp(upiu, task->req, 32 + 3));
	for (i = 32 + 3; i < UFSHCI_UTP_XFER_REQ_SIZE; i++)
		ATF_REQUIRE_EQ_MSG(0, task->req[i], "byte %d", i);
}

/* Any thread can raise it, also when the lists are stopped already. */
ATF_TC_WITHOUT_HEAD(bus_error_late);
ATF_TC_BODY(bus_error_late, tc)
{
	struct tctx *t;
	int slot;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	t_hold(NULL, NULL);

	for (slot = 0; slot < 3; slot++) {
		t_nop(t, slot);
		if (slot != 1)
			t_utrd(t, slot)->response_upiu_offset = 0xffff;
		t_utrd(t, slot)->utp_command_descriptor_base_address =
		    T_MEM_SIZE - 128;
	}
	t_utrd(t, 1)->response_upiu_offset = 32 / 4;
	t_ring(t, 0x7);
	ATF_REQUIRE(t_held(2) != NULL);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	(void)t_irqs(t);

	for (slot = 0; slot < 3; slot += 2) {
		finish(t, t_held(slot), UFS_OUT_RESPONSE, 0);
		ATF_CHECK_EQ(1u << 17, t_rd(t, 0x20));
		ATF_CHECK_EQ(1, t_irqs(t));
		ATF_CHECK_EQ(0, t_rd(t, 0x60));
		check_unanswered(t, slot);
		t_wr(t, 0x20, 1u << 17);
	}
	/* The one that was running still completes, UFSHCI 5.4.5. */
	finish(t, t_held(1), UFS_OUT_RESPONSE, 0);
	check_completed(t, 1, 0);
}

/*
 * Starts a reset while a request runs.  It is not complete before that request
 * has ended, and the guest cannot enable the controller before.
 */
static void *
start_reset(void *arg)
{
	struct tctx *t = arg;

	t_wr(t, 0x34, 0);
	ATF_CHECK_EQ(1, t_rd(t, 0x34));
	t_wr(t, 0x34, 1);
	ATF_CHECK_EQ(1, t_rd(t, 0x34));
	return (NULL);
}

struct vcpu {
	void		*(*func)(void *);
	void		*arg;
	sem_t		returned;
};

static void *
vcpu_main(void *arg)
{
	struct vcpu *vcpu = arg;

	(void)vcpu->func(vcpu->arg);
	ATF_REQUIRE_EQ(0, sem_post(&vcpu->returned));
	return (NULL);
}

/* Waits for another thread.  Even a slow host needs less time than this. */
static void
wait_for(sem_t *sem)
{
	const struct timespec limit = { .tv_sec = 60 };

	ATF_REQUIRE_EQ_MSG(0, sem_clockwait_np(sem, CLOCK_MONOTONIC, 0, &limit,
	    NULL), "the other vCPU does not get here");
}

/* Runs func in another thread, which must not have to wait for this one. */
static void
run_on_other_vcpu(void *(*func)(void *), void *arg)
{
	struct vcpu vcpu = { .func = func, .arg = arg };
	pthread_t thread;

	ATF_REQUIRE_EQ(0, sem_init(&vcpu.returned, 0, 0));
	ATF_REQUIRE_EQ(0, pthread_create(&thread, NULL, vcpu_main, &vcpu));
	/* The thread sanitizer does not support pthread_timedjoin_np(). */
	wait_for(&vcpu.returned);
	ATF_REQUIRE_EQ(0, pthread_join(thread, NULL));
	sem_destroy(&vcpu.returned);
}

/* Ends only if the controller lock is free. */
static void
reset_on_other_vcpu(void *arg)
{

	run_on_other_vcpu(start_reset, arg);
}

/*
 * Checks that a reset is complete, and that the lists run after it and show
 * nothing of a request from before.
 */
static void
check_after_reset(struct tctx *t)
{

	ATF_CHECK_EQ(0, t_rd(t, 0x34));
	t_up(t);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(1, t_rd(t, 0x60));
	ATF_CHECK_EQ(0, t_rd(t, 0x64));
	ATF_CHECK_EQ(0, t_rd(t, 0x78));
	ATF_CHECK_EQ(1, t_rd(t, 0x80));
	ATF_CHECK_EQ(0, t_irqs(t));
}

/* A reset while slot 1 is given to the device layer */
ATF_TC_WITHOUT_HEAD(reset_outstanding);
ATF_TC_BODY(reset_outstanding, tc)
{
	struct ufs_task *task;
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_hold(reset_on_other_vcpu, t);
	t_nop(t, 1);
	t_nop(t, 5);
	t_ring(t, 0x22);
	task = t_held(0);
	ATF_REQUIRE(task != NULL);

	/* The reset dropped slot 5, which was accepted but not started. */
	ATF_CHECK_EQ(NULL, t_held(1));
	ATF_CHECK_EQ(1, t_rd(t, 0x34));
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(0x0f, t_utrd(t, 5)->overall_command_status);

	/* A task that still runs is not used for a new request. */
	t_hold(NULL, NULL);
	t_ring(t, 1u << 1);
	ATF_CHECK_EQ(NULL, t_held(1));

	/* The old request ends without a trace, whatever its outcome is. */
	(void)t_irqs(t);
	finish(t, task, UFS_OUT_RESPONSE, 0);
	ATF_CHECK_EQ(0x0f, t_utrd(t, 1)->overall_command_status);
	ATF_CHECK_EQ(0, t_resp(t, 1)[0]);
	check_after_reset(t);

	/* Both slots work again. */
	t_ring(t, 0x22);
	ATF_REQUIRE_EQ(task, t_held(1));
	ATF_REQUIRE(t_held(2) != NULL);
	finish(t, t_held(1), UFS_OUT_RESPONSE, 0);
	finish(t, t_held(2), UFS_OUT_RESPONSE, 0);
	check_completed(t, 1, 0);
	check_completed(t, 5, 0);
}

/* A reset while the controller reads a request or writes an answer */
ATF_TC_WITHOUT_HEAD(reset_during_access);
ATF_TC_BODY(reset_during_access, tc)
{
	struct ufshci_utp_xfer_req_desc *utrd;
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);

	t_nop(t, 0);
	t_on_map(reset_on_other_vcpu, t);
	t_ring(t, 1);
	ATF_CHECK_EQ(0x0f, t_utrd(t, 0)->overall_command_status);
	check_after_reset(t);

	/* A bad address from before the reset is not a new bus error. */
	t_wr(t, 0x50, 0x40000000);			/* UTRLBA */
	t_on_map(reset_on_other_vcpu, t);
	t_ring(t, 1);
	check_after_reset(t);

	(void)nop_at(t, T_MEM_SIZE);
	t_on_map(reset_on_other_vcpu, t);
	t_ring(t, 1);
	check_after_reset(t);

	t_hold(NULL, NULL);
	t_nop(t, 0);
	t_ring(t, 1);
	ATF_REQUIRE(t_held(0) != NULL);
	t_on_map(reset_on_other_vcpu, t);
	finish(t, t_held(0), UFS_OUT_RESPONSE, 0);
	check_after_reset(t);

	utrd = nop_at(t, T_MEM_SIZE - 128);
	utrd->response_upiu_offset = 128 / 4;
	t_ring(t, 1);
	ATF_REQUIRE(t_held(1) != NULL);
	t_on_map(reset_on_other_vcpu, t);
	finish(t, t_held(1), UFS_OUT_RESPONSE, 0);
	check_after_reset(t);

	/* The slot is not blocked. */
	t_nop(t, 0);
	t_ring(t, 1);
	ATF_REQUIRE(t_held(2) != NULL);
	finish(t, t_held(2), UFS_OUT_RESPONSE, 0);
	check_completed(t, 0, 0);
}

/* The result of the last next_iov() */
static struct iovec iov[BLOCKIF_IOV_MAX + 1];
static int iovcnt;
static size_t iovlen;

static enum ufs_xfer
next_iov(struct tctx *t, struct ufs_task *task, size_t want)
{
	enum ufs_xfer error;
	size_t sum;
	int i;

	memset(iov, 0, sizeof(iov));
	iovcnt = -1;
	iovlen = 1;
	error = ufshci_task_iov(t->pi->pi_arg, task, want, iov, &iovcnt,
	    &iovlen);
	ATF_REQUIRE_EQ(NULL, iov[BLOCKIF_IOV_MAX].iov_base);
	if (error != UFS_XFER_OK) {
		ATF_CHECK_EQ(0, iovcnt);
		ATF_CHECK_EQ(0, iovlen);
		return (error);
	}
	ATF_REQUIRE(iovcnt >= 0 && iovcnt <= BLOCKIF_IOV_MAX);
	for (i = 0, sum = 0; i < iovcnt; i++)
		sum += iov[i].iov_len;
	ATF_REQUIRE_EQ(iovlen, sum);
	return (error);
}

/* Checks n entries of iov[], which are stride bytes apart in guest memory. */
static void
check_iov(struct tctx *t, int first, int n, uint64_t gpa, size_t len,
    uint64_t stride)
{
	int i;

	for (i = 0; i < n; i++, gpa += stride) {
		ATF_REQUIRE_EQ_MSG(t_mem(t, gpa), iov[first + i].iov_base,
		    "address of entry %d", first + i);
		ATF_REQUIRE_EQ_MSG(len, iov[first + i].iov_len,
		    "length of entry %d", first + i);
	}
}

/* The PRDT of a slot, where t_nop() puts it */
static struct ufshci_prdt_entry *
prdt_of(struct tctx *t, int slot)
{
	struct ufshci_utp_xfer_req_desc *utrd = t_utrd(t, slot);

	return (t_mem(t, utrd->utp_command_descriptor_base_address +
	    utrd->prdt_offset * 4));
}

/* t_prdt() for CONFIG.2DWPRDTEN = 1 */
static void
prdt_2dw_fill(struct tctx *t, int slot, int n, uint64_t addr, uint64_t stride,
    uint8_t cds, uint16_t ldbc)
{
	uint32_t *dw;
	int i;

	dw = (void *)prdt_of(t, slot);
	for (i = 0; i < n; i++, addr += stride) {
		*dw++ = addr;
		*dw++ = addr >> 32;
	}
	t_utrd(t, slot)->prdt_length = n;
	t_utrd(t, slot)->common_data_size = cds;
	t_utrd(t, slot)->last_data_byte_count = ldbc;
}

/* A device whose slot 0 has a request.  The tests take the tasks. */
static struct tctx *
prdt_new(void)
{
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	t_hold(NULL, NULL);
	t_nop(t, 0);
	return (t);
}

/* Rings slot 0 and returns its task. */
static struct ufs_task *
take_task(struct tctx *t)
{
	int n;

	for (n = 0; t_held(n) != NULL; n++)
		continue;
	t_ring(t, 1);
	ATF_REQUIRE(t_held(n) != NULL);
	return (t_held(n));
}

static void
complete(struct tctx *t, struct ufs_task *task)
{

	finish(t, task, UFS_OUT_RESPONSE, 0);
	check_completed(t, 0, 0);
}

/* UFSHCI 6.1.2 */
ATF_TC_WITHOUT_HEAD(prdt_4dw);
ATF_TC_BODY(prdt_4dw, tc)
{
	struct ufshci_prdt_entry *prdt;
	struct ufs_task *task;
	struct tctx *t;

	t = prdt_new();
	t_prdt(t, 0, 2, T_DATA, 4096, 8192);
	/* Only the 2DW format has these, and an entry has reserved bits. */
	t_utrd(t, 0)->common_data_size = 0xff;
	t_utrd(t, 0)->last_data_byte_count = 1;
	prdt = prdt_of(t, 0);
	prdt[1].reserved = 0xffffffff;
	prdt[1].data_byte_count |= 0xfffc0000;
	task = take_task(t);
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 8192));
	ATF_CHECK_EQ(2, iovcnt);
	ATF_CHECK_EQ(8192, iovlen);
	check_iov(t, 0, 2, T_DATA, 4096, 8192);
	/* The table ends here. */
	ATF_CHECK_EQ(UFS_XFER_SHORT, next_iov(t, task, 4096));
	complete(t, task);

	/* The largest entries, the second one is cut. */
	t_prdt(t, 0, 2, T_DATA, 256 * 1024, 512 * 1024);
	ATF_REQUIRE_EQ(task, take_task(t));
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 300 * 1024));
	ATF_CHECK_EQ(2, iovcnt);
	ATF_CHECK_EQ(300 * 1024, iovlen);
	check_iov(t, 0, 1, T_DATA, 256 * 1024, 0);
	check_iov(t, 1, 1, T_DATA + 512 * 1024, 44 * 1024, 0);
	complete(t, task);

	/* A new request starts at the first entry. */
	ATF_REQUIRE_EQ(task, take_task(t));
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 4096));
	ATF_CHECK_EQ(1, iovcnt);
	ATF_CHECK_EQ(4096, iovlen);
	check_iov(t, 0, 1, T_DATA, 4096, 0);
}

/* UFSHCI 5.9.1, 6.1.1 and 6.1.2 */
ATF_TC_WITHOUT_HEAD(prdt_2dw);
ATF_TC_BODY(prdt_2dw, tc)
{
	struct ufs_task *task;
	struct tctx *t;

	t = prdt_new();
	t_wr(t, 0x300, 4);

	prdt_2dw_fill(t, 0, 3, T_DATA, 8192, 1, 1023);
	task = take_task(t);
	/* The request keeps the format it was started with. */
	t_wr(t, 0x300, 0);
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 12288));
	ATF_CHECK_EQ(3, iovcnt);
	ATF_CHECK_EQ(12288, iovlen);
	check_iov(t, 0, 3, T_DATA, 4096, 8192);
	complete(t, task);
	t_wr(t, 0x300, 4);

	t_utrd(t, 0)->last_data_byte_count = 511;
	(void)take_task(t);
	ATF_CHECK_EQ(UFS_XFER_SHORT, next_iov(t, task, 12288));
	complete(t, task);

	/* The largest sizes */
	prdt_2dw_fill(t, 0, 2, T_DATA, 0x100000, 64, 0xffff);
	(void)take_task(t);
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 512 * 1024));
	ATF_CHECK_EQ(2, iovcnt);
	ATF_CHECK_EQ(512 * 1024, iovlen);
	check_iov(t, 0, 2, T_DATA, 256 * 1024, 0x100000);
	complete(t, task);

	/* CDS does not apply to the last entry, here the only one. */
	prdt_2dw_fill(t, 0, 1, T_DATA, 0, 0, 1023);
	(void)take_task(t);
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 4096));
	ATF_CHECK_EQ(1, iovcnt);
	check_iov(t, 0, 1, T_DATA, 4096, 0);
	complete(t, task);

	/* LDBC applies to the last entry of the table, not of a piece. */
	prdt_2dw_fill(t, 0, 129, T_DATA, 12288, 3, 2047);
	(void)take_task(t);
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 128 * 12288 + 8192));
	ATF_CHECK_EQ(128, iovcnt);
	ATF_CHECK_EQ(128 * 12288, iovlen);
	check_iov(t, 0, 128, T_DATA, 12288, 12288);
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 8192));
	ATF_CHECK_EQ(1, iovcnt);
	ATF_CHECK_EQ(8192, iovlen);
	check_iov(t, 0, 1, T_DATA + 128 * 12288, 8192, 0);
	ATF_CHECK_EQ(UFS_XFER_SHORT, next_iov(t, task, 4096));
}

ATF_TC_WITHOUT_HEAD(prdt_split_300);
ATF_TC_BODY(prdt_split_300, tc)
{
	struct ufs_task *task;
	struct tctx *t;

	t = prdt_new();
	t_prdt(t, 0, 300, T_DATA, 4096, 8192);
	task = take_task(t);

	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 1228800));
	ATF_CHECK_EQ(128, iovcnt);
	ATF_CHECK_EQ(128 * 4096, iovlen);
	check_iov(t, 0, 128, T_DATA, 4096, 8192);

	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 172 * 4096));
	ATF_CHECK_EQ(128, iovcnt);
	ATF_CHECK_EQ(128 * 4096, iovlen);
	check_iov(t, 0, 128, T_DATA + 128 * 8192, 4096, 8192);

	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 44 * 4096));
	ATF_CHECK_EQ(44, iovcnt);
	ATF_CHECK_EQ(44 * 4096, iovlen);
	check_iov(t, 0, 44, T_DATA + 256 * 8192, 4096, 8192);
	ATF_CHECK_EQ(UFS_XFER_SHORT, next_iov(t, task, 4096));
}

/* 1 MiB that starts 512 bytes after a page boundary */
ATF_TC_WITHOUT_HEAD(prdt_unaligned_start);
ATF_TC_BODY(prdt_unaligned_start, tc)
{
	struct ufshci_prdt_entry *prdt;
	struct ufs_task *task;
	struct tctx *t;
	uint64_t gpa;

	t = prdt_new();
	t_prdt(t, 0, 257, T_DATA, 4096, 8192);
	prdt = prdt_of(t, 0);
	prdt[0].data_base_address += 512;
	prdt[0].data_byte_count = 3584 - 1;
	prdt[256].data_byte_count = 512 - 1;
	task = take_task(t);

	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 1048576));
	ATF_CHECK_EQ(128, iovcnt);
	ATF_CHECK_EQ(520192, iovlen);	/* 3584 + 127 * 4096, rounded down */
	check_iov(t, 0, 1, T_DATA + 512, 3584, 0);
	check_iov(t, 1, 126, T_DATA + 8192, 4096, 8192);
	gpa = T_DATA + 127 * 8192;
	check_iov(t, 127, 1, gpa, 512, 0);

	/* An entry is read once, so the guest can no longer change these. */
	memset(prdt, 0xff, 128 * sizeof(*prdt));
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 1048576 - 520192));
	ATF_CHECK_EQ(128, iovcnt);
	ATF_CHECK_EQ(520192, iovlen);
	check_iov(t, 0, 1, gpa + 512, 3584, 0);
	check_iov(t, 1, 126, gpa + 8192, 4096, 8192);
	gpa += 127 * 8192;
	check_iov(t, 127, 1, gpa, 512, 0);

	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 8192));
	ATF_CHECK_EQ(3, iovcnt);
	ATF_CHECK_EQ(8192, iovlen);
	check_iov(t, 0, 1, gpa + 512, 3584, 0);
	check_iov(t, 1, 1, gpa + 8192, 4096, 0);
	check_iov(t, 2, 1, gpa + 2 * 8192, 512, 0);
	ATF_CHECK_EQ(UFS_XFER_SHORT, next_iov(t, task, 4096));
}

/* 128 entries that hold less than one block */
ATF_TC_WITHOUT_HEAD(prdt_tiny);
ATF_TC_BODY(prdt_tiny, tc)
{
	struct ufs_task *task;
	struct tctx *t;
	uint8_t *guest;
	int i, to_guest;

	t = prdt_new();
	guest = t_mem(t, T_DATA);
	for (to_guest = 0; to_guest < 2; to_guest++) {
		t_prdt(t, 0, 1024, T_DATA, 4, 8);
		task = take_task(t);
		for (i = 0; i < 4096; i++)
			task->bounce[i] = to_guest ? i % 251 : 0xee;
		for (i = 0; i < 8192; i++)
			guest[i] = to_guest ? 0xee : i % 251;

		/* The rounding to 0 must not lose the entries. */
		for (i = 0; i < 2; i++) {
			ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 4096));
			ATF_CHECK_EQ(0, iovcnt);
			ATF_CHECK_EQ(0, iovlen);
		}
		ATF_REQUIRE_EQ(UFS_XFER_OK, ufshci_task_copy(t->pi->pi_arg,
		    task, task->bounce, 4096, to_guest));
		for (i = 0; i < 4096; i++) {
			ATF_REQUIRE_EQ_MSG(to_guest ? i % 251 :
			    (i / 4 * 8 + i % 4) % 251, task->bounce[i],
			    "byte %d", i);
			ATF_REQUIRE_EQ_MSG(task->bounce[i],
			    guest[i / 4 * 8 + i % 4], "byte %d", i);
			if (to_guest)
				ATF_REQUIRE_EQ(0xee,
				    guest[i / 4 * 8 + 4 + i % 4]);
		}
		ATF_CHECK_EQ(UFS_XFER_SHORT, ufshci_task_copy(t->pi->pi_arg,
		    task, task->bounce, 1, to_guest));
		complete(t, task);
	}
}

/* Both functions move one position, by any number of bytes. */
ATF_TC_WITHOUT_HEAD(prdt_mixed);
ATF_TC_BODY(prdt_mixed, tc)
{
	struct ufs_task *task;
	struct tctx *t;
	uint8_t buf[8192];
	uint8_t *guest;
	int i;

	t = prdt_new();
	t_prdt(t, 0, 3, T_DATA, 8192, 16384);
	guest = t_mem(t, T_DATA);
	for (i = 0; i < 3 * 16384; i++)
		guest[i] = i % 251;
	task = take_task(t);

	/* want ends in the middle of an entry. */
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 4096));
	ATF_CHECK_EQ(1, iovcnt);
	ATF_CHECK_EQ(4096, iovlen);
	check_iov(t, 0, 1, T_DATA, 4096, 0);

	/* Less than a block, from an entry that has more */
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 4095));
	ATF_CHECK_EQ(0, iovcnt);
	ATF_CHECK_EQ(0, iovlen);
	ATF_REQUIRE_EQ(UFS_XFER_OK, ufshci_task_copy(t->pi->pi_arg, task, buf,
	    0, false));
	ATF_REQUIRE_EQ(UFS_XFER_OK, ufshci_task_copy(t->pi->pi_arg, task, buf,
	    5, false));
	ATF_CHECK_EQ(0, memcmp(buf, guest + 4096, 5));

	/* The rest of entry 0 and the start of entry 1 */
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 8191));
	ATF_CHECK_EQ(2, iovcnt);
	ATF_CHECK_EQ(4096, iovlen);
	check_iov(t, 0, 1, T_DATA + 4096 + 5, 4091, 0);
	check_iov(t, 1, 1, T_DATA + 16384, 5, 0);

	/* A copy to the guest from entry 1 into entry 2 */
	memset(buf, 0xee, sizeof(buf));
	ATF_REQUIRE_EQ(UFS_XFER_OK, ufshci_task_copy(t->pi->pi_arg, task, buf,
	    8192, true));
	ATF_CHECK_EQ((16384 + 4) % 251, guest[16384 + 4]);
	ATF_CHECK_EQ(0, memcmp(buf, guest + 16384 + 5, 8187));
	ATF_CHECK_EQ((16384 + 8192) % 251, guest[16384 + 8192]);
	ATF_CHECK_EQ(0, memcmp(buf, guest + 32768, 5));
	ATF_CHECK_EQ((32768 + 5) % 251, guest[32768 + 5]);

	/* 8187 bytes are left, so the copy ends early, after moving them. */
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 4096));
	ATF_CHECK_EQ(1, iovcnt);
	check_iov(t, 0, 1, T_DATA + 32768 + 5, 4096, 0);
	memset(buf, 0, sizeof(buf));
	ATF_CHECK_EQ(UFS_XFER_SHORT, ufshci_task_copy(t->pi->pi_arg, task, buf,
	    4092, false));
	ATF_CHECK_EQ(0, memcmp(buf, guest + 32768 + 5 + 4096, 4091));
	ATF_CHECK_EQ(0, buf[4091]);
}

/*
 * Runs the request in slot 0 and moves want bytes with ufshci_task_iov() or
 * ufshci_task_copy(), which must fail with error.
 */
static void
check_xfer_error(struct tctx *t, bool copy, size_t want, enum ufs_xfer error)
{
	static uint8_t buf[16384];
	struct ufs_task *task;
	uint8_t ocs;

	ATF_REQUIRE(want <= sizeof(buf));
	t_utrd(t, 0)->overall_command_status = 0x0f;
	task = take_task(t);
	ATF_CHECK_EQ(error, copy ?
	    ufshci_task_copy(t->pi->pi_arg, task, buf, want, true) :
	    next_iov(t, task, want));

	if (error != UFS_XFER_BUS_ERROR) {
		ATF_CHECK_EQ(0, t_rd(t, 0x20) & (1u << 17));
		ATF_CHECK_EQ(1, t_rd(t, 0x60));
		ocs = error == UFS_XFER_BAD_PRDT ? 0x02 : 0x03;
		finish(t, task, UFS_OUT_OCS, ocs);
		check_completed(t, 0, ocs);
		return;
	}
	ATF_CHECK_EQ(1u << 17, t_rd(t, 0x20) & (1u << 17));	/* SBFES */
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	ATF_CHECK_EQ(0, t_rd(t, 0x80));
	finish(t, task, UFS_OUT_ABORTED, 0);
	check_unanswered(t, 0);
	t_wr(t, 0x34, 0);
	t_up(t);
}

ATF_TC_WITHOUT_HEAD(prdt_errors);
ATF_TC_BODY(prdt_errors, tc)
{
	struct ufshci_prdt_entry *prdt;
	struct tctx *t;
	uint32_t low;
	int copy;

	t = prdt_new();
	prdt = prdt_of(t, 0);
	for (copy = 0; copy < 2; copy++) {
		/* Hash value entries (bit 0), and addresses not aligned */
		for (low = 1; low < 4; low++) {
			t_prdt(t, 0, 2, T_DATA, 4096, 8192);
			prdt[1].data_base_address |= low;
			check_xfer_error(t, copy, 8192, UFS_XFER_BAD_PRDT);
		}

		/* A table that is too short, or empty */
		t_prdt(t, 0, 2, T_DATA, 4096, 8192);
		check_xfer_error(t, copy, 12288, UFS_XFER_SHORT);
		t_prdt(t, 0, 0, 0, 0, 0);
		check_xfer_error(t, copy, 4096, UFS_XFER_SHORT);

		/* The first address after guest memory, and one of 64 bits */
		t_prdt(t, 0, 2, T_MEM_SIZE - 4096, 4096, 4096);
		check_xfer_error(t, copy, 8192, UFS_XFER_BUS_ERROR);
		t_prdt(t, 0, 1, 2 * T_HIGH + T_DATA, 4096, 0);
		check_xfer_error(t, copy, 4096, UFS_XFER_BUS_ERROR);

		/* An entry that ends 4 bytes after guest memory */
		t_prdt(t, 0, 1, T_MEM_SIZE - 4092, 4096, 0);
		check_xfer_error(t, copy, 4096, UFS_XFER_BUS_ERROR);
		/* One that wraps around to address 0 */
		t_prdt(t, 0, 1, -4096ull, 8192, 0);
		check_xfer_error(t, copy, 8192, UFS_XFER_BUS_ERROR);
	}
}

/* Bits 1:0 of a byte count are read as 11b, whatever the guest wrote. */
ATF_TC_WITHOUT_HEAD(prdt_low_bits);
ATF_TC_BODY(prdt_low_bits, tc)
{
	struct ufshci_prdt_entry *prdt;
	struct ufs_task *task;
	struct tctx *t;
	uint8_t buf[3 * 64 + 1];
	uint8_t *guest;
	uint32_t low;
	int i, to_guest;

	t = prdt_new();
	prdt = prdt_of(t, 0);
	guest = t_mem(t, T_DATA);
	for (low = 0; low < 3; low++) {
		/* Every entry, not only the last one */
		t_prdt(t, 0, 3, T_DATA, 4096, 8192);
		for (i = 0; i < 3; i++)
			prdt[i].data_byte_count = 0xffc | low;
		task = take_task(t);
		ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 12288));
		ATF_CHECK_EQ(3, iovcnt);
		ATF_CHECK_EQ(12288, iovlen);
		check_iov(t, 0, 3, T_DATA, 4096, 8192);
		ATF_CHECK_EQ(UFS_XFER_SHORT, next_iov(t, task, 4096));
		complete(t, task);

		/* The largest length is still 256 KiB, the smallest is 4. */
		t_prdt(t, 0, 2, T_DATA, 4, 512 * 1024);
		prdt[0].data_byte_count = 0xfffffffc | low;
		prdt[1].data_byte_count = low;
		(void)take_task(t);
		ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 256 * 1024));
		ATF_CHECK_EQ(1, iovcnt);
		check_iov(t, 0, 1, T_DATA, 256 * 1024, 0);
		ATF_CHECK_EQ(UFS_XFER_OK, ufshci_task_copy(t->pi->pi_arg,
		    task, buf, 4, false));
		ATF_CHECK_EQ(UFS_XFER_SHORT, ufshci_task_copy(t->pi->pi_arg,
		    task, buf, 1, false));
		complete(t, task);

		/* Two buffers at the very end of guest memory */
		t_prdt(t, 0, 2, T_MEM_SIZE - 4096, 4096, 4092);
		prdt[0].data_byte_count = 0xffc | low;
		prdt[1].data_byte_count = low;
		(void)take_task(t);
		ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 4096));
		ATF_CHECK_EQ(1, iovcnt);
		check_iov(t, 0, 1, T_MEM_SIZE - 4096, 4096, 0);
		ATF_CHECK_EQ(UFS_XFER_OK, ufshci_task_copy(t->pi->pi_arg,
		    task, buf, 4, false));
		ATF_CHECK_EQ(0, t_rd(t, 0x20) & (1u << 17));
		complete(t, task);

		/* A copy moves what the caller asks for, here 190 bytes. */
		for (to_guest = 0; to_guest < 2; to_guest++) {
			t_prdt(t, 0, 3, T_DATA, 64, 128);
			for (i = 0; i < 3; i++)
				prdt[i].data_byte_count = 60 | low;
			for (i = 0; i < 3 * 128; i++)
				guest[i] = to_guest ? 0xee : i % 251;
			for (i = 0; i < (int)sizeof(buf); i++)
				buf[i] = to_guest ? i % 251 : 0xee;
			(void)take_task(t);
			ATF_REQUIRE_EQ(UFS_XFER_OK, ufshci_task_copy(
			    t->pi->pi_arg, task, buf, 190, to_guest));
			for (i = 0; i < 190; i++)
				ATF_REQUIRE_EQ_MSG(buf[i],
				    guest[i / 64 * 128 + i % 64], "byte %d", i);
			for (; i < (int)sizeof(buf); i++)
				ATF_REQUIRE_EQ(to_guest ? i : 0xee, buf[i]);
			for (i = 0; i < 3 * 128; i++) {
				if (i % 128 < 64 && i < 2 * 128 + 62)
					continue;
				ATF_REQUIRE_EQ_MSG(to_guest ? 0xee : i % 251,
				    guest[i], "guest byte %d", i);
			}
			/* 2 bytes are left. */
			ATF_CHECK_EQ(UFS_XFER_SHORT, ufshci_task_copy(
			    t->pi->pi_arg, task, buf, 3, to_guest));
			complete(t, task);
		}
	}
}

/* Only the values 1 to 64 of CDS are valid, UFSHCI 6.1.1. */
ATF_TC_WITHOUT_HEAD(prdt_2dw_errors);
ATF_TC_BODY(prdt_2dw_errors, tc)
{
	static const uint8_t cds[] = { 0, 65, 0xff };
	struct tctx *t;
	size_t i;
	int copy;

	t = prdt_new();
	t_wr(t, 0x300, 4);
	for (copy = 0; copy < 2; copy++) {
		for (i = 0; i < nitems(cds); i++) {
			prdt_2dw_fill(t, 0, 2, T_DATA, 8192, cds[i], 1023);
			check_xfer_error(t, copy, 4096, UFS_XFER_BAD_PRDT);
		}
		prdt_2dw_fill(t, 0, 2, T_DATA + 1, 8192, 1, 1023);
		check_xfer_error(t, copy, 4096, UFS_XFER_BAD_PRDT);
		prdt_2dw_fill(t, 0, 3, T_DATA, 8192, 1, 511);
		check_xfer_error(t, copy, 12288, UFS_XFER_SHORT);
	}
}

/* An entry matters only when the transfer reaches it. */
ATF_TC_WITHOUT_HEAD(prdt_late_error);
ATF_TC_BODY(prdt_late_error, tc)
{
	struct ufs_task *task;
	struct tctx *t;

	t = prdt_new();
	t_prdt(t, 0, 4, T_DATA, 4096, 8192);
	prdt_of(t, 0)[1].data_base_address = T_MEM_SIZE;
	prdt_of(t, 0)[2].data_base_address |= 1;
	task = take_task(t);
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 4096));
	ATF_CHECK_EQ(1, iovcnt);
	check_iov(t, 0, 1, T_DATA, 4096, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x20) & (1u << 17));
	ATF_CHECK_EQ(UFS_XFER_BUS_ERROR, next_iov(t, task, 4096));
	ATF_CHECK_EQ(1u << 17, t_rd(t, 0x20) & (1u << 17));
}

/* Moves the PRDT of slot 0 to gpa, with the command descriptor before it. */
static void
move_prdt(struct tctx *t, uint64_t gpa, size_t size)
{
	struct ufshci_utp_xfer_req_desc *utrd = t_utrd(t, 0);
	uint64_t ucd;

	/* An all-zero request UPIU is a NOP OUT. */
	ucd = rounddown2(gpa - UFSHCI_UTP_XFER_REQ_SIZE, 128);
	memcpy(t_mem(t, gpa), prdt_of(t, 0), size);
	utrd->utp_command_descriptor_base_address = ucd;
	utrd->prdt_offset = (gpa - ucd) / 4;
}

ATF_TC_WITHOUT_HEAD(prdt_table_end);
ATF_TC_BODY(prdt_table_end, tc)
{
	struct ufs_task *task;
	struct tctx *t;

	/* The last byte of the table is the last byte of guest memory. */
	t = prdt_new();
	t_prdt(t, 0, 2, T_DATA, 4096, 8192);
	move_prdt(t, T_MEM_SIZE - 32, 32);
	task = take_task(t);
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 8192));
	ATF_CHECK_EQ(2, iovcnt);
	check_iov(t, 0, 2, T_DATA, 4096, 8192);
	complete(t, task);

	t_utrd(t, 0)->prdt_length = 3;
	check_xfer_error(t, false, 12288, UFS_XFER_BUS_ERROR);
	check_xfer_error(t, true, 12288, UFS_XFER_BUS_ERROR);

	/* 2 entries of 8 bytes */
	t_nop(t, 0);
	t_wr(t, 0x300, 4);
	prdt_2dw_fill(t, 0, 2, T_DATA, 8192, 1, 1023);
	move_prdt(t, T_MEM_SIZE - 16, 16);
	(void)take_task(t);
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 8192));
	ATF_CHECK_EQ(2, iovcnt);
	check_iov(t, 0, 2, T_DATA, 4096, 8192);
	complete(t, task);
	t_wr(t, 0x300, 0);

	/* No more than 128 entries are read ahead. */
	t_nop(t, 0);
	t_prdt(t, 0, 128, T_DATA, 4096, 8192);
	move_prdt(t, T_MEM_SIZE - 128 * 16, 128 * 16);
	t_utrd(t, 0)->prdt_length = 0xffff;
	(void)take_task(t);
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 129 * 4096));
	ATF_CHECK_EQ(128, iovcnt);
	check_iov(t, 0, 128, T_DATA, 4096, 8192);
	ATF_CHECK_EQ(0, t_rd(t, 0x20) & (1u << 17));
	ATF_CHECK_EQ(UFS_XFER_BUS_ERROR, next_iov(t, task, 4096));
	ATF_CHECK_EQ(1u << 17, t_rd(t, 0x20) & (1u << 17));
}

/* The table and the data above 4 GiB */
ATF_TC_WITHOUT_HEAD(prdt_high_memory);
ATF_TC_BODY(prdt_high_memory, tc)
{
	struct ufs_task *task;
	struct tctx *t;
	uint32_t value;

	t = prdt_new();
	t_wr(t, 0x34, 0);
	t->base = T_HIGH;
	t_up(t);
	t_nop(t, 0);
	t_prdt(t, 0, 2, T_HIGH + T_DATA, 4096, 8192);
	*(uint32_t *)t_mem(t, T_HIGH + T_DATA + 8192) = 0x12345678;
	task = take_task(t);
	ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task, 4096));
	ATF_CHECK_EQ(1, iovcnt);
	check_iov(t, 0, 1, T_HIGH + T_DATA, 4096, 0);
	ATF_REQUIRE_EQ(UFS_XFER_OK, ufshci_task_copy(t->pi->pi_arg, task,
	    &value, sizeof(value), false));
	ATF_CHECK_EQ(0x12345678, value);
	complete(t, task);
}

/* A task from before a reset reports no bus error. */
ATF_TC_WITHOUT_HEAD(prdt_reset);
ATF_TC_BODY(prdt_reset, tc)
{
	struct ufs_task *task;
	struct tctx *t;
	uint8_t buf[4];

	t = prdt_new();
	t_prdt(t, 0, 1, T_MEM_SIZE, 4096, 0);
	task = take_task(t);
	(void)start_reset(t);
	ATF_CHECK_EQ(UFS_XFER_BUS_ERROR, next_iov(t, task, 4096));
	finish(t, task, UFS_OUT_ABORTED, 0);
	check_after_reset(t);

	/* The second entry of the table is outside guest memory. */
	t_prdt(t, 0, 1, T_DATA, 4096, 0);
	move_prdt(t, T_MEM_SIZE - 16, 16);
	t_utrd(t, 0)->prdt_length = 2;
	(void)take_task(t);
	(void)start_reset(t);
	ATF_CHECK_EQ(UFS_XFER_BUS_ERROR, ufshci_task_copy(t->pi->pi_arg, task,
	    buf, sizeof(buf), false));
	finish(t, task, UFS_OUT_ABORTED, 0);
	check_after_reset(t);
}

/* The longest table, 1 MiB */
ATF_TC_WITHOUT_HEAD(prdt_65535);
ATF_TC_BODY(prdt_65535, tc)
{
	const int n = 65535;
	struct ufshci_prdt_entry *prdt;
	struct ufs_task *task;
	struct tctx *t;
	uint32_t copied[1024];
	uint32_t *data;
	int block, calls, i, j;

	t = prdt_new();
	/* Entry i points to a Dword with the value i. */
	prdt = t_mem(t, T_DATA + 1024);
	data = t_mem(t, 2 * T_DATA);
	memset(prdt, 0, n * sizeof(*prdt));
	for (i = 0; i < n; i++) {
		data[i] = i;
		prdt[i].data_base_address = 2 * T_DATA + i * 4;
		prdt[i].data_byte_count = 4 - 1;
	}
	t_utrd(t, 0)->utp_command_descriptor_base_address = T_DATA;
	t_utrd(t, 0)->prdt_offset = 1024 / 4;
	t_utrd(t, 0)->prdt_length = n;
	task = take_task(t);
	for (i = 0; i < n; i += 1024) {
		ATF_REQUIRE_EQ(UFS_XFER_OK, ufshci_task_copy(t->pi->pi_arg,
		    task, copied, MIN(1024, n - i) * 4, false));
		for (j = 0; j < MIN(1024, n - i); j++)
			ATF_REQUIRE_EQ_MSG((uint32_t)(i + j), copied[j],
			    "entry %d", i + j);
	}
	ATF_CHECK_EQ(UFS_XFER_SHORT, ufshci_task_copy(t->pi->pi_arg, task,
	    copied, 4, false));
	complete(t, task);

	/* 65,535 * 100 bytes are 1599 blocks and 3996 bytes. */
	for (i = 0; i < n; i++)
		prdt[i].data_byte_count = 100 - 1;
	(void)take_task(t);
	calls = 0;
	for (block = 0; block < 1599; block += iovlen / 4096) {
		ATF_REQUIRE_EQ(UFS_XFER_OK, next_iov(t, task,
		    (1599 - block) * 4096));
		ATF_REQUIRE(iovcnt > 2);
		i = block * 4096 / 100;
		j = block * 4096 % 100;
		check_iov(t, 0, 1, 2 * T_DATA + i * 4 + j, 100 - j, 0);
		check_iov(t, 1, iovcnt - 2, 2 * T_DATA + (i + 1) * 4, 100, 4);
		calls++;
	}
	ATF_CHECK_EQ(1599, block);
	ATF_CHECK_EQ(1599 / 3, calls);	/* 128 * 100 bytes, rounded down */
	ATF_REQUIRE_EQ(UFS_XFER_OK, ufshci_task_copy(t->pi->pi_arg, task,
	    copied, 3996, false));
	ATF_CHECK_EQ(UFS_XFER_SHORT, next_iov(t, task, 4096));
}

/* UTRIACR, UFSHCI 5.3.11 */
#define	IAEN	(1u << 31)
#define	IAPWEN	(1u << 24)
#define	IASB	(1u << 20)
#define	CTR	(1u << 16)

/* Puts a regular command, one with I = 0, into slot. */
static void
regular_command(struct tctx *t, int slot)
{
	static const uint8_t test_unit_ready[16];

	t_cdb(t, slot, 0, test_unit_ready,
	    UFSHCI_DATA_DIRECTION_NO_DATA_TRANSFER, 0, 0);
	t_utrd(t, slot)->interrupt = 0;
}

static void
run_regular(struct tctx *t, int slot)
{

	regular_command(t, slot);
	t_ring(t, 1u << slot);
	check_completed(t, slot, 0);
}

static struct tctx *
ia_new(uint32_t utriacr)
{
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	t_up(t);
	t_wr(t, 0x4c, utriacr);
	(void)t_irqs(t);
	(void)timer_starts();
	return (t);
}

/* Checks IS, the interrupts since the last check, and IASB. */
static void
check_ia(struct tctx *t, bool utrcs, bool iasb)
{

	ATF_CHECK_EQ(utrcs, t_rd(t, 0x20));
	ATF_CHECK_EQ(utrcs, t_irqs(t));
	ATF_CHECK_EQ(iasb ? IASB : 0, t_rd(t, 0x4c) & IASB);
	t_wr(t, 0x20, 1);
}

/* UFSHCI 5.3.11, IACTH */
ATF_TC_WITHOUT_HEAD(ia_count);
ATF_TC_BODY(ia_count, tc)
{
	struct tctx *t;
	int i;

	t = ia_new(0x81010200);
	run_regular(t, 0);
	check_ia(t, false, true);
	run_regular(t, 1);
	check_ia(t, true, true);

	/* The counter stops at IACTH until it is reset. */
	run_regular(t, 2);
	run_regular(t, 3);
	t_wr(t, 0x4c, 0x81000200);
	check_ia(t, false, true);
	t_wr(t, 0x4c, 0x80010000);
	check_ia(t, false, false);
	run_regular(t, 0);
	check_ia(t, false, true);
	run_regular(t, 0);
	check_ia(t, true, true);

	t_wr(t, 0x4c, 0x81010100);
	run_regular(t, 0);
	check_ia(t, true, true);

	/* The highest threshold, and requests that one write starts */
	t_wr(t, 0x4c, 0x81011f00);
	for (i = 0; i < 31; i++)
		regular_command(t, i);
	t_ring(t, 0x3fffffff);
	check_ia(t, false, true);
	t_ring(t, 1u << 30);
	check_ia(t, true, true);

	/* IATOVAL was 0 all the time. */
	ATF_CHECK_EQ(0, timer_starts());
	ATF_CHECK_EQ(0, timer_msecs());
}

/* UFSHCI 5.3.11, IATOVAL */
ATF_TC_WITHOUT_HEAD(ia_timer);
ATF_TC_BODY(ia_timer, tc)
{
	struct tctx *t;

	t = ia_new(0x81010664);
	ATF_CHECK_EQ(0, timer_msecs());
	/* The kernel goes on running a disabled timer. */
	ATF_CHECK(timer_period() > 1000);
	run_regular(t, 0);
	ATF_CHECK_EQ(4, timer_msecs());			/* 100 * 40 us */
	ATF_CHECK_EQ(1, timer_starts());
	check_ia(t, false, true);

	/* The time counts from the first response. */
	run_regular(t, 1);
	ATF_CHECK_EQ(0, timer_starts());
	check_ia(t, false, true);
	timer_fire();
	check_ia(t, true, true);
	ATF_CHECK_EQ(0, timer_msecs());

	/* It does not run again before it is reset, but responses count. */
	run_regular(t, 0);
	run_regular(t, 0);
	run_regular(t, 0);
	check_ia(t, false, true);
	run_regular(t, 0);
	check_ia(t, true, true);
	ATF_CHECK_EQ(0, timer_starts());
	t_wr(t, 0x4c, 0x80010000);
	ATF_CHECK_EQ(0, timer_msecs());
	run_regular(t, 0);
	ATF_CHECK_EQ(4, timer_msecs());

	/* Reaching IACTH does not stop it. */
	t_wr(t, 0x4c, 0x81010164);
	run_regular(t, 0);
	check_ia(t, true, true);
	ATF_CHECK_EQ(4, timer_msecs());
	timer_fire();
	check_ia(t, true, true);
	ATF_CHECK_EQ(0, timer_msecs());
}

/* mevent has a resolution of 1 ms. */
ATF_TC_WITHOUT_HEAD(ia_timer_rounding);
ATF_TC_BODY(ia_timer_rounding, tc)
{
	static const struct {
		uint8_t	iatoval;
		int	msecs;
	} cases[] = {
		{ 0, 0 }, { 1, 1 }, { 25, 1 }, { 26, 2 }, { 50, 2 },
		{ 51, 3 }, { 250, 10 }, { 251, 11 }, { 0xff, 11 },
	};
	struct tctx *t;
	size_t i;

	t = ia_new(0);
	for (i = 0; i < nitems(cases); i++) {
		t_wr(t, 0x4c, 0x81010600 | cases[i].iatoval);
		run_regular(t, 0);
		ATF_CHECK_EQ_MSG(cases[i].msecs, timer_msecs(),
		    "IATOVAL %u gives %d ms", cases[i].iatoval, timer_msecs());
		check_ia(t, false, true);
	}
}

/* With IACTH 0 nothing is counted, but the timer still works. */
ATF_TC_WITHOUT_HEAD(ia_timer_only);
ATF_TC_BODY(ia_timer_only, tc)
{
	struct tctx *t;

	t = ia_new(0x81010064);
	run_regular(t, 0);
	run_regular(t, 0);
	check_ia(t, false, false);
	ATF_CHECK_EQ(4, timer_msecs());
	ATF_CHECK_EQ(1, timer_starts());
	timer_fire();
	check_ia(t, true, false);
	ATF_CHECK_EQ(0, timer_msecs());
	run_regular(t, 0);
	ATF_CHECK_EQ(0, timer_msecs());

	/* Neither a count nor a time */
	t_wr(t, 0x4c, 0x81010000);
	run_regular(t, 0);
	check_ia(t, false, false);
	ATF_CHECK_EQ(0, timer_msecs());
}

ATF_TC_WITHOUT_HEAD(ia_reset);
ATF_TC_BODY(ia_reset, tc)
{
	struct tctx *t;

	t = ia_new(0x81010664);
	run_regular(t, 0);
	ATF_CHECK_EQ(4, timer_msecs());
	t_wr(t, 0x4c, 0x80010000);
	ATF_CHECK_EQ(0x80000664, t_rd(t, 0x4c));
	ATF_CHECK_EQ(0, timer_msecs());
	ATF_CHECK(timer_period() > 1000);

	/* An expiry that comes too late has nothing to report. */
	timer_fire_late();
	check_ia(t, false, false);

	/* It does not use up the next start either. */
	(void)timer_starts();
	run_regular(t, 0);
	ATF_CHECK_EQ(1, timer_starts());
	ATF_CHECK_EQ(4, timer_msecs());
	check_ia(t, false, true);

	/* When it comes after that start, the interrupt is early, not lost. */
	timer_fire_late();
	check_ia(t, true, true);
	ATF_CHECK_EQ(0, timer_msecs());
	timer_fire_late();
	check_ia(t, false, true);
}

/* UFSHCI 5.3.1, 5.3.11, 6.1.1 (UTRD bit I) and 7.2.3 */
ATF_TC_WITHOUT_HEAD(ia_exceptions);
ATF_TC_BODY(ia_exceptions, tc)
{
	struct ufshci_upiu_header *header;
	struct tctx *t;

	/* NOP IN and QUERY RESPONSE UPIUs are not counted. */
	t = ia_new(0x81010264);
	t_nop(t, 0);
	t_utrd(t, 0)->interrupt = 0;
	t_query(t, 1, UFSHCI_QUERY_FUNC_STANDARD_READ_REQUEST,
	    UFSHCI_QUERY_OPCODE_READ_FLAG, 1, 0, 0, 0);
	t_utrd(t, 1)->interrupt = 0;
	t_ring(t, 0x3);
	check_completed(t, 0, 0);
	check_completed(t, 1, 0);
	check_ia(t, false, false);
	ATF_CHECK_EQ(0, timer_msecs());

	/* Nor is a command with I = 1, which interrupts at once. */
	regular_command(t, 0);
	t_utrd(t, 0)->interrupt = 1;
	t_ring(t, 1);
	check_ia(t, true, false);
	ATF_CHECK_EQ(0, timer_msecs());

	/* An error interrupts at once too, but it is counted. */
	regular_command(t, 0);
	t_utrd(t, 0)->response_upiu_length = 7;
	t_ring(t, 1);
	check_completed(t, 0, 0x04);
	check_ia(t, true, true);
	ATF_CHECK_EQ(4, timer_msecs());

	/* One interrupt, also when the error is the one that reaches IACTH */
	regular_command(t, 0);
	t_utrd(t, 0)->command_type = 0;
	t_ring(t, 1);
	check_completed(t, 0, 0x01);
	check_ia(t, true, true);
	run_regular(t, 0);
	check_ia(t, false, true);

	/* An error without a response, after a NOP IN in the same slot */
	t_wr(t, 0x4c, 0x80010000);
	t_nop(t, 0);
	t_utrd(t, 0)->interrupt = 0;
	t_ring(t, 1);
	check_ia(t, false, false);
	regular_command(t, 0);
	t_utrd(t, 0)->command_type = 0;
	t_ring(t, 1);
	check_ia(t, true, true);

	/* A NOP IN that ends with an error */
	t_wr(t, 0x4c, 0x80010000);
	t_nop(t, 0);
	t_utrd(t, 0)->interrupt = 0;
	t_utrd(t, 0)->response_upiu_length = 7;
	t_ring(t, 1);
	check_completed(t, 0, 0x04);
	check_ia(t, true, false);
	ATF_CHECK_EQ(0, timer_msecs());

	/* A REJECT UPIU is a response like any other. */
	t_nop(t, 0);
	t_utrd(t, 0)->interrupt = 0;
	header = t_mem(t, t_utrd(t, 0)->utp_command_descriptor_base_address);
	header->trans_type = 0x1f;
	t_ring(t, 1);
	check_ia(t, false, true);
	ATF_CHECK_EQ(4, timer_msecs());
}

ATF_TC_WITHOUT_HEAD(ia_disabled);
ATF_TC_BODY(ia_disabled, tc)
{
	struct tctx *t;

	/* Parameters without IAEN */
	t = ia_new(0x01010101);
	ATF_CHECK_EQ(0x00000101, t_rd(t, 0x4c));
	run_regular(t, 0);
	run_regular(t, 1);
	check_ia(t, false, false);
	ATF_CHECK_EQ(0, timer_msecs());
	regular_command(t, 0);
	t_utrd(t, 0)->interrupt = 1;
	t_ring(t, 1);
	check_ia(t, true, false);
	regular_command(t, 0);
	t_utrd(t, 0)->command_type = 0;
	t_ring(t, 1);
	check_ia(t, true, false);

	/* What came while it was disabled is not counted later. */
	t_wr(t, 0x4c, 0x81000264);
	check_ia(t, false, false);
	ATF_CHECK_EQ(0, timer_msecs());

	/* Disabling stops the timer, enabling runs it again. */
	run_regular(t, 0);
	ATF_CHECK_EQ(4, timer_msecs());
	t_wr(t, 0x4c, 0);
	ATF_CHECK_EQ(0, timer_msecs());
	ATF_CHECK_EQ(0x00000264 | IASB, t_rd(t, 0x4c));
	timer_fire_late();
	run_regular(t, 0);
	check_ia(t, false, true);
	t_wr(t, 0x4c, 0x80000000);
	ATF_CHECK_EQ(4, timer_msecs());
	check_ia(t, false, true);
	timer_fire();
	check_ia(t, true, true);
}

/*
 * Every combination of the control bits and the limits of the parameters,
 * written when one response is counted and the timer runs
 */
ATF_TC_WITHOUT_HEAD(ia_write);
ATF_TC_BODY(ia_write, tc)
{
	static const uint32_t params[] = {
		0x0000, 0x0001, 0x00ff, 0x0100, 0x0164, 0x0201, 0x1f00, 0x1fff,
	};
	struct tctx *t;
	size_t i;
	uint32_t expected, value;
	int bits, msecs;
	bool counted, enabled, utrcs;

	t = ia_new(0xffffffff);
	ATF_CHECK_EQ(0x80001fff, t_rd(t, 0x4c));
	t_wr(t, 0x4c, 0x7effffff);
	ATF_CHECK_EQ(0x00001fff, t_rd(t, 0x4c));

	for (i = 0; i < 16 * nitems(params); i++) {
		t_wr(t, 0x4c, 0x81010664);
		run_regular(t, 0);
		ATF_REQUIRE_EQ(0x80000664 | IASB, t_rd(t, 0x4c));
		ATF_REQUIRE_EQ(4, timer_msecs());
		(void)timer_starts();

		value = params[i % nitems(params)] | 0x7eeee000; /* reserved */
		bits = i / nitems(params);
		value |= (bits & 1) != 0 ? IAEN : 0;
		value |= (bits & 2) != 0 ? IAPWEN : 0;
		value |= (bits & 4) != 0 ? CTR : 0;
		value |= (bits & 8) != 0 ? IASB : 0;
		t_wr(t, 0x4c, value);

		enabled = (value & IAEN) != 0;
		counted = (value & CTR) == 0;
		expected = (value & IAPWEN) != 0 ?
		    params[i % nitems(params)] : 0x0664;
		msecs = enabled && counted ?
		    howmany((expected & 0xff) * 40, 1000) : 0;
		/* The count may have reached a lower IACTH already. */
		utrcs = enabled && counted && (expected & 0x1f00) == 0x0100;
		ATF_CHECK_EQ_MSG(expected | (value & IAEN) |
		    (counted ? IASB : 0), t_rd(t, 0x4c),
		    "%#x reads %#x", value, t_rd(t, 0x4c));
		ATF_CHECK_EQ_MSG(msecs, timer_msecs(),
		    "%#x gives %d ms", value, timer_msecs());
		/* Only new parameters start the time again. */
		ATF_CHECK_EQ_MSG(msecs != 0 && (value & IAPWEN) != 0,
		    timer_starts(), "%#x", value);
		ATF_CHECK_EQ_MSG(utrcs, t_rd(t, 0x20), "%#x", value);
		t_wr(t, 0x20, 1);
		timer_fire_late();
		ATF_CHECK_EQ_MSG(msecs != 0, t_rd(t, 0x20), "%#x", value);
		t_wr(t, 0x20, 1);
	}
}

/* A reset of the controller clears the count and stops the timer. */
ATF_TC_WITHOUT_HEAD(ia_hce_reset);
ATF_TC_BODY(ia_hce_reset, tc)
{
	struct tctx *t;

	t = ia_new(0x81010264);
	run_regular(t, 0);
	ATF_CHECK_EQ(4, timer_msecs());
	t_wr(t, 0x34, 0);
	ATF_CHECK_EQ(0, timer_msecs());
	ATF_CHECK(timer_period() > 1000);
	ATF_CHECK_EQ(0, t_rd(t, 0x4c));
	timer_fire_late();
	check_ia(t, false, false);

	t_up(t);
	timer_fire_late();
	check_ia(t, false, false);
	/* No CTR here: the count starts at 0 without it. */
	t_wr(t, 0x4c, 0x81000264);
	timer_fire_late();
	check_ia(t, false, false);
	run_regular(t, 0);
	check_ia(t, false, true);
	ATF_CHECK_EQ(4, timer_msecs());
	run_regular(t, 0);
	check_ia(t, true, true);
}

/* Requests that end without an answer are not counted. */
ATF_TC_WITHOUT_HEAD(ia_dropped);
ATF_TC_BODY(ia_dropped, tc)
{
	struct tctx *t;

	t = ia_new(0x81010164);
	t_hold(NULL, NULL);
	regular_command(t, 0);
	regular_command(t, 1);
	regular_command(t, 2);
	t_ring(t, 0x7);
	ATF_REQUIRE(t_held(2) != NULL);
	finish(t, t_held(0), UFS_OUT_ABORTED, 0);
	check_ia(t, false, false);
	ATF_CHECK_EQ(0, timer_msecs());

	(void)start_reset(t);
	finish(t, t_held(1), UFS_OUT_RESPONSE, 0);
	finish(t, t_held(2), UFS_OUT_OCS, 0x03);
	check_after_reset(t);
	t_wr(t, 0x4c, 0x81000164);
	check_ia(t, false, false);
	ATF_CHECK_EQ(0, timer_msecs());
}

static void
reset_counter(void *arg)
{

	t_wr(arg, 0x4c, 0x80010000);
}

static void
disable_aggregation(void *arg)
{

	t_wr(arg, 0x4c, 0);
}

static void
late_expiry(void *arg __unused)
{

	timer_fire_late();
}

/* Writes and expiries while another thread completes a request */
ATF_TC_WITHOUT_HEAD(ia_during_completion);
ATF_TC_BODY(ia_during_completion, tc)
{
	struct tctx *t;

	t = ia_new(0x81010264);
	t_hold(NULL, NULL);
	regular_command(t, 0);
	regular_command(t, 1);
	regular_command(t, 2);
	regular_command(t, 3);
	regular_command(t, 4);
	t_ring(t, 0x1f);
	ATF_REQUIRE(t_held(4) != NULL);

	finish(t, t_held(0), UFS_OUT_RESPONSE, 0);
	ATF_CHECK_EQ(1, timer_starts());
	t_on_map(reset_counter, t);
	finish(t, t_held(1), UFS_OUT_RESPONSE, 0);
	check_ia(t, false, true);
	ATF_CHECK_EQ(4, timer_msecs());

	t_on_map(late_expiry, NULL);
	finish(t, t_held(2), UFS_OUT_RESPONSE, 0);
	/* Once for the time and once for the count */
	ATF_CHECK_EQ(1, t_rd(t, 0x20));
	ATF_CHECK_EQ(2, t_irqs(t));
	ATF_CHECK_EQ(0, timer_msecs());
	t_wr(t, 0x20, 1);

	t_wr(t, 0x4c, 0x80010000);
	finish(t, t_held(3), UFS_OUT_RESPONSE, 0);
	ATF_CHECK_EQ(4, timer_msecs());
	t_on_map(disable_aggregation, t);
	finish(t, t_held(4), UFS_OUT_RESPONSE, 0);
	check_ia(t, false, true);
	ATF_CHECK_EQ(0, timer_msecs());
}

ATF_TC_WITHOUT_HEAD(ia_no_timer);
ATF_TC_BODY(ia_no_timer, tc)
{
	char message[128];
	struct tctx *t;

	/* One timer, whatever the guest does */
	t = ia_new(0x81010664);
	run_regular(t, 0);
	t_wr(t, 0x34, 0);
	timer_fail();
	t_up(t);
	t_wr(t, 0x4c, 0x81010664);
	run_regular(t, 0);
	ATF_CHECK_EQ(4, timer_msecs());

	ATF_REQUIRE(freopen("stderr", "w+", stderr) != NULL);
	ATF_CHECK_EQ(NULL, t_new("/a.img"));
	rewind(stderr);
	ATF_REQUIRE(fgets(message, sizeof(message), stderr) != NULL);
	ATF_CHECK_MATCH("ufshci: .*timer", message);
}

/*
 * SCSI commands.  Section numbers are those of UFS 2.2.
 */

#define	CDB(...)	((const uint8_t [16]){ __VA_ARGS__ })
#define	T_IN		UFSHCI_DATA_DIRECTION_FROM_TGT_TO_SYS
#define	T_OUT		UFSHCI_DATA_DIRECTION_FROM_SYS_TO_TGT
#define	T_NONE		UFSHCI_DATA_DIRECTION_NO_DATA_TRANSFER

/* Flags of a Response UPIU, table 10-14 */
#define	RESP_O		0x40
#define	RESP_U		0x20

#define	T_FILL		0xee	/* in the data buffer before a command */

/* Checks that a command has ended and what every response has in common. */
static const struct ufshci_cmd_response_upiu *
scsi_response(struct tctx *t, int slot, uint8_t lun)
{
	const struct ufshci_cmd_response_upiu *resp;
	size_t i;

	check_completed(t, slot, 0);
	resp = (const void *)t_resp(t, slot);
	ATF_CHECK_EQ(0x21, resp->header.trans_type);
	ATF_CHECK_EQ(lun, resp->header.lun);
	ATF_CHECK_EQ(slot, resp->header.task_tag);
	ATF_CHECK_EQ(0, resp->header.cmd_set_type);
	ATF_CHECK_EQ(0, resp->header.response);
	ATF_CHECK_EQ(0, resp->header.device_infomation);
	if ((resp->header.flags & (RESP_O | RESP_U)) == 0)
		ATF_CHECK_EQ(0, resp->residual_transfer_count);
	else
		ATF_CHECK(resp->header.flags == RESP_O ||
		    resp->header.flags == RESP_U);
	if (resp->header.ext_iid_or_status == 0) {
		ATF_CHECK_EQ(0, resp->header.data_segment_length);
		for (i = 0; i < sizeof(resp->sense_data); i++)
			ATF_CHECK_EQ(0, resp->sense_data[i]);
	} else {
		ATF_CHECK_EQ(0x02, resp->header.ext_iid_or_status);
		ATF_CHECK_EQ(20, be16toh(resp->header.data_segment_length));
		ATF_CHECK_EQ(18, be16toh(resp->sense_data_len));
		ATF_CHECK_EQ(0x70, resp->sense_data[0]);
		ATF_CHECK_EQ(10, resp->sense_data[7]);
	}
	return (resp);
}

/* Runs one command in slot 5.  Its requests to block_if succeed. */
static const struct ufshci_cmd_response_upiu *
scsi(struct tctx *t, uint8_t lun, const uint8_t cdb[16], int dir, uint32_t edtl)
{
	int n;

	t_cdb(t, 5, lun, cdb, dir, T_DATA, edtl);
	n = blk_npending();
	t_ring(t, 1u << 5);
	while (blk_npending() > n)
		blk_done(n, 0, 0);
	return (scsi_response(t, 5, lun));
}

/* key/asc/ascq as one number: 5/25/00 is 0x52500 */
static uint32_t
sense_code(const uint8_t *sense)
{

	return ((uint32_t)sense[2] << 16 | sense[12] << 8 | sense[13]);
}

/* Returns the sense code of a command, 0 for the status GOOD. */
static uint32_t
scsi_code(struct tctx *t, uint8_t lun, const uint8_t cdb[16], int dir,
    uint32_t edtl)
{

	return (sense_code(scsi(t, lun, cdb, dir, edtl)->sense_data));
}

/* Runs a command that returns data and succeeds.  Returns the data buffer. */
static const uint8_t *
scsi_in(struct tctx *t, uint8_t lun, const uint8_t cdb[16], uint32_t edtl)
{
	const struct ufshci_cmd_response_upiu *resp;
	uint8_t *buf;

	buf = t_mem(t, T_DATA);
	memset(buf, T_FILL, edtl + 16);
	resp = scsi(t, lun, cdb, T_IN, edtl);
	ATF_REQUIRE_EQ_MSG(0, resp->header.ext_iid_or_status,
	    "lun %#x, opcode %#x: sense %05x", lun, cdb[0],
	    sense_code(resp->sense_data));
	return (buf);
}

/* Runs a command that sends len bytes of data and returns its sense code. */
static uint32_t
scsi_out(struct tctx *t, uint8_t lun, const uint8_t cdb[16], const void *data,
    uint32_t len)
{

	memcpy(t_mem(t, T_DATA), data, len);
	return (scsi_code(t, lun, cdb, T_OUT, len));
}

/* Checks the residual count of the last command, tables 10-14 and 10-16. */
static void
check_residual(struct tctx *t, uint8_t flags, uint32_t count)
{
	const struct ufshci_cmd_response_upiu *resp;

	resp = (const void *)t_resp(t, 5);
	ATF_CHECK_EQ(flags, resp->header.flags);
	ATF_CHECK_EQ(count, be32toh(resp->residual_transfer_count));
}

static uint32_t
test_unit_ready(struct tctx *t, uint8_t lun)
{

	return (scsi_code(t, lun, CDB(0x00), T_NONE, 0));
}

/* A running device whose power on unit attentions have been reported. */
static struct tctx *
new_ready(const char *opts)
{
	static const uint8_t wluns[] = { 0x81, 0xb0, 0xc4, 0xd0 };
	struct tctx *t;
	size_t i;

	t = new_running(opts);
	for (i = 0; i < 8; i++)
		(void)test_unit_ready(t, i);
	for (i = 0; i < nitems(wluns); i++)
		(void)test_unit_ready(t, wluns[i]);
	return (t);
}

/* Starts a device and returns in buf what it prints to stderr. */
static struct tctx *
new_output(const char *opts, char *buf, size_t size)
{
	struct tctx *t;
	ssize_t n;
	int fd, saved;

	fflush(stderr);
	saved = dup(STDERR_FILENO);
	fd = open("stderr.txt", O_RDWR | O_CREAT | O_TRUNC, 0600);
	ATF_REQUIRE(saved != -1 && fd != -1);
	ATF_REQUIRE(dup2(fd, STDERR_FILENO) != -1);
	t = t_new(opts);
	fflush(stderr);
	ATF_REQUIRE(dup2(saved, STDERR_FILENO) != -1);
	n = pread(fd, buf, size - 1, 0);
	ATF_REQUIRE(n >= 0);
	buf[n] = '\0';
	close(fd);
	close(saved);
	return (t);
}

/* Checks that pe_init fails, prints the text, and leaves no timer behind. */
static void
check_refused(const char *opts, const char *text)
{
	char buf[512];
	int timers;

	timers = timer_count();
	ATF_CHECK_EQ_MSG(NULL, new_output(opts, buf, sizeof(buf)),
	    "\"%s\" was accepted", opts);
	ATF_CHECK_MSG(strstr(buf, text) != NULL &&
	    strstr(buf, "pci.0.") != NULL, "\"%s\" printed \"%s\"", opts, buf);
	ATF_CHECK_EQ_MSG(timers, timer_count(), "\"%s\"", opts);
}

static uint64_t
lu_blocks(struct tctx *t, uint8_t lun)
{
	const uint8_t *desc;

	desc = read_desc(t, UFSHCI_DESC_TYPE_UNIT, lun);
	ATF_REQUIRE(desc != NULL);
	return (be64dec(&desc[UNIT_OFF(qLogicalBlockCount)]));
}

/* UFS 2.2 12.3.2: a read-only file is permanently write protected. */
ATF_TC_WITHOUT_HEAD(desc_read_only);
ATF_TC_BODY(desc_read_only, tc)
{
	const uint8_t *desc;
	struct tctx *t;
	int lun, wp;

	t = new_running("/a.img,lun.3.path=/b.img,lun.3.ro=true");
	for (lun = 0; lun < 8; lun++) {
		wp = lun == 3 ? 0x02 : 0x00;
		desc = read_desc(t, UFSHCI_DESC_TYPE_UNIT, lun);
		ATF_REQUIRE(desc != NULL);
		ATF_CHECK_EQ(wp, desc[UNIT_OFF(bLUWriteProtect)]);
		desc = read_desc(t, UFSHCI_DESC_TYPE_CONFIGURATION, 0);
		ATF_REQUIRE(desc != NULL);
		ATF_CHECK_EQ(wp, desc[0x16 + lun * 0x1a + 0x02]);
	}

	/* fPermanentWPEn is set and counts as written. */
	ATF_CHECK_EQ(1, read_flag(t, 0x02));
	ATF_CHECK_EQ(0xf8, write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x02));
	ATF_CHECK_EQ(0xf8, write_flag(t, UFSHCI_QUERY_OPCODE_TOGGLE_FLAG,
	    0x02));
	ATF_CHECK_EQ(0xf8, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x02));
	ATF_CHECK_EQ(1, read_flag(t, 0x02));
	/* fPowerOnWPEn is not affected. */
	ATF_CHECK_EQ(0, read_flag(t, 0x03));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x03));

	/* A reset changes neither. */
	t_wr(t, 0x34, 0);
	t_up(t);
	ATF_CHECK_EQ(1, read_flag(t, 0x02));
	ATF_CHECK_EQ(0xf8, write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x02));

	/* Without such an LU the guest can write the flag once. */
	t = new_running("/a.img,lun.3.path=/b.img");
	desc = read_desc(t, UFSHCI_DESC_TYPE_UNIT, 3);
	ATF_REQUIRE(desc != NULL);
	ATF_CHECK_EQ(0x00, desc[UNIT_OFF(bLUWriteProtect)]);
	ATF_CHECK_EQ(0, read_flag(t, 0x02));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x02));
}

/* The WP bit in the header of the mode parameters, 11.4.1.4 */
static bool
lu_write_protected(struct tctx *t, uint8_t lun)
{

	return ((scsi_in(t, lun, CDB(0x5a, 0, 0x3f, 0, 0, 0, 0, 0, 255),
	    255)[3] & 0x80) != 0);
}

ATF_TC_WITHOUT_HEAD(cfg_paths);
ATF_TC_BODY(cfg_paths, tc)
{
	struct t_disk odd = { .path = "/odd.img", .size = 4096 * 10 + 512,
	    .sectsz = 512 };
	struct t_disk one = { .path = "/one.img", .size = 4096,
	    .sectsz = 4096 };
	struct t_disk tiny = { .path = "/tiny.img", .size = 2048,
	    .sectsz = 512 };
	struct t_disk big = { .path = "/big.img", .size = 1024 * 1024,
	    .sectsz = 8192 };
	struct t_disk a = { .path = "/a.img", .size = 1024 * 1024,
	    .sectsz = 512 };
	struct t_disk b = { .path = "/b.img", .size = 2048 * 1024,
	    .sectsz = 512 };
	struct t_disk none = { .path = "ser=X" };
	struct t_disk named = { .path = "/ufshci_test.img" };
	char buf[512], expected[128];
	const uint8_t *data;
	struct tctx *t;
	int lun;

	t_disk(&none);
	t_disk(&named);
	t_disk(&odd);
	t_disk(&one);
	t_disk(&tiny);
	t_disk(&big);
	t_disk(&a);
	t_disk(&b);

	/* LU 0 only */
	t = new_output("/a.img", buf, sizeof(buf));
	ATF_REQUIRE(t != NULL);
	ATF_CHECK_STREQ("", buf);
	ATF_CHECK_STREQ("0:4:0:0", a.ident);
	ATF_CHECK_EQ(-1, a.bootindex);
	t_up(t);
	ATF_CHECK_EQ(256, lu_blocks(t, 0));
	for (lun = 1; lun < 8; lun++)
		ATF_CHECK_EQ(0, lu_blocks(t, lun));
	(void)test_unit_ready(t, 0);
	ATF_CHECK(!lu_write_protected(t, 0));

	/* ro is for LU 0 and ser is for the device. */
	t = new_ready("/a.img,ro,ser=X");
	ATF_CHECK(lu_write_protected(t, 0));
	data = scsi_in(t, 0, CDB(0x12, 1, 0x80, 0, 255), 255);
	ATF_CHECK_EQ(1, data[3]);
	ATF_CHECK_EQ('X', data[4]);

	/* The other LUs, with options of their own */
	t = new_ready("/a.img,lun.7.path=/b.img,lun.7.ro=true,"
	    "lun.7.bootindex=3");
	ATF_CHECK_EQ(256, lu_blocks(t, 0));
	ATF_CHECK_EQ(512, lu_blocks(t, 7));
	ATF_CHECK(!lu_write_protected(t, 0));
	ATF_CHECK(lu_write_protected(t, 7));
	ATF_CHECK_STREQ("0:6:0:0", a.ident);
	ATF_CHECK_STREQ("0:6:0:7", b.ident);
	ATF_CHECK_EQ(-1, a.bootindex);
	ATF_CHECK_EQ(3, b.bootindex);

	/* LU 0 may be missing, or come from its node. */
	t = new_ready("lun.2.path=/b.img");
	ATF_CHECK_EQ(0, lu_blocks(t, 0));
	ATF_CHECK_EQ(512, lu_blocks(t, 2));
	t = new_ready("lun.0.path=/b.img");
	ATF_CHECK_EQ(512, lu_blocks(t, 0));

	/* The rest of the file is not used. */
	t = new_output("/odd.img", buf, sizeof(buf));
	ATF_REQUIRE(t != NULL);
	snprintf(expected, sizeof(expected), "pci.0.%d.0.lun.0",
	    t->pi->pi_slot);
	ATF_CHECK_MSG(strstr(buf, expected) != NULL, "printed \"%s\"", buf);
	t_up(t);
	ATF_CHECK_EQ(10, lu_blocks(t, 0));

	/* The smallest LU */
	t = new_output("/one.img", buf, sizeof(buf));
	ATF_REQUIRE(t != NULL);
	ATF_CHECK_STREQ("", buf);
	t_up(t);
	ATF_CHECK_EQ(1, lu_blocks(t, 0));

	check_refused("", "no logical unit, set lun.0.path");
	/* Without a comma this is the path of LU 0. */
	check_refused("ser=X", "lun.0.path: cannot open \"ser=X\"");
	/* The message has the value of the reference, bhyve_config(5). */
	check_refused("/a.img,lun.1.path=/%(name).img",
	    "lun.1.path: cannot open \"/ufshci_test.img\"");
	check_refused("lun.8.path=/a.img", "lun.8");
	check_refused("/a.img,lun.8.path=/b.img", "lun.8");
	check_refused("/a.img,lun.01.path=/b.img", "lun.01");
	check_refused("/a.img,lun.x.path=/b.img", "lun.x");
	/* The character before "0" */
	check_refused("/a.img,lun./.path=/b.img", "lun./");
	check_refused("/a.img,lun.1=/b.img", "lun.1");
	check_refused("/a.img,lun.1.ro=true", "lun.1 has no path");
	check_refused("/tiny.img", "lun.0");
	check_refused("/a.img,lun.3.path=/tiny.img", "lun.3");
	check_refused("/big.img", "lun.0");
}

/* VPD page 80h of LU 0 */
static void
read_serial(struct tctx *t, char buf[256])
{
	const uint8_t *data;

	data = scsi_in(t, 0, CDB(0x12, 1, 0x80, 0, 255), 255);
	ATF_CHECK_EQ(0x80, data[1]);
	memcpy(buf, &data[4], data[3]);
	buf[data[3]] = '\0';
}

ATF_TC_WITHOUT_HEAD(two_devices);
ATF_TC_BODY(two_devices, tc)
{
	char serial[2][256], string[128];
	struct tctx *t;
	int i;

	for (i = 0; i < 2; i++) {
		t = new_running("/a.img");
		ATF_CHECK_EQ(4 + i, t->pi->pi_slot);
		read_serial(t, serial[i]);
		ATF_CHECK_EQ(20, strlen(serial[i]));
		(void)read_string(t, read_desc(t, UFSHCI_DESC_TYPE_DEVICE,
		    0)[DEV_OFF(iSerialNumber)], string);
		ATF_CHECK_STREQ(string, serial[i]);
	}
	ATF_CHECK(strcmp(serial[0], serial[1]) != 0);
}

/* 11.3.2 and 11.5 */
ATF_TC_WITHOUT_HEAD(inquiry);
ATF_TC_BODY(inquiry, tc)
{
	static const uint8_t pages_unmap[] = {
		0x00, 0x80, 0x83, 0x87, 0xb0, 0xb1, 0xb2
	};
	static const uint8_t pages_wlun[] = { 0x00, 0x80, 0x83, 0x87 };
	struct t_disk nodel = { .path = "/nodel.img", .size = 1024 * 1024,
	    .sectsz = 512 };
	uint8_t id[2][256];
	const uint8_t *buf;
	struct tctx *t;
	int i;

	t_disk(&nodel);
	t = new_running("/a.img,lun.1.path=/nodel.img,"
	    "lun.2.path=/c.img,lun.2.ro=true,ser=SN-7");

	/* Table 11-4 */
	buf = scsi_in(t, 0, CDB(0x12, 0, 0, 0, 36), 36);
	check_residual(t, 0, 0);
	ATF_CHECK_EQ(0x00, buf[0]);
	ATF_CHECK_EQ(0x00, buf[1]);
	ATF_CHECK_EQ(0x06, buf[2]);			/* SPC-4 */
	ATF_CHECK_EQ(0x02, buf[3]);
	ATF_CHECK_EQ(31, buf[4]);
	ATF_CHECK_EQ(0x00, buf[5]);
	ATF_CHECK_EQ(0x00, buf[6]);
	ATF_CHECK_EQ(0x02, buf[7]);
	ATF_CHECK_EQ(0, memcmp(&buf[8], "BHYVE   BHYVE UFS       0001", 28));
	ATF_CHECK_EQ(T_FILL, buf[36]);

	/* The page code needs EVPD. */
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0x12, 0, 0x80, 0, 255), T_IN,
	    255));

	/* 11.5.3, the page of 11.5.4 is mandatory. */
	buf = scsi_in(t, 0, CDB(0x12, 1, 0x00, 0, 255), 255);
	ATF_CHECK_EQ(0x00, buf[0]);
	ATF_CHECK_EQ(0x00, buf[1]);
	ATF_CHECK_EQ(sizeof(pages_unmap), be16dec(&buf[2]));
	ATF_CHECK_EQ(0, memcmp(&buf[4], pages_unmap, sizeof(pages_unmap)));
	check_residual(t, RESP_U, 255 - 4 - sizeof(pages_unmap));
	/* B2h is there only when UNMAP works. */
	for (i = 1; i <= 2; i++) {
		buf = scsi_in(t, i, CDB(0x12, 1, 0x00, 0, 255), 255);
		ATF_CHECK_EQ(sizeof(pages_unmap) - 1, be16dec(&buf[2]));
		ATF_CHECK_EQ(0,
		    memcmp(&buf[4], pages_unmap, sizeof(pages_unmap) - 1));
		ATF_CHECK_EQ(0x52400, scsi_code(t, i,
		    CDB(0x12, 1, 0xb2, 0, 255), T_IN, 255));
	}

	buf = scsi_in(t, 0, CDB(0x12, 1, 0x80, 0, 255), 255);
	ATF_CHECK_EQ(0x80, buf[1]);
	ATF_CHECK_EQ(4, be16dec(&buf[2]));
	ATF_CHECK_EQ(0, memcmp(&buf[4], "SN-7", 4));

	/* One T10 vendor identification, which differs between the LUs */
	for (i = 0; i < 2; i++) {
		buf = scsi_in(t, i, CDB(0x12, 1, 0x83, 0, 255), 255);
		ATF_CHECK_EQ(0x83, buf[1]);
		ATF_CHECK_EQ(0x02, buf[4]);		/* ASCII */
		ATF_CHECK_EQ(0x01, buf[5]);		/* this LU, T10 */
		ATF_CHECK(buf[7] > 8);
		ATF_CHECK_EQ(4 + buf[7], be16dec(&buf[2]));
		ATF_CHECK_EQ(0, memcmp(&buf[8], "BHYVE   ", 8));
		ATF_CHECK(memmem(&buf[16], buf[7] - 8, "SN-7", 4) != NULL);
		memcpy(id[i], buf, 255);
	}
	ATF_CHECK_EQ(id[0][7], id[1][7]);
	ATF_CHECK(memcmp(&id[0][8], &id[1][8], id[0][7]) != 0);

	/* Each LU has its own mode pages, tables 11-72 and 11-73. */
	buf = scsi_in(t, 0, CDB(0x12, 1, 0x87, 0, 255), 255);
	ATF_CHECK_EQ(0x87, buf[1]);
	ATF_CHECK_EQ(12, be16dec(&buf[2]));
	ATF_CHECK_EQ(0, memcmp(&buf[4],
	    "\x01\x00\x00\x00\x08\x00\x00\x00\x0a\x00\x00\x00", 12));

	buf = scsi_in(t, 0, CDB(0x12, 1, 0xb0, 0, 255), 255);
	ATF_CHECK_EQ(0xb0, buf[1]);
	ATF_CHECK_EQ(0x3c, be16dec(&buf[2]));
	ATF_CHECK_EQ(1048576, be32dec(&buf[20]));
	ATF_CHECK_EQ(1, be32dec(&buf[24]));
	for (i = 1; i <= 2; i++) {
		buf = scsi_in(t, i, CDB(0x12, 1, 0xb0, 0, 255), 255);
		ATF_CHECK_EQ(0x3c, be16dec(&buf[2]));
		ATF_CHECK_EQ(0, be32dec(&buf[20]));
		ATF_CHECK_EQ(0, be32dec(&buf[24]));
	}

	buf = scsi_in(t, 0, CDB(0x12, 1, 0xb1, 0, 255), 255);
	ATF_CHECK_EQ(0xb1, buf[1]);
	ATF_CHECK_EQ(0x3c, be16dec(&buf[2]));
	ATF_CHECK_EQ(1, be16dec(&buf[4]));		/* does not rotate */

	buf = scsi_in(t, 0, CDB(0x12, 1, 0xb2, 0, 255), 255);
	ATF_CHECK_EQ(0xb2, buf[1]);
	ATF_CHECK_EQ(4, be16dec(&buf[2]));
	ATF_CHECK_EQ(0x80, buf[5]);			/* LBPU only */
	ATF_CHECK_EQ(0x02, buf[6]);			/* thin */

	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0x12, 1, 0x81, 0, 255), T_IN,
	    255));

	/* A well-known LU has no block device pages and no mode pages. */
	buf = scsi_in(t, 0xd0, CDB(0x12, 1, 0x00, 0, 255), 255);
	ATF_CHECK_EQ(0x1e, buf[0]);
	ATF_CHECK_EQ(sizeof(pages_wlun), be16dec(&buf[2]));
	ATF_CHECK_EQ(0, memcmp(&buf[4], pages_wlun, sizeof(pages_wlun)));
	buf = scsi_in(t, 0xd0, CDB(0x12, 1, 0x87, 0, 255), 255);
	ATF_CHECK_EQ(0, be16dec(&buf[2]));
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0xd0, CDB(0x12, 1, 0xb0, 0, 255),
	    T_IN, 255));
}

/* The longest serial number fits into the pages that have it. */
ATF_TC_WITHOUT_HEAD(inquiry_long_serial);
ATF_TC_BODY(inquiry_long_serial, tc)
{
	char opts[160], serial[256];
	const uint8_t *buf;
	struct tctx *t;

	memcpy(opts, "/a.img,ser=", 11);
	memset(&opts[11], 'S', 126);
	opts[11 + 126] = '\0';
	t = new_running(opts);
	read_serial(t, serial);
	ATF_CHECK_STREQ(&opts[11], serial);
	buf = scsi_in(t, 0, CDB(0x12, 1, 0x83, 0, 255), 255);
	ATF_CHECK_EQ(4 + buf[7], be16dec(&buf[2]));
	ATF_CHECK(memmem(&buf[8], buf[7], &opts[11], 126) != NULL);
	ATF_CHECK_EQ(T_FILL, buf[8 + buf[7]]);
}

/* 11.3.8 */
ATF_TC_WITHOUT_HEAD(read_capacity_10);
ATF_TC_BODY(read_capacity_10, tc)
{
	struct t_disk disk[] = {
		{ .path = "/1.img", .size = 4096, .sectsz = 512 },
		{ .path = "/2.img", .size = 4096ll << 32, .sectsz = 512 },
		{ .path = "/3.img", .size = (4096ll << 32) + 4096,
		    .sectsz = 512 },
	};
	const uint8_t *buf;
	struct tctx *t;
	size_t i;

	for (i = 0; i < nitems(disk); i++)
		t_disk(&disk[i]);
	t = new_ready("/a.img,lun.1.path=/1.img,lun.2.path=/2.img,"
	    "lun.3.path=/3.img");
	buf = scsi_in(t, 0, CDB(0x25), 8);
	ATF_CHECK_EQ(16383, be32dec(&buf[0]));
	ATF_CHECK_EQ(4096, be32dec(&buf[4]));
	ATF_CHECK_EQ(T_FILL, buf[8]);
	check_residual(t, 0, 0);
	ATF_CHECK_EQ(0, be32dec(scsi_in(t, 1, CDB(0x25), 8)));
	/* The last LBA is FFFFFFFFh, then it does not fit. */
	ATF_CHECK_EQ(0xffffffff, be32dec(scsi_in(t, 2, CDB(0x25), 8)));
	ATF_CHECK_EQ(0xffffffff, be32dec(scsi_in(t, 3, CDB(0x25), 8)));
	ATF_CHECK_EQ(1ull << 32, be64dec(scsi_in(t, 3, CDB(0x9e, 0x10, 0, 0, 0,
	    0, 0, 0, 0, 0, 0, 0, 0, 32), 32)));
}

/* 11.3.9 */
ATF_TC_WITHOUT_HEAD(read_capacity_16);
ATF_TC_BODY(read_capacity_16, tc)
{
	struct t_disk nodel = { .path = "/nodel.img", .size = 1024 * 1024,
	    .sectsz = 512 };
	const uint8_t *buf;
	struct tctx *t;
	int i;

	t_disk(&nodel);
	t = new_ready("/a.img,lun.1.path=/nodel.img");
	buf = scsi_in(t, 0,
	    CDB(0x9e, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32), 32);
	ATF_CHECK_EQ(16383, be64dec(&buf[0]));
	ATF_CHECK_EQ(4096, be32dec(&buf[8]));
	ATF_CHECK_EQ(0, buf[12]);
	ATF_CHECK_EQ(0, buf[13]);
	ATF_CHECK_EQ(0x80, buf[14]);			/* TPE, no TPRZ */
	for (i = 15; i < 32; i++)
		ATF_CHECK_EQ(0, buf[i]);
	ATF_CHECK_EQ(T_FILL, buf[32]);

	/* Fully provisioned, and cut to the allocation length */
	buf = scsi_in(t, 1, CDB(0x9e, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	    15), 32);
	ATF_CHECK_EQ(255, be64dec(&buf[0]));
	ATF_CHECK_EQ(0, buf[14]);
	ATF_CHECK_EQ(T_FILL, buf[15]);
	check_residual(t, RESP_U, 32 - 15);

	/* Another service action, such as GET LBA STATUS */
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0x9e, 0x12, 0, 0, 0, 0, 0, 0,
	    0, 0, 0, 0, 0, 32), T_IN, 32));
}

/* 11.3.12 */
ATF_TC_WITHOUT_HEAD(report_luns);
ATF_TC_BODY(report_luns, tc)
{
	static const uint8_t luns[] = { 0, 2 };
	static const uint8_t wluns[] = { 0x01, 0x30, 0x44, 0x50 };
	const uint8_t *buf;
	struct tctx *t;
	size_t i;

	t = new_running("/a.img,lun.2.path=/b.img");
	buf = scsi_in(t, 0, CDB(0xa0, 0, 0, 0, 0, 0, 0, 0, 0, 255), 255);
	ATF_CHECK_EQ(16, be32dec(&buf[0]));
	ATF_CHECK_EQ(0, be32dec(&buf[4]));
	for (i = 0; i < nitems(luns); i++)
		ATF_CHECK_EQ((uint64_t)luns[i] << 48,
		    be64dec(&buf[8 + i * 8]));
	check_residual(t, RESP_U, 255 - 24);

	buf = scsi_in(t, 0x81, CDB(0xa0, 0, 1, 0, 0, 0, 0, 0, 0, 255), 255);
	ATF_CHECK_EQ(32, be32dec(&buf[0]));
	for (i = 0; i < nitems(wluns); i++)
		ATF_CHECK_EQ(0xc1ull << 56 | (uint64_t)wluns[i] << 48,
		    be64dec(&buf[8 + i * 8]));

	buf = scsi_in(t, 2, CDB(0xa0, 0, 2, 0, 0, 0, 0, 0, 0, 255), 255);
	ATF_CHECK_EQ(48, be32dec(&buf[0]));
	ATF_CHECK_EQ(2ull << 48, be64dec(&buf[16]));
	ATF_CHECK_EQ(0xc101ull << 48, be64dec(&buf[24]));
	ATF_CHECK_EQ(0xc150ull << 48, be64dec(&buf[48]));

	/* The length counts all LUs, also those that do not fit. */
	buf = scsi_in(t, 0, CDB(0xa0, 0, 0, 0, 0, 0, 0, 0, 0, 16), 16);
	ATF_CHECK_EQ(16, be32dec(&buf[0]));
	ATF_CHECK_EQ(T_FILL, buf[16]);
	check_residual(t, 0, 0);

	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0xa0, 0, 3, 0, 0, 0, 0, 0, 0,
	    255), T_IN, 255));

	/* It ran with a pending unit attention and did not clear it. */
	ATF_CHECK_EQ(0x62900, test_unit_ready(t, 0));

	/* All 8 LUs and the well-known ones, the longest list */
	t = new_running("/a.img,lun.1.path=/a,lun.2.path=/a,lun.3.path=/a,"
	    "lun.4.path=/a,lun.5.path=/a,lun.6.path=/a,lun.7.path=/a");
	buf = scsi_in(t, 0, CDB(0xa0, 0, 2, 0, 0, 0, 0, 0, 0, 255), 255);
	ATF_CHECK_EQ(96, be32dec(&buf[0]));
	ATF_CHECK_EQ(7ull << 48, be64dec(&buf[64]));
	ATF_CHECK_EQ(0xc150ull << 48, be64dec(&buf[96]));
	ATF_CHECK_EQ(T_FILL, buf[104]);
}

/* The undefined behavior sanitizer finds a wrong conversion of the length. */
ATF_TC_WITHOUT_HEAD(allocation_length_max);
ATF_TC_BODY(allocation_length_max, tc)
{
	const uint8_t *buf;
	struct tctx *t;

	t = new_ready("/a.img");
	buf = scsi_in(t, 0, CDB(0xa0, 0, 0, 0, 0, 0, 0xff, 0xff, 0xff, 0xff),
	    255);
	ATF_CHECK_EQ(8, be32dec(&buf[0]));
	check_residual(t, RESP_U, 255 - 16);
	buf = scsi_in(t, 0, CDB(0x9e, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff,
	    0xff, 0xff), 255);
	ATF_CHECK_EQ(16383, be64dec(&buf[0]));
	check_residual(t, RESP_U, 255 - 32);
}

#define	MODE_RW		8	/* offsets with all pages, headers included */
#define	MODE_CACHE	20
#define	MODE_CONTROL	40
#define	MODE_LEN	52

/* Reads all mode pages of LU 0.  pc is the page control field. */
static const uint8_t *
mode_sense(struct tctx *t, uint8_t pc)
{

	return (scsi_in(t, 0, CDB(0x5a, 0x08, pc << 6 | 0x3f, 0, 0, 0, 0, 0,
	    255), 255));
}

/* 11.3.4 and 11.4 */
ATF_TC_WITHOUT_HEAD(mode_sense_10);
ATF_TC_BODY(mode_sense_10, tc)
{
	/* Tables 11-63, 11-65 and 11-67.  All pages can be saved. */
	static const uint8_t pages[MODE_LEN - 8] = {
		[0] = 0x81, 0x0a, 0x80,
		[12] = 0x88, 0x12, 0x04,
		[32] = 0x8a, 0x0a, 0x00, 0x10,
	};
	static const struct {
		uint8_t	page;
		uint8_t	subpage;
		uint8_t	off;	/* in pages[] */
		uint8_t	len;	/* 0: 5/24/00 */
	} reads[] = {
		{ 0x01, 0x00, 0, 12 },
		{ 0x08, 0x00, 12, 20 },
		{ 0x0a, 0x00, 32, 12 },
		{ 0x3f, 0x00, 0, 44 },
		{ 0x3f, 0xff, 0, 44 },
		{ 0x0a, 0xff, 32, 12 },
		{ 0x00, 0x00, 0, 0 },
		{ 0x02, 0x00, 0, 0 },
		{ 0x1c, 0x00, 0, 0 },
		{ 0x3e, 0x00, 0, 0 },
		{ 0x3f, 0x01, 0, 0 },
		{ 0x0a, 0x01, 0, 0 },
	};
	const uint8_t *buf;
	struct tctx *t;
	size_t i;
	uint8_t pc;

	t = new_ready("/a.img,lun.1.path=/b.img,lun.1.ro=true");
	for (i = 0; i < nitems(reads); i++) {
		if (reads[i].len == 0) {
			ATF_CHECK_EQ_MSG(0x52400, scsi_code(t, 0, CDB(0x5a, 0,
			    reads[i].page, reads[i].subpage, 0, 0, 0, 0, 255),
			    T_IN, 255), "page %02x", reads[i].page);
			continue;
		}
		buf = scsi_in(t, 0, CDB(0x5a, 0, reads[i].page,
		    reads[i].subpage, 0, 0, 0, 0, 255), 255);
		ATF_CHECK_EQ(6 + reads[i].len, be16dec(&buf[0]));
		ATF_CHECK_EQ(0, buf[2]);
		ATF_CHECK_EQ(0x10, buf[3]);		/* DPOFUA, no WP */
		ATF_CHECK_EQ(0, be32dec(&buf[4]));
		ATF_CHECK_EQ_MSG(0, memcmp(&buf[8], &pages[reads[i].off],
		    reads[i].len), "page %02x", reads[i].page);
		ATF_CHECK_EQ(T_FILL, buf[8 + reads[i].len]);
		check_residual(t, RESP_U, 255 - 8 - reads[i].len);
	}

	/* Default and saved values are the same after power on. */
	for (pc = 2; pc <= 3; pc++)
		ATF_CHECK_EQ(0, memcmp(mode_sense(t, pc) + 8, pages,
		    sizeof(pages)));

	/* WCE, RCD and SWP can be changed. */
	buf = mode_sense(t, 1);
	for (i = 8; i < MODE_LEN; i++) {
		if (i == MODE_RW || i == MODE_CACHE || i == MODE_CONTROL ||
		    i == MODE_RW + 1 || i == MODE_CACHE + 1 ||
		    i == MODE_CONTROL + 1)
			ATF_CHECK_EQ(pages[i - 8], buf[i]);
		else if (i == MODE_CACHE + 2)
			ATF_CHECK_EQ(0x05, buf[i]);
		else if (i == MODE_CONTROL + 4)
			ATF_CHECK_EQ(0x08, buf[i]);
		else
			ATF_CHECK_EQ_MSG(0, buf[i], "byte %zu", i);
	}

	/* The backend of LU 1 is read-only. */
	buf = scsi_in(t, 1, CDB(0x5a, 0, 0x3f, 0, 0, 0, 0, 0, 255), 255);
	ATF_CHECK_EQ(0x90, buf[3]);

	/* The header tells the whole length. */
	buf = scsi_in(t, 0, CDB(0x5a, 0, 0x3f, 0, 0, 0, 0, 0, 8), 8);
	ATF_CHECK_EQ(MODE_LEN - 2, be16dec(&buf[0]));
	ATF_CHECK_EQ(T_FILL, buf[8]);
	check_residual(t, 0, 0);
}

/* 11.3.3 and 11.4 */
ATF_TC_WITHOUT_HEAD(mode_select_10);
ATF_TC_BODY(mode_select_10, tc)
{
	static const struct {
		const char	*name;
		uint8_t		off;	/* the byte that is wrong */
		uint8_t		value;
		uint8_t		len;
		uint32_t	code;
	} bad[] = {
		{ "block descriptor",	7,	8,	MODE_LEN, 0x52600 },
		{ "subpage format",	MODE_CACHE, 0x48, MODE_LEN, 0x52600 },
		{ "unknown page",	MODE_CACHE, 0x02, MODE_LEN, 0x52600 },
		{ "page length",	MODE_CACHE + 1, 0x13, MODE_LEN,
		    0x52600 },
		{ "TST",		MODE_CONTROL + 2, 0x20, MODE_LEN,
		    0x52600 },
		{ "busy timeout",	MODE_CONTROL + 9, 1, MODE_LEN,
		    0x52600 },
		{ "AWRE",		MODE_RW + 2, 0, MODE_LEN, 0x52600 },
		{ "short header",	0, 0, 7, 0x51a00 },
		{ "short page header",	0, 0, MODE_CACHE + 1, 0x51a00 },
		{ "short page",		0, 0, MODE_LEN - 1, 0x51a00 },
	};
	uint8_t all[MODE_LEN], list[MODE_LEN];
	const uint8_t *buf;
	struct tctx *t;
	size_t i;

	t = new_ready("/a.img,lun.1.path=/b.img");
	memcpy(all, mode_sense(t, 0), sizeof(all));

	/* Clear WCE with a single page, for now only. */
	memset(list, 0, sizeof(list));
	memcpy(&list[8], &all[MODE_CACHE], 20);
	list[8] &= ~0x80;			/* PS is reserved here */
	list[10] = 0x01;			/* RCD */
	ATF_CHECK_EQ(0, scsi_out(t, 0, CDB(0x55, 0x10, 0, 0, 0, 0, 0, 0, 28),
	    list, 28));
	check_residual(t, 0, 0);
	buf = mode_sense(t, 0);
	ATF_CHECK_EQ(0x88, buf[MODE_CACHE]);
	ATF_CHECK_EQ(0x01, buf[MODE_CACHE + 2]);
	ATF_CHECK_EQ(0x04, mode_sense(t, 2)[MODE_CACHE + 2]);
	ATF_CHECK_EQ(0x04, mode_sense(t, 3)[MODE_CACHE + 2]);
	/* The other LU has its own pages. */
	ATF_CHECK_EQ(0x04, scsi_in(t, 1, CDB(0x5a, 0, 0x08, 0, 0, 0, 0, 0,
	    255), 255)[10]);

	/* No list is no error.  SP saves the current values. */
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x55, 0x10), T_NONE, 0));
	ATF_CHECK_EQ(0x04, mode_sense(t, 3)[MODE_CACHE + 2]);
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x55, 0x11), T_NONE, 0));
	ATF_CHECK_EQ(0x01, mode_sense(t, 3)[MODE_CACHE + 2]);
	ATF_CHECK_EQ(0x04, mode_sense(t, 2)[MODE_CACHE + 2]);

	/* All pages at once.  SWP write protects the LU, 11.4.1.4. */
	memcpy(list, all, sizeof(list));
	list[MODE_CONTROL + 4] = 0x08;
	ATF_CHECK_EQ(0, scsi_out(t, 0, CDB(0x55, 0x11, 0, 0, 0, 0, 0, 0,
	    MODE_LEN), list, MODE_LEN));
	buf = mode_sense(t, 3);
	ATF_CHECK_EQ(0x90, buf[3]);
	ATF_CHECK_EQ(0x04, buf[MODE_CACHE + 2]);
	ATF_CHECK_EQ(0x08, buf[MODE_CONTROL + 4]);
	ATF_CHECK(!lu_write_protected(t, 1));
	ATF_CHECK_EQ(0, scsi_out(t, 0, CDB(0x55, 0x11, 0, 0, 0, 0, 0, 0,
	    MODE_LEN), all, MODE_LEN));
	ATF_CHECK(!lu_write_protected(t, 0));

	/* A bad list changes nothing, not even the pages before the error. */
	for (i = 0; i < nitems(bad); i++) {
		memcpy(list, all, sizeof(list));
		list[MODE_CACHE + 2] = 0x01;
		if (bad[i].off != 0)
			list[bad[i].off] = bad[i].value;
		ATF_CHECK_EQ_MSG(bad[i].code, scsi_out(t, 0, CDB(0x55, 0x10, 0,
		    0, 0, 0, 0, 0, bad[i].len), list, bad[i].len), "%s",
		    bad[i].name);
		ATF_CHECK_EQ_MSG(0, memcmp(mode_sense(t, 0), all, MODE_LEN),
		    "%s", bad[i].name);
	}

	/* A page header of one byte.  The rest of the model's buffer is 55h. */
	memset(t_mem(t, T_DATA), 0x55, 4096);
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x3b, 2, 0, 0, 0, 0, 0, 0x10, 0),
	    T_OUT, 4096));
	ATF_CHECK_EQ(0x51a00, scsi_out(t, 0, CDB(0x55, 0x10, 0, 0, 0, 0, 0, 0,
	    MODE_CACHE + 1), all, MODE_CACHE + 1));

	/* No page format, and a list that is longer than any valid one */
	ATF_CHECK_EQ(0x52400, scsi_out(t, 0, CDB(0x55, 0x00, 0, 0, 0, 0, 0, 0,
	    MODE_LEN), all, MODE_LEN));
	ATF_CHECK_EQ(0x52400, scsi_out(t, 0, CDB(0x55, 0x10, 0, 0, 0, 0, 0,
	    0xff, 0xff), all, MODE_LEN));

	/* The guest offers less than the CDB says. */
	ATF_CHECK_EQ(0x51a00, scsi_out(t, 0, CDB(0x55, 0x10, 0, 0, 0, 0, 0, 0,
	    MODE_LEN), all, 28));
	check_residual(t, RESP_O, MODE_LEN - 28);
	ATF_CHECK_EQ(0, memcmp(mode_sense(t, 0), all, MODE_LEN));
}

/* 11.3.17 */
ATF_TC_WITHOUT_HEAD(request_sense);
ATF_TC_BODY(request_sense, tc)
{
	const uint8_t *buf;
	struct tctx *t;

	t = new_running("/a.img");

	/* A REQUEST SENSE that fails keeps the unit attention. */
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0x03, 1, 0, 0, 252), T_IN,
	    252));
	buf = scsi_in(t, 0, CDB(0x03, 0, 0, 0, 252), 252);
	ATF_CHECK_EQ(0x70, buf[0]);
	ATF_CHECK_EQ(10, buf[7]);
	ATF_CHECK_EQ(0x62900, sense_code(buf));
	ATF_CHECK_EQ(T_FILL, buf[18]);
	check_residual(t, RESP_U, 252 - 18);

	/* It is reported once. */
	buf = scsi_in(t, 0, CDB(0x03, 0, 0, 0, 252), 252);
	ATF_CHECK_EQ(0x70, buf[0]);
	ATF_CHECK_EQ(0, sense_code(buf));
	ATF_CHECK_EQ(0, test_unit_ready(t, 0));
}

ATF_TC_WITHOUT_HEAD(unit_attention);
ATF_TC_BODY(unit_attention, tc)
{
	static const uint8_t luns[] = { 0, 3, 0x81, 0xb0, 0xc4, 0xd0 };
	/* All but REQUEST SENSE, INQUIRY and REPORT LUNS */
	static const uint8_t opcodes[] = {
		0x00, 0x04, 0x08, 0x0a, 0x1b, 0x1d, 0x25, 0x28, 0x2a, 0x2f,
		0x34, 0x35, 0x3b, 0x42, 0x55, 0x5a, 0x88, 0x8a, 0x9e
	};
	struct tctx *t;
	size_t i;

	t = new_running("/a.img,lun.3.path=/b.img");
	for (i = 0; i < nitems(luns); i++) {
		(void)scsi_in(t, luns[i], CDB(0x12, 0, 0, 0, 36), 36);
		/* An opcode that the LU does not have is refused as such. */
		ATF_CHECK_EQ(0x52000, scsi_code(t, luns[i], CDB(0xff), T_NONE,
		    0));
		ATF_CHECK_EQ_MSG(0x62900, test_unit_ready(t, luns[i]),
		    "lun %#x", luns[i]);
		ATF_CHECK_EQ(luns[i] == 0xb0 ? 0x20403 : 0,
		    test_unit_ready(t, luns[i]));
	}

	/* A command with a bad field reports it as well and does not run. */
	t = new_running("/a.img");
	ATF_CHECK_EQ(0x62900, scsi_code(t, 0, CDB(0x5a, 0, 0x02, 0, 0, 0, 0, 0,
	    255), T_IN, 255));
	check_residual(t, RESP_U, 255);
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0x5a, 0, 0x02, 0, 0, 0, 0, 0,
	    255), T_IN, 255));

	for (i = 0; i < nitems(opcodes); i++) {
		t_tm(t, 0, 0x08, 0, 0);			/* LOGICAL UNIT RESET */
		ATF_REQUIRE_EQ(0, tm_service(t, 0));
		ATF_CHECK_EQ_MSG(0x62900, scsi_code(t, 0, CDB(opcodes[i]),
		    T_NONE, 0), "opcode %02x", opcodes[i]);
	}
}

ATF_TC_WITHOUT_HEAD(sense_codes);
ATF_TC_BODY(sense_codes, tc)
{
	/* PRE-FETCH(16), SYNCHRONIZE CACHE(16) and READ BUFFER are optional. */
	static const uint8_t absent[] = { 0x90, 0x91, 0x3c };
	struct tctx *t;
	size_t i;

	t = new_running("/a.img");
	ATF_CHECK_EQ(0x52500, test_unit_ready(t, 5));
	ATF_CHECK_EQ(0x62900, test_unit_ready(t, 0));
	ATF_CHECK_EQ(0, test_unit_ready(t, 0));
	ATF_CHECK_EQ(0x52000, scsi_code(t, 0, CDB(0xff), T_NONE, 0));
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0x5a, 0, 0x3e, 0, 0, 0, 0, 0,
	    255), T_IN, 255));
	for (i = 0; i < nitems(absent); i++)
		ATF_CHECK_EQ_MSG(0x52000, scsi_code(t, 0, CDB(absent[i]),
		    T_NONE, 0), "opcode %02x", absent[i]);
}

/* SPC: how a device answers for an LU that it does not have */
ATF_TC_WITHOUT_HEAD(absent_lun);
ATF_TC_BODY(absent_lun, tc)
{
	static const uint8_t luns[] = { 0, 5, 8, 0x7f, 0x80, 0xd1, 0xff };
	const uint8_t *buf;
	struct tctx *t;
	size_t i;

	t = new_running("lun.2.path=/a.img");
	for (i = 0; i < nitems(luns); i++) {
		buf = scsi_in(t, luns[i], CDB(0x12, 0, 0, 0, 36), 36);
		ATF_CHECK_EQ(0x7f, buf[0]);
		ATF_CHECK_EQ(0x06, buf[2]);
		ATF_CHECK_EQ(31, buf[4]);
		ATF_CHECK_EQ(0x52500, scsi_code(t, luns[i], CDB(0x12, 1, 0, 0,
		    255), T_IN, 255));
		buf = scsi_in(t, luns[i], CDB(0x03, 0, 0, 0, 18), 18);
		ATF_CHECK_EQ(0x52500, sense_code(buf));
		ATF_CHECK_EQ(0x52500, test_unit_ready(t, luns[i]));
		ATF_CHECK_EQ(0x52500, scsi_code(t, luns[i], CDB(0xff), T_NONE,
		    0));
		ATF_CHECK_EQ(0x52500, scsi_code(t, luns[i], CDB(0x25), T_IN,
		    8));
	}
	/* A guest finds LU 2 through LUN 0. */
	buf = scsi_in(t, 0, CDB(0xa0, 0, 0, 0, 0, 0, 0, 0, 0, 255), 255);
	ATF_CHECK_EQ(8, be32dec(&buf[0]));
	ATF_CHECK_EQ(2ull << 48, be64dec(&buf[8]));
	ATF_CHECK_EQ(0x52500, scsi_code(t, 5, CDB(0xa0, 0, 0, 0, 0, 0, 0, 0, 0,
	    255), T_IN, 255));
}

/* 10.8.5, without the commands of RPMB */
ATF_TC_WITHOUT_HEAD(wlun_filter);
ATF_TC_BODY(wlun_filter, tc)
{
	static const uint8_t opcodes[] = {
		0x00, 0x03, 0x04, 0x08, 0x0a, 0x12, 0x1b, 0x1d, 0x25, 0x28,
		0x2a, 0x2f, 0x34, 0x35, 0x3b, 0x42, 0x55, 0x5a, 0x88, 0x8a,
		0x9e, 0xa0, 0xa2, 0xb5
	};
	static const struct {
		uint8_t	lun;
		uint8_t	listed[3];	/* besides 00h, 03h and 12h */
	} wluns[] = {
		{ 0x81, { 0xa0 } }, { 0xb0, { 0x08, 0x28, 0x88 } },
		{ 0xc4, { 0 } }, { 0xd0, { 0x04, 0x1b } }
	};
	struct tctx *t;
	size_t i, j;
	uint8_t op;
	bool listed;

	t = new_running("/a.img");
	ATF_CHECK_EQ(0x52000, scsi_code(t, 0xd0, CDB(0x28, 0, 0, 0, 0, 0, 0, 0,
	    1), T_IN, 4096));
	ATF_CHECK_EQ(0x1e, scsi_in(t, 0xb0, CDB(0x12, 0, 0, 0, 36), 36)[0]);
	ATF_CHECK_EQ(0x1e, scsi_in(t, 0xc4, CDB(0x12, 0, 0, 0, 36), 36)[0]);
	ATF_CHECK(test_unit_ready(t, 0xb0) != 0);
	/* No boot LU is set, so this is not only the unit attention. */
	ATF_CHECK(test_unit_ready(t, 0xb0) != 0);

	t = new_ready("/a.img");
	for (i = 0; i < nitems(wluns); i++) {
		for (j = 0; j < nitems(opcodes); j++) {
			op = opcodes[j];
			listed = op == 0x00 || op == 0x03 || op == 0x12 ||
			    op == wluns[i].listed[0] ||
			    op == wluns[i].listed[1] ||
			    op == wluns[i].listed[2];
			ATF_CHECK_EQ_MSG(!listed, scsi_code(t, wluns[i].lun,
			    CDB(op), T_NONE, 0) == 0x52000,
			    "lun %02x, opcode %02x", wluns[i].lun, op);
		}
	}
}

/* 10.8.5: no LU is mapped to the Boot well-known LU, so it is not ready. */
ATF_TC_WITHOUT_HEAD(boot_wlun_read);
ATF_TC_BODY(boot_wlun_read, tc)
{
	static const uint8_t reads[][16] = {
		{ 0x08, 0, 0, 0, 1 },
		{ 0x28, 0, 0, 0, 0, 0, 0, 0, 1 },
		{ 0x88, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 },
	};
	struct tctx *t;
	size_t i;

	for (i = 0; i < nitems(reads); i++) {
		t = new_running("/a.img");
		ATF_CHECK_EQ(0x62900, scsi_code(t, 0xb0, reads[i], T_IN,
		    4096));
		ATF_CHECK_EQ(0x20403, scsi_code(t, 0xb0, reads[i], T_IN,
		    4096));
		check_residual(t, RESP_U, 4096);
		ATF_CHECK_EQ(0x20403, test_unit_ready(t, 0xb0));
	}
}

/* 10.7.2.1 */
ATF_TC_WITHOUT_HEAD(residual);
ATF_TC_BODY(residual, tc)
{
	const uint8_t *buf;
	struct tctx *t;

	t = new_ready("/a.img");
	(void)scsi_in(t, 0, CDB(0x12, 0, 0, 0, 255), 255);
	check_residual(t, RESP_U, 219);

	/* EDTL is smaller than the data, then than the allocation length. */
	buf = scsi_in(t, 0, CDB(0x12, 0, 0, 0, 255), 10);
	ATF_CHECK_EQ(0x02, buf[7]);
	ATF_CHECK_EQ('H', buf[9]);
	ATF_CHECK_EQ(T_FILL, buf[12]);
	check_residual(t, RESP_O, 26);
	(void)scsi_in(t, 0, CDB(0x12, 0, 0, 0, 20), 16);
	check_residual(t, RESP_O, 4);
	/* The allocation length is smaller than EDTL. */
	buf = scsi_in(t, 0, CDB(0x12, 0, 0, 0, 20), 36);
	ATF_CHECK_EQ(T_FILL, buf[20]);
	check_residual(t, RESP_U, 16);

	/* An allocation length of 0 is no error. */
	buf = scsi_in(t, 0, CDB(0x12), 36);
	ATF_CHECK_EQ(T_FILL, buf[0]);
	check_residual(t, RESP_U, 36);

	/* Without the R flag nothing is sent. */
	memset(t_mem(t, T_DATA), T_FILL, 36);
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x12, 0, 0, 0, 36), T_NONE, 36));
	ATF_CHECK_EQ(T_FILL, *(uint8_t *)t_mem(t, T_DATA));
	check_residual(t, RESP_O, 36);

	/* A command without data, and one that fails */
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x00), T_IN, 512));
	check_residual(t, RESP_U, 512);
	ATF_CHECK_EQ(0, test_unit_ready(t, 0));
	check_residual(t, 0, 0);
	ATF_CHECK_EQ(0x52000, scsi_code(t, 0, CDB(0xff), T_OUT, 512));
	check_residual(t, RESP_U, 512);
}

/* 11.3.23 */
ATF_TC_WITHOUT_HEAD(send_diagnostic);
ATF_TC_BODY(send_diagnostic, tc)
{
	struct tctx *t;

	t = new_running("/a.img");
	ATF_CHECK_EQ(0x62900, scsi_code(t, 0, CDB(0x1d, 0x04), T_NONE, 0));
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x1d, 0x04), T_NONE, 0));
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x1d, 0x07), T_NONE, 0));
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x1d, 0x00), T_NONE, 0));
	/* Other self tests and diagnostic pages */
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0x1d, 0x20), T_NONE, 0));
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0x1d, 0x10, 0, 0, 8), T_OUT,
	    8));
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0x1d, 0x10, 0, 1, 0), T_OUT,
	    256));
}

/* 11.3.28.  The model has no firmware update, so mode 0Eh is refused. */
ATF_TC_WITHOUT_HEAD(write_buffer);
ATF_TC_BODY(write_buffer, tc)
{
	struct tctx *t;
	int mode;

	t = new_ready("/a.img,ro");
	memset(t_mem(t, T_DATA), 0x55, 4096);
	for (mode = 0; mode < 0x20; mode++) {
		ATF_CHECK_EQ_MSG(mode == 0x02 ? 0 : 0x52400, scsi_code(t, 0,
		    CDB(0x3b, mode, 0, 0, 0, 0, 0, 0x10, 0), T_OUT, 4096),
		    "mode %02x", mode);
		check_residual(t, mode == 0x02 ? 0 : RESP_U,
		    mode == 0x02 ? 0 : 4096);
	}
	/* Buffer 0 has 4096 bytes. */
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x3b, 2, 0, 0, 0x10, 0, 0, 0, 0),
	    T_NONE, 0));
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x3b, 2, 0, 0, 0x0f, 0, 0, 1, 0),
	    T_OUT, 256));
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0x3b, 2, 0, 0, 0x0f, 1, 0, 1,
	    0), T_OUT, 256));
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0x3b, 2, 0, 0xff, 0xff, 0xff,
	    0xff, 0xff, 0xff), T_OUT, 4096));
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0x3b, 2, 1, 0, 0, 0, 0, 0,
	    4), T_OUT, 4));
	/* The guest offers less than the CDB says. */
	ATF_CHECK_EQ(0x51a00, scsi_code(t, 0, CDB(0x3b, 2, 0, 0, 0, 0, 0, 1,
	    0), T_OUT, 64));
	check_residual(t, RESP_O, 256 - 64);
}

/*
 * FORMAT UNIT, 11.3.18 and 12.2.3.4.  Most of these disks are small, because a
 * format writes every block.
 */

#define	FORMAT_BLOCKS	BLOCKIF_IOV_MAX		/* in one request at most */

/* Changes SWP of an LU whose other mode pages have the default values. */
static void
set_swp(struct tctx *t, uint8_t lun, bool swp)
{
	uint8_t list[MODE_LEN];

	memcpy(list, mode_sense(t, 2), sizeof(list));
	list[MODE_CONTROL + 4] = swp ? 0x08 : 0;
	ATF_CHECK_EQ(0, scsi_out(t, lun, CDB(0x55, 0x10, 0, 0, 0, 0, 0, 0,
	    MODE_LEN), list, MODE_LEN));
}

static void
put_format(struct tctx *t, int slot, uint8_t lun)
{

	t_cdb(t, slot, lun, CDB(0x04), T_NONE, 0, 0);
}

/* Puts a READ(10) of one block into slot, with an LBA below 65536. */
static void
put_read_1(struct tctx *t, int slot, uint8_t lun, uint16_t lba)
{

	t_cdb(t, slot, lun, CDB(0x28, 0, 0, 0, lba >> 8, lba & 0xff, 0, 0, 1),
	    T_IN, T_DATA + slot * UFS_BLOCK_SIZE, UFS_BLOCK_SIZE);
}

static void
put_ordered(struct tctx *t, int slot)
{
	struct ufshci_upiu_header *req;

	req = t_mem(t, (uint64_t)t_utrd(t, slot)->
	    utp_command_descriptor_base_address);
	req->task_attribute = 1;
}

/* Checks that a command to lun has ended, and returns its sense code. */
static uint32_t
code_of(struct tctx *t, int slot, uint8_t lun)
{

	return (sense_code(scsi_response(t, slot, lun)->sense_data));
}

/* Checks that request i writes zeros to a range of blocks of an LU. */
static void
check_zeros(int i, int lun, uint64_t lba, uint64_t blocks)
{
	static const uint8_t zeros[UFS_BLOCK_SIZE];
	const struct blockif_req *breq;
	int n;

	ATF_REQUIRE_MSG(i < blk_npending(), "no request %d", i);
	breq = blk_req(i);
	ATF_CHECK_EQ(BLK_WRITE, blk_op(i));
	ATF_CHECK_EQ(lun, blk_lun(i));
	ATF_CHECK_EQ_MSG(lba * UFS_BLOCK_SIZE, (uint64_t)breq->br_offset,
	    "LU %d, block %ju: offset %jd", lun, (uintmax_t)lba,
	    (intmax_t)breq->br_offset);
	ATF_CHECK_EQ_MSG(blocks * UFS_BLOCK_SIZE, (uint64_t)breq->br_resid,
	    "LU %d, block %ju: length %zd", lun, (uintmax_t)lba,
	    breq->br_resid);
	for (n = 0; n < breq->br_iovcnt; n++) {
		ATF_REQUIRE(breq->br_iov[n].iov_len <= sizeof(zeros));
		ATF_CHECK_EQ(0, memcmp(zeros, breq->br_iov[n].iov_base,
		    breq->br_iov[n].iov_len));
	}
}

/*
 * Runs a format, which has to be the only command with a request, from block
 * lba of an LU to its end and through the flush after that.
 */
static void
do_format(struct tctx *t, int slot, int lun, uint64_t lba, uint64_t blocks)
{
	uint64_t n;

	for (; lba < blocks; lba += n) {
		n = MIN(blocks - lba, FORMAT_BLOCKS);
		ATF_CHECK_EQ(1, blk_npending());
		check_zeros(0, lun, lba, n);
		blk_done(0, 0, 0);
	}
	ATF_REQUIRE_EQ(1, blk_npending());
	ATF_CHECK_EQ(BLK_FLUSH, blk_op(0));
	ATF_CHECK_EQ(lun, blk_lun(0));
	check_unanswered(t, slot);
	blk_done(0, 0, 0);
}

/* The CDB, the unit attention and the write protection */
ATF_TC_WITHOUT_HEAD(format_unit);
ATF_TC_BODY(format_unit, tc)
{
	struct tctx *t;

	t = new_running("/a.img,lun.1.path=/b.img");
	ATF_CHECK_EQ(0x62900, scsi_code(t, 0, CDB(0x04), T_NONE, 0));
	ATF_CHECK_EQ(0x62900, scsi_code(t, 0xd0, CDB(0x04), T_NONE, 0));
	/* FMTPINFO, FMTDATA, DEFECT LIST FORMAT and the vendor byte */
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0x04, 0x40), T_NONE, 0));
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0x04, 0x80), T_NONE, 0));
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0x04, 0x10), T_OUT, 4));
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0x04, 0x04), T_NONE, 0));
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0xd0, CDB(0x04, 0, 1), T_NONE, 0));
	ATF_CHECK_EQ(0, blk_count());
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x04), T_NONE, 0));
	ATF_CHECK_EQ(129, blk_count());
	ATF_CHECK_EQ(0, scsi_code(t, 0xd0, CDB(0x04), T_NONE, 0));
	ATF_CHECK_EQ(2 * 129, blk_count());
	/* CMPLST and LONGLIST are ignored. */
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x04, 0x28), T_NONE, 0));
	ATF_CHECK_EQ(129, blk_count());

	/* SWP protects LU 1, and by that the whole device. */
	(void)test_unit_ready(t, 1);
	set_swp(t, 1, true);
	ATF_CHECK_EQ(1, blk_count());		/* the flush for SWP */
	ATF_CHECK_EQ(0x72700, scsi_code(t, 1, CDB(0x04), T_NONE, 0));
	ATF_CHECK_EQ(0x72700, scsi_code(t, 0xd0, CDB(0x04), T_NONE, 0));
	ATF_CHECK_EQ(0, blk_count());
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x04), T_NONE, 0));
	ATF_CHECK_EQ(129, blk_count());
	set_swp(t, 1, false);
	set_swp(t, 0, true);
	(void)blk_count();
	ATF_CHECK_EQ(0x72700, scsi_code(t, 0xd0, CDB(0x04), T_NONE, 0));
	ATF_CHECK_EQ(0, blk_count());

	/* So does a read-only backend. */
	t = new_ready("/a.img,lun.6.path=/b.img,lun.6.ro=true");
	ATF_CHECK_EQ(0x72700, scsi_code(t, 6, CDB(0x04), T_NONE, 0));
	ATF_CHECK_EQ(0x72700, scsi_code(t, 0xd0, CDB(0x04), T_NONE, 0));
	ATF_CHECK_EQ(0, blk_count());
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x04), T_NONE, 0));
	ATF_CHECK_EQ(129, blk_count());
}

/* Every block of an LU is written once, also when the LU can unmap. */
ATF_TC_WITHOUT_HEAD(format_lu);
ATF_TC_BODY(format_lu, tc)
{
	static uint8_t data[UFS_BLOCK_SIZE];
	struct t_disk disks[] = {
		{ .path = "/a.img", .size = 1 * UFS_BLOCK_SIZE,
		    .sectsz = 512, .candelete = true },
		{ .path = "/b.img", .size = 128 * UFS_BLOCK_SIZE,
		    .sectsz = 4096, .candelete = true },
		{ .path = "/c.img", .size = 129 * UFS_BLOCK_SIZE,
		    .sectsz = 512 },
		/* The LU does not have the last sector. */
		{ .path = "/d.img", .size = 300 * UFS_BLOCK_SIZE + 512,
		    .sectsz = 512, .candelete = true },
	};
	struct tctx *t;
	int lun;

	for (lun = 0; lun < (int)nitems(disks); lun++)
		t_disk(&disks[lun]);
	t = new_ready("/a.img,lun.1.path=/b.img,lun.2.path=/c.img,"
	    "lun.3.path=/d.img");
	memset(data, 0xff, sizeof(data));
	for (lun = 0; lun < (int)nitems(disks); lun++) {
		/* A WRITE BUFFER leaves data in the bounce buffer of slot 5. */
		ATF_CHECK_EQ(0, scsi_out(t, lun, CDB(0x3b, 2, 0, 0, 0, 0, 0,
		    0x10, 0), data, sizeof(data)));
		put_format(t, 5, lun);
		t_ring(t, 1u << 5);
		do_format(t, 5, lun, 0, disks[lun].size / UFS_BLOCK_SIZE);
		ATF_CHECK_EQ(0, code_of(t, 5, lun));
		ATF_CHECK_EQ(0, blk_npending());
	}
}

/* The largest size of a file.  The test skips most of it. */
ATF_TC_WITHOUT_HEAD(format_large);
ATF_TC_BODY(format_large, tc)
{
	struct t_disk disk = { .path = "/a.img",
	    .size = rounddown2(OFF_MAX, UFS_BLOCK_SIZE), .sectsz = 512 };
	const uint64_t blocks = disk.size / UFS_BLOCK_SIZE;
	struct ufs_task *task;
	struct tctx *t;

	t_disk(&disk);
	t = new_ready("/a.img");
	put_format(t, 0, 0);
	t_ring(t, 1);
	check_zeros(0, 0, 0, FORMAT_BLOCKS);
	task = blk_req(0)->br_param;
	task->done = (blocks - 3 - 2 * FORMAT_BLOCKS) * UFS_BLOCK_SIZE;
	blk_done(0, 0, 0);
	do_format(t, 0, 0, blocks - 3 - FORMAT_BLOCKS, blocks);
	ATF_CHECK_EQ(0, code_of(t, 0, 0));
}

/* A command to the Device LU formats all LUs that are enabled. */
ATF_TC_WITHOUT_HEAD(format_device);
ATF_TC_BODY(format_device, tc)
{
	struct t_disk disks[] = {
		{ .path = "/a.img", .size = 200 * UFS_BLOCK_SIZE,
		    .sectsz = 512 },
		{ .path = "/b.img", .size = 3 * UFS_BLOCK_SIZE,
		    .sectsz = 4096, .candelete = true },
		{ .path = "/c.img", .size = 150 * UFS_BLOCK_SIZE,
		    .sectsz = 512 },
	};
	struct tctx *t;
	size_t i;

	for (i = 0; i < nitems(disks); i++)
		t_disk(&disks[i]);
	t = new_ready("/a.img,lun.4.path=/b.img,lun.7.path=/c.img");
	put_format(t, 0, 0xd0);
	t_ring(t, 1);
	do_format(t, 0, 0, 0, 200);
	do_format(t, 0, 4, 0, 3);
	do_format(t, 0, 7, 0, 150);
	ATF_CHECK_EQ(0, code_of(t, 0, 0xd0));
	ATF_CHECK_EQ(0, blk_npending());

	/* The callback can run before block_if returns to the model. */
	blk_sync(true);
	(void)blk_count();
	ATF_CHECK_EQ(0, scsi_code(t, 0xd0, CDB(0x04), T_NONE, 0));
	ATF_CHECK_EQ(3 + 2 + 3, blk_count());
}

/* SWP counts when a format starts, not when it arrives or while it runs. */
ATF_TC_WITHOUT_HEAD(format_swp);
ATF_TC_BODY(format_swp, tc)
{
	struct t_disk disks[] = {
		{ .path = "/a.img", .size = 200 * UFS_BLOCK_SIZE,
		    .sectsz = 512 },
		{ .path = "/b.img", .size = 10 * UFS_BLOCK_SIZE,
		    .sectsz = 512 },
	};
	struct tctx *t;

	t_disk(&disks[0]);
	t_disk(&disks[1]);
	t = new_ready("/a.img,lun.1.path=/b.img");
	put_format(t, 0, 0xd0);
	put_format(t, 1, 0xd0);
	put_ordered(t, 1);
	t_ring(t, 0x3);
	ATF_CHECK_EQ(1, blk_npending());
	set_swp(t, 0, true);
	set_swp(t, 1, true);
	ATF_CHECK_EQ(0x72700, scsi_code(t, 1, CDB(0x2a, 0, 0, 0, 0, 0, 0, 0,
	    1), T_OUT, UFS_BLOCK_SIZE));
	do_format(t, 0, 0, 0, 200);
	check_unanswered(t, 1);
	do_format(t, 0, 1, 0, 10);
	ATF_CHECK_EQ(0, code_of(t, 0, 0xd0));
	ATF_CHECK_EQ(0x72700, code_of(t, 1, 0xd0));
	ATF_CHECK_EQ(0, blk_npending());

	/* The other way around: SWP is set only while the second one waits. */
	set_swp(t, 0, false);
	set_swp(t, 1, false);
	put_format(t, 0, 0xd0);
	put_format(t, 1, 0xd0);
	put_ordered(t, 1);
	t_ring(t, 1);
	set_swp(t, 1, true);
	t_ring(t, 1u << 1);
	set_swp(t, 1, false);
	do_format(t, 0, 0, 0, 200);
	do_format(t, 0, 1, 0, 10);
	ATF_CHECK_EQ(0, code_of(t, 0, 0xd0));
	do_format(t, 1, 0, 0, 200);
	do_format(t, 1, 1, 0, 10);
	ATF_CHECK_EQ(0, code_of(t, 1, 0xd0));
}

/* An error ends the command, and no block is written after it. */
ATF_TC_WITHOUT_HEAD(format_error);
ATF_TC_BODY(format_error, tc)
{
	/* A format has 3 writes and a flush for LU 0, and the same for LU 1. */
	static const struct {
		int	nth;		/* of these requests fails */
		int	error;
		ssize_t	resid;
	} errors[] = {
		{ 0, EIO, 128 * UFS_BLOCK_SIZE },
		{ 1, ENOSPC, 128 * UFS_BLOCK_SIZE },
		{ 1, 0, 512 },			/* only a part is written */
		{ 2, EIO, 44 * UFS_BLOCK_SIZE },
		{ 3, EIO, 0 },
		{ 4, EIO, 128 * UFS_BLOCK_SIZE },
		{ 7, EIO, 0 },
	};
	struct t_disk disks[] = {
		{ .path = "/a.img", .size = 300 * UFS_BLOCK_SIZE,
		    .sectsz = 512 },
		{ .path = "/b.img", .size = 290 * UFS_BLOCK_SIZE,
		    .sectsz = 512 },
	};
	struct tctx *t;
	size_t i;
	int n, nth;

	t_disk(&disks[0]);
	t_disk(&disks[1]);
	t = new_ready("/a.img,lun.1.path=/b.img");
	for (i = 0; i < nitems(errors); i++) {
		put_format(t, 0, 0xd0);
		t_ring(t, 1);
		for (n = 0; n < errors[i].nth; n++)
			blk_done(0, 0, 0);
		ATF_REQUIRE_EQ(1, blk_npending());
		ATF_CHECK_EQ(n < 4 ? 0 : 1, blk_lun(0));
		blk_done(0, errors[i].error, errors[i].resid);
		ATF_CHECK_EQ_MSG(0x30c00, code_of(t, 0, 0xd0), "case %zu", i);
		ATF_CHECK_EQ(0, blk_npending());
		ATF_CHECK_EQ(errors[i].nth + 1, blk_count());
	}

	/* block_if does not take a request. */
	for (nth = 0; nth < 8; nth++) {
		put_format(t, 0, 0xd0);
		for (n = 0; n <= nth; n++) {
			if (n == nth)
				blk_fail(E2BIG);
			if (n == 0)
				t_ring(t, 1);
			else
				blk_done(0, 0, 0);
		}
		ATF_CHECK_EQ_MSG(0x30c00, code_of(t, 0, 0xd0), "nth %d", nth);
		ATF_CHECK_EQ(0, blk_npending());
		ATF_CHECK_EQ(nth, blk_count());
	}

	/* Another command in the slot does not go on with the format. */
	put_format(t, 0, 0xd0);
	blk_fail(E2BIG);
	t_ring(t, 1);
	ATF_CHECK_EQ(0x30c00, code_of(t, 0, 0xd0));
	put_read_1(t, 0, 1, 7);
	t_ring(t, 1);
	ATF_REQUIRE_EQ(1, blk_npending());
	ATF_CHECK_EQ(1, blk_lun(0));
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, code_of(t, 0, 1));
	ATF_CHECK_EQ(0, blk_npending());

	/* The next format starts from the beginning. */
	put_format(t, 0, 0xd0);
	t_ring(t, 1);
	do_format(t, 0, 0, 0, 300);
	do_format(t, 0, 1, 0, 290);
	ATF_CHECK_EQ(0, code_of(t, 0, 0xd0));
}

/* A format in the queue of the LU that it formats */
ATF_TC_WITHOUT_HEAD(format_queue);
ATF_TC_BODY(format_queue, tc)
{
	struct t_disk disk = { .path = "/a.img", .size = 400 * UFS_BLOCK_SIZE,
	    .sectsz = 512 };
	struct tctx *t;
	int i;

	t_disk(&disk);
	t = new_ready("/a.img");
	put_format(t, 0, 0);
	put_read_1(t, 1, 0, 128);
	put_read_1(t, 2, 0, 300);
	t_ring(t, 0x7);
	/* Only the read that starts where the first request ends waits. */
	ATF_REQUIRE_EQ(2, blk_npending());
	check_zeros(0, 0, 0, 128);
	ATF_CHECK_EQ(300 * UFS_BLOCK_SIZE, blk_req(1)->br_offset);
	blk_done(1, 0, 0);
	ATF_CHECK_EQ(0, code_of(t, 2, 0));
	/* It does not wait for the rest of the format. */
	blk_done(0, 0, 0);
	ATF_REQUIRE_EQ(2, blk_npending());
	check_zeros(0, 0, 128, 128);
	ATF_CHECK_EQ(BLK_READ, blk_op(1));
	ATF_CHECK_EQ(128 * UFS_BLOCK_SIZE, blk_req(1)->br_offset);
	blk_done(1, 0, 0);
	ATF_CHECK_EQ(0, code_of(t, 1, 0));
	ATF_CHECK_EQ(0xff, write_attr(t, 0x0c, 4));
	do_format(t, 0, 0, 128, 400);
	ATF_CHECK_EQ(0, code_of(t, 0, 0));
	ATF_CHECK_EQ(0, write_attr(t, 0x0c, 4));

	/* It keeps one of the 8 places until it ends. */
	put_format(t, 0, 0);
	for (i = 1; i < 9; i++)
		put_read_1(t, i, 0, i * 20);
	t_ring(t, 0x1ff);
	ATF_REQUIRE_EQ(8, blk_npending());
	blk_done(0, 0, 0);
	ATF_REQUIRE_EQ(8, blk_npending());
	check_zeros(7, 0, 128, 128);
	check_unanswered(t, 8);
	blk_done(0, 0, 0);
	ATF_REQUIRE_EQ(8, blk_npending());
	ATF_CHECK_EQ(160 * UFS_BLOCK_SIZE, blk_req(7)->br_offset);
	blk_done(7, 0, 0);
	for (i = 2; i < 8; i++)
		blk_done(0, 0, 0);
	for (i = 1; i < 9; i++)
		ATF_CHECK_EQ(0, code_of(t, i, 0));
	do_format(t, 0, 0, 128, 400);
	ATF_CHECK_EQ(0, code_of(t, 0, 0));
}

ATF_TC_WITHOUT_HEAD(format_ordered);
ATF_TC_BODY(format_ordered, tc)
{
	struct t_disk disk = { .path = "/a.img", .size = 400 * UFS_BLOCK_SIZE,
	    .sectsz = 512 };
	struct tctx *t;

	t_disk(&disk);
	t = new_ready("/a.img");
	put_read_1(t, 0, 0, 100);
	put_format(t, 1, 0);
	put_ordered(t, 1);
	t_cdb(t, 2, 0, CDB(0x00), T_NONE, 0, 0);
	t_ring(t, 0x7);
	ATF_REQUIRE_EQ(1, blk_npending());
	ATF_CHECK_EQ(BLK_READ, blk_op(0));
	blk_done(0, 0, 0);
	check_unanswered(t, 2);
	do_format(t, 1, 0, 0, 400);
	ATF_CHECK_EQ(0, code_of(t, 1, 0));
	ATF_CHECK_EQ(0, code_of(t, 2, 0));
}

/* A format in the queue of the Device LU */
ATF_TC_WITHOUT_HEAD(format_device_queue);
ATF_TC_BODY(format_device_queue, tc)
{
	struct t_disk disk = { .path = "/a.img", .size = 400 * UFS_BLOCK_SIZE,
	    .sectsz = 512 };
	struct tctx *t;

	t_disk(&disk);
	t = new_ready("/a.img");
	put_format(t, 0, 0xd0);
	t_ring(t, 1);
	check_zeros(0, 0, 0, 128);
	ATF_CHECK_EQ(0xff, write_attr(t, 0x0c, 4));
	/* The format is not in the queue of LU 0, which holds nothing back. */
	put_read_1(t, 1, 0, 128);
	t_ring(t, 1u << 1);
	ATF_REQUIRE_EQ(2, blk_npending());
	ATF_CHECK_EQ(128 * UFS_BLOCK_SIZE, blk_req(1)->br_offset);
	blk_done(1, 0, 0);
	ATF_CHECK_EQ(0, code_of(t, 1, 0));
	/* Its blocks are not those of the Device LU. */
	put_read_1(t, 1, 0xd0, 128);
	t_ring(t, 1u << 1);
	ATF_CHECK_EQ(0x52000, code_of(t, 1, 0xd0));
	ATF_CHECK_EQ(0, test_unit_ready(t, 0xd0));
	do_format(t, 0, 0, 0, 400);
	ATF_CHECK_EQ(0, code_of(t, 0, 0xd0));
	ATF_CHECK_EQ(0, write_attr(t, 0x0c, 4));
}

/*
 * START STOP UNIT and the power modes, 7.4.  The sense codes are those of
 * 7.4.1.9 and 7.4.4.
 */

#define	PC(n)		((n) << 4)	/* POWER CONDITION */
#define	SSU_START	0x01
#define	SSU_LOEJ	0x02
#define	SSU_NO_FLUSH	0x04

#define	ACTIVE		0x11
#define	PRE_SLEEP	0x20
#define	SLEEP		0x22
#define	PRE_POWERDOWN	0x30
#define	POWERDOWN	0x33

#define	NOT_STARTED	0x20402u	/* INITIALIZING COMMAND REQUIRED */
#define	IN_PROGRESS	0x2041au	/* START STOP UNIT IN PROGRESS */
#define	WRONG_SEQUENCE	0x52c00u	/* COMMAND SEQUENCE ERROR */
#define	TRANSITION	0x0001fu	/* TO ANOTHER POWER CONDITION */

static void
put_ssu(struct tctx *t, int slot, uint8_t lun, uint8_t how)
{

	t_cdb(t, slot, lun, CDB(0x1b, 0, 0, 0, how), T_NONE, 0, 0);
}

/* Runs a START STOP UNIT whose flushes succeed. */
static uint32_t
ssu(struct tctx *t, uint8_t lun, uint8_t how)
{

	return (scsi_code(t, lun, CDB(0x1b, 0, 0, 0, how), T_NONE, 0));
}

static uint32_t
power_mode(struct tctx *t)
{

	return (read_attr(t, 0x02));
}

/* What REQUEST SENSE returns */
static uint32_t
pollable_sense(struct tctx *t, uint8_t lun)
{

	return (sense_code(scsi_in(t, lun, CDB(0x03, 0, 0, 0, 18), 18)));
}

static uint32_t
read_1(struct tctx *t, uint8_t lun)
{

	return (scsi_code(t, lun, CDB(0x28, 0, 0, 0, 0, 100, 0, 0, 1), T_IN,
	    UFS_BLOCK_SIZE));
}

/* Checks that the only request is the flush of an LU, and completes it. */
static void
flush_lu(int lun, int error)
{

	ATF_REQUIRE_EQ(1, blk_npending());
	ATF_CHECK_EQ(BLK_FLUSH, blk_op(0));
	ATF_CHECK_EQ(lun, blk_lun(0));
	blk_done(0, error, 0);
}

/* Task management is not in the row of these modes in table 7-4. */
static void
check_tm_fails(struct tctx *t)
{
	static const uint8_t funcs[] = { 0x01, 0x02, 0x04, 0x08, 0x80, 0x81 };
	static const uint8_t luns[] = { 0, 0xd0 };
	size_t i, j;

	for (i = 0; i < nitems(funcs); i++) {
		for (j = 0; j < nitems(luns); j++) {
			t_tm(t, 0, funcs[i], luns[j], 9);
			ATF_CHECK_EQ_MSG(0x05, tm_service(t, 0),
			    "function %02x", funcs[i]);
			/* Target Failure */
			ATF_CHECK_EQ(1, t_utmrd(t, 0)->response_upiu[6]);
		}
	}
}

/* Checks table 7-4 for a device with LU 0 and LU 1 in Sleep or PowerDown. */
static void
check_low_power(struct tctx *t, uint8_t mode)
{
	/* LU 5 is absent. */
	static const uint8_t luns[] = { 0, 1, 5, 0x81, 0xb0, 0xc4, 0xd0 };
	static const uint8_t opcodes[] = {
		0x00, 0x03, 0x04, 0x08, 0x0a, 0x12, 0x1b, 0x1d, 0x25, 0x28,
		0x2a, 0x2f, 0x34, 0x35, 0x3b, 0x42, 0x55, 0x5a, 0x88, 0x8a,
		0x9e, 0xa0, 0xff
	};
	size_t i, j;

	(void)blk_count();
	for (i = 0; i < nitems(luns); i++) {
		for (j = 0; j < nitems(opcodes); j++) {
			if (luns[i] == 0xd0 &&
			    (opcodes[j] == 0x03 || opcodes[j] == 0x1b))
				continue;
			ATF_CHECK_EQ_MSG(NOT_STARTED, scsi_code(t, luns[i],
			    CDB(opcodes[j]), T_NONE, 0),
			    "lun %02x, opcode %02x", luns[i], opcodes[j]);
		}
	}
	ATF_CHECK_EQ(NOT_STARTED, read_1(t, 0));
	ATF_CHECK_EQ(0, blk_count());
	ATF_CHECK_EQ(NOT_STARTED, pollable_sense(t, 0xd0));
	/* Reading it changes nothing. */
	ATF_CHECK_EQ(NOT_STARTED, pollable_sense(t, 0xd0));

	/* All queries are allowed. */
	ATF_CHECK_EQ(mode, power_mode(t));
	ATF_CHECK_EQ(0, write_attr(t, 0x03, 5));
	ATF_CHECK_EQ(5, read_attr(t, 0x03));
	ATF_CHECK_EQ(1, read_flag(t, 0x04));
	ATF_CHECK_EQ(16384, lu_blocks(t, 0));
	check_tm_fails(t);
	ATF_CHECK_EQ(mode, power_mode(t));
}

ATF_TC_WITHOUT_HEAD(ssu_sleep);
ATF_TC_BODY(ssu_sleep, tc)
{
	struct tctx *t;

	t = new_running("/a.img,lun.1.path=/b.img");
	/* A unit attention comes first, 11.3.10.3. */
	ATF_CHECK_EQ(0x62900, ssu(t, 0xd0, PC(2)));
	ATF_CHECK_EQ(ACTIVE, power_mode(t));
	ATF_CHECK_EQ(0, pollable_sense(t, 0xd0));

	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(2)));
	check_low_power(t, SLEEP);
	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(1)));
	ATF_CHECK_EQ(ACTIVE, power_mode(t));
	ATF_CHECK_EQ(0, pollable_sense(t, 0xd0));

	/* A refused command does not report the unit attention of its LU. */
	ATF_CHECK_EQ(0x62900, read_1(t, 0));
	ATF_CHECK_EQ(0, read_1(t, 0));
	ATF_CHECK_EQ(0x62900, read_1(t, 1));
	ATF_CHECK_EQ(0, read_1(t, 1));
	t_tm(t, 0, 0x80, 0, 9);
	ATF_CHECK_EQ(0, tm_service(t, 0));
}

ATF_TC_WITHOUT_HEAD(ssu_powerdown);
ATF_TC_BODY(ssu_powerdown, tc)
{
	struct tctx *t;

	t = new_ready("/a.img,lun.1.path=/b.img");
	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(3)));
	check_low_power(t, POWERDOWN);
	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(1)));
	ATF_CHECK_EQ(ACTIVE, power_mode(t));
	ATF_CHECK_EQ(0, read_1(t, 0));

	/* By way of Sleep, 7.4.1.8.6 */
	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(2)));
	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(3)));
	check_low_power(t, POWERDOWN);
	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(1)));
	ATF_CHECK_EQ(0, read_1(t, 1));
}

/* Table 7-5: only the mode and the POWER CONDITION field count. */
ATF_TC_WITHOUT_HEAD(ssu_cdb);
ATF_TC_BODY(ssu_cdb, tc)
{
	static const uint8_t modes[] = { ACTIVE, SLEEP, POWERDOWN };
	/* Bytes 1, 3 and 4: IMMED, POWER CONDITION MODIFIER, LOEJ, START */
	static const uint8_t others[][3] = {
		{ 0, 0, 0 }, { 0x01, 0, 0 }, { 0, 0x0f, 0 },
		{ 0, 0, SSU_NO_FLUSH }, { 0, 0, SSU_LOEJ }, { 0, 0, SSU_START },
		{ 0x01, 0, SSU_START | SSU_NO_FLUSH },
	};
	struct tctx *t;
	size_t i, j;
	uint8_t pc;
	bool valid;

	t = new_ready("/a.img");
	for (i = 0; i < nitems(modes); i++) {
		for (pc = 0; pc < 16; pc++) {
			valid = pc >= 1 && pc <= 3 &&
			    (modes[i] != POWERDOWN || pc != 2);
			for (j = 0; j < nitems(others); j++) {
				ufs_dev_set_power_mode(t_dev(), modes[i]);
				ATF_CHECK_EQ_MSG(valid ? 0 : 0x52400,
				    scsi_code(t, 0xd0, CDB(0x1b, others[j][0],
				    0, others[j][1], PC(pc) | others[j][2]),
				    T_NONE, 0), "mode %02x, POWER CONDITION "
				    "%x, case %zu", modes[i], pc, j);
				ATF_CHECK_EQ_MSG(valid ? pc * 0x11u : modes[i],
				    power_mode(t), "mode %02x, POWER CONDITION "
				    "%x, case %zu", modes[i], pc, j);
			}
		}
	}
}

/* Section 7.4.4: an LU has a power condition of its own. */
ATF_TC_WITHOUT_HEAD(ssu_lu);
ATF_TC_BODY(ssu_lu, tc)
{
	static const uint8_t medium[] = {
		0x00, 0x04, 0x08, 0x0a, 0x28, 0x2a, 0x2f, 0x34, 0x35, 0x42,
		0x88, 0x8a
	};
	struct tctx *t;
	size_t i;
	uint8_t pc;

	t = new_ready("/a.img,lun.1.path=/b.img,lun.2.path=/c.img,"
	    "lun.2.ro=true");
	(void)blk_count();
	ATF_CHECK_EQ(0, ssu(t, 0, 0));
	ATF_CHECK_EQ(1, blk_count());			/* a flush */
	ATF_CHECK_EQ(ACTIVE, power_mode(t));
	for (i = 0; i < nitems(medium); i++)
		ATF_CHECK_EQ_MSG(NOT_STARTED, scsi_code(t, 0, CDB(medium[i]),
		    T_NONE, 0), "opcode %02x", medium[i]);
	ATF_CHECK_EQ(NOT_STARTED, read_1(t, 0));
	ATF_CHECK_EQ(0, blk_count());
	ATF_CHECK_EQ(NOT_STARTED, pollable_sense(t, 0));
	/* These do not need the medium. */
	(void)scsi_in(t, 0, CDB(0x12, 0, 0, 0, 36), 36);
	(void)scsi_in(t, 0, CDB(0x25), 8);
	(void)scsi_in(t, 0, CDB(0x9e, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	    32), 32);
	(void)scsi_in(t, 0, CDB(0xa0, 0, 0, 0, 0, 0, 0, 0, 0, 255), 255);
	(void)mode_sense(t, 0);
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x1d, 0x04), T_NONE, 0));
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x3b, 0x02), T_NONE, 0));
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x55, 0x10), T_NONE, 0));

	/* Nothing else is stopped. */
	ATF_CHECK_EQ(0, read_1(t, 1));
	ATF_CHECK_EQ(0, pollable_sense(t, 1));
	ATF_CHECK_EQ(0, pollable_sense(t, 0xd0));
	ATF_CHECK_EQ(0, test_unit_ready(t, 0xd0));

	/* Other values of POWER CONDITION change nothing. */
	for (pc = 1; pc < 16; pc++) {
		(void)blk_count();
		ATF_CHECK_EQ(0, ssu(t, 0, PC(pc) | SSU_START));
		ATF_CHECK_EQ(NOT_STARTED, read_1(t, 0));
		ATF_CHECK_EQ(0, ssu(t, 1, PC(pc)));
		ATF_CHECK_EQ(0, blk_count());
		ATF_CHECK_EQ(0, read_1(t, 1));
		ATF_CHECK_EQ(ACTIVE, power_mode(t));
	}

	/* Nor does the power mode change the LU. */
	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(2)));
	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(1)));
	ATF_CHECK_EQ(NOT_STARTED, read_1(t, 0));
	ATF_CHECK_EQ(0, read_1(t, 1));

	(void)blk_count();
	ATF_CHECK_EQ(0, ssu(t, 0, SSU_START));
	ATF_CHECK_EQ(0, blk_count());
	ATF_CHECK_EQ(0, pollable_sense(t, 0));
	ATF_CHECK_EQ(0, read_1(t, 0));

	/* NO_FLUSH, and a disk that cannot be flushed */
	(void)blk_count();
	ATF_CHECK_EQ(0, ssu(t, 0, SSU_NO_FLUSH));
	ATF_CHECK_EQ(NOT_STARTED, read_1(t, 0));
	ATF_CHECK_EQ(0, ssu(t, 2, SSU_LOEJ));
	ATF_CHECK_EQ(NOT_STARTED, read_1(t, 2));
	ATF_CHECK_EQ(0, blk_count());

	/* A LOGICAL UNIT RESET starts the LU. */
	t_tm(t, 0, 0x08, 0, 0);
	ATF_CHECK_EQ(0, tm_service(t, 0));
	ATF_CHECK_EQ(0x62900, read_1(t, 0));
	ATF_CHECK_EQ(0, read_1(t, 0));
	ATF_CHECK_EQ(NOT_STARTED, read_1(t, 2));
}

/* An LU that is stopped while its queue is not empty */
ATF_TC_WITHOUT_HEAD(ssu_lu_queue);
ATF_TC_BODY(ssu_lu_queue, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	t_cdb(t, 0, 0, CDB(0x2a, 0, 0, 0, 0, 100, 0, 0, 1), T_OUT, T_DATA,
	    UFS_BLOCK_SIZE);
	put_read_1(t, 1, 0, 101);
	t_ring(t, 0x3);
	ATF_REQUIRE_EQ(1, blk_npending());
	put_ssu(t, 2, 0, 0);
	t_ring(t, 1u << 2);
	ATF_REQUIRE_EQ(2, blk_npending());
	ATF_CHECK_EQ(BLK_FLUSH, blk_op(1));
	blk_done(1, 0, 0);
	ATF_CHECK_EQ(0, code_of(t, 2, 0));
	/* The write was not covered by that flush. */
	ATF_CHECK_EQ(BLK_WRITE, blk_op(0));
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(NOT_STARTED, code_of(t, 1, 0));
	check_unanswered(t, 0);
	flush_lu(0, 0);
	ATF_CHECK_EQ(0, code_of(t, 0, 0));

	/* After a failed flush the LU stays stopped, and a retry flushes. */
	put_ssu(t, 2, 0, 0);
	t_ring(t, 1u << 2);
	flush_lu(0, EIO);
	ATF_CHECK_EQ(0x30c00, code_of(t, 2, 0));
	ATF_CHECK_EQ(NOT_STARTED, read_1(t, 0));
	put_ssu(t, 2, 0, 0);
	t_ring(t, 1u << 2);
	flush_lu(0, 0);
	ATF_CHECK_EQ(0, code_of(t, 2, 0));
	ATF_CHECK_EQ(0, ssu(t, 0, SSU_START));
	ATF_CHECK_EQ(0, read_1(t, 0));
}

/* All data is on the disks before the guest gets the response. */
ATF_TC_WITHOUT_HEAD(ssu_flush);
ATF_TC_BODY(ssu_flush, tc)
{
	static const struct {
		uint8_t	from;
		uint8_t	pc;
		uint8_t	during;
	} changes[] = {
		{ ACTIVE, 2, PRE_SLEEP },
		{ ACTIVE, 3, PRE_POWERDOWN },
		{ SLEEP, 3, PRE_POWERDOWN },
		/* An earlier NO_FLUSH may have left data. */
		{ SLEEP, 2, SLEEP },
		{ POWERDOWN, 3, POWERDOWN },
	};
	struct tctx *t;
	size_t i;
	int immed;

	t = new_ready("/a.img,lun.2.path=/b.img,lun.2.ro=true,"
	    "lun.5.path=/c.img");
	for (i = 0; i < nitems(changes); i++) {
		for (immed = 0; immed < 2; immed++) {
			ufs_dev_set_power_mode(t_dev(), changes[i].from);
			t_cdb(t, 0, 0xd0, CDB(0x1b, immed, 0, 0,
			    PC(changes[i].pc)), T_NONE, 0, 0);
			t_ring(t, 1);
			check_unanswered(t, 0);
			ATF_CHECK_EQ(changes[i].during, power_mode(t));
			flush_lu(0, 0);
			check_unanswered(t, 0);
			ATF_CHECK_EQ(changes[i].during, power_mode(t));
			flush_lu(5, 0);
			ATF_CHECK_EQ(0, code_of(t, 0, 0xd0));
			ATF_CHECK_EQ(changes[i].pc * 0x11u, power_mode(t));
			ATF_CHECK_EQ(0, blk_npending());
		}
		(void)blk_count();
		ufs_dev_set_power_mode(t_dev(), changes[i].from);
		ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(changes[i].pc) |
		    SSU_NO_FLUSH));
		ATF_CHECK_EQ(0, blk_count());
		ATF_CHECK_EQ(changes[i].pc * 0x11u, power_mode(t));
		/* The way back needs none. */
		ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(1)));
		ATF_CHECK_EQ(0, blk_count());
	}

	/* The callback can run before block_if returns to the model. */
	blk_sync(true);
	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(2)));
	ATF_CHECK_EQ(2, blk_count());
	ATF_CHECK_EQ(SLEEP, power_mode(t));
	blk_sync(false);

	/* Another command in the slot does not go on with the flushes. */
	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(1)));
	put_ssu(t, 0, 0xd0, PC(2));
	t_ring(t, 1);
	flush_lu(0, EIO);
	ATF_CHECK_EQ(0x30c00, code_of(t, 0, 0xd0));
	put_read_1(t, 0, 5, 7);
	t_ring(t, 1);
	ATF_REQUIRE_EQ(1, blk_npending());
	ATF_CHECK_EQ(BLK_READ, blk_op(0));
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, code_of(t, 0, 5));
	ATF_CHECK_EQ(0, blk_npending());
	ATF_CHECK_EQ(ACTIVE, power_mode(t));
}

/* The mode stays as it was, and no later disk is flushed. */
ATF_TC_WITHOUT_HEAD(ssu_flush_error);
ATF_TC_BODY(ssu_flush_error, tc)
{
	static const uint8_t from[] = { ACTIVE, SLEEP };
	struct tctx *t;
	size_t i;
	int nth, refuse;

	t = new_ready("/a.img,lun.1.path=/b.img");
	for (i = 0; i < nitems(from); i++) {
		for (nth = 0; nth < 2; nth++) {
			for (refuse = 0; refuse < 2; refuse++) {
				ufs_dev_set_power_mode(t_dev(), from[i]);
				put_ssu(t, 0, 0xd0, PC(3));
				if (refuse && nth == 0)
					blk_fail(E2BIG);
				t_ring(t, 1);
				if (nth == 1) {
					if (refuse)
						blk_fail(E2BIG);
					flush_lu(0, 0);
				}
				if (!refuse)
					flush_lu(nth, EIO);
				ATF_CHECK_EQ(0x30c00, code_of(t, 0, 0xd0));
				ATF_CHECK_EQ(0, blk_npending());
				ATF_CHECK_EQ(from[i], power_mode(t));
			}
		}
		/* A retry starts with the first disk again. */
		put_ssu(t, 0, 0xd0, PC(3));
		t_ring(t, 1);
		flush_lu(0, 0);
		flush_lu(1, 0);
		ATF_CHECK_EQ(0, code_of(t, 0, 0xd0));
		ATF_CHECK_EQ(POWERDOWN, power_mode(t));
	}
	ufs_dev_set_power_mode(t_dev(), ACTIVE);
	ATF_CHECK_EQ(0, read_1(t, 0));
}

/*
 * The device stays in Pre-Sleep until the commands that run have ended,
 * 7.4.1.5.  Those that start later are refused.
 */
ATF_TC_WITHOUT_HEAD(ssu_outstanding);
ATF_TC_BODY(ssu_outstanding, tc)
{
	struct tctx *t;
	uint8_t pc;

	t = new_ready("/a.img,lun.1.path=/b.img");
	/* A write of two requests runs on LU 1, and a read waits for it. */
	t_cdb(t, 0, 1, CDB(0x2a, 0, 0, 0, 0, 100, 0, 0, 200), T_OUT, T_DATA,
	    200 * UFS_BLOCK_SIZE);
	t_prdt(t, 0, 200, T_DATA, UFS_BLOCK_SIZE, UFS_BLOCK_SIZE);
	put_read_1(t, 1, 1, 100 + 128);
	t_ring(t, 0x3);
	ATF_REQUIRE_EQ(1, blk_npending());
	put_ssu(t, 2, 0xd0, PC(2));
	t_ring(t, 1u << 2);
	ATF_REQUIRE_EQ(1, blk_npending());
	ATF_CHECK_EQ(PRE_SLEEP, power_mode(t));
	/* It counts as a command that is not answered. */
	check_unanswered(t, 2);
	ATF_CHECK_EQ(0xff, write_attr(t, 0x0c, 4));

	ATF_CHECK_EQ(IN_PROGRESS, read_1(t, 0));
	ATF_CHECK_EQ(IN_PROGRESS, test_unit_ready(t, 1));
	ATF_CHECK_EQ(IN_PROGRESS, scsi_code(t, 0, CDB(0x03), T_NONE, 0));
	ATF_CHECK_EQ(IN_PROGRESS, scsi_code(t, 0, CDB(0x1b), T_NONE, 0));
	ATF_CHECK_EQ(IN_PROGRESS, scsi_code(t, 0x81, CDB(0xa0), T_NONE, 0));
	ATF_CHECK_EQ(IN_PROGRESS, scsi_code(t, 5, CDB(0x12), T_NONE, 0));
	ATF_CHECK_EQ(WRONG_SEQUENCE, test_unit_ready(t, 0xd0));
	ATF_CHECK_EQ(WRONG_SEQUENCE, scsi_code(t, 0xd0, CDB(0x04), T_NONE, 0));
	ATF_CHECK_EQ(TRANSITION, pollable_sense(t, 0xd0));
	for (pc = 0; pc < 16; pc++)
		ATF_CHECK_EQ(IN_PROGRESS, ssu(t, 0xd0, PC(pc)));
	ATF_CHECK_EQ(1, read_flag(t, 0x04));
	ATF_REQUIRE_EQ(1, blk_npending());

	/* Task management is allowed. */
	t_tm(t, 0, 0x80, 1, 0);
	ATF_CHECK_EQ(0x08, tm_service(t, 0));
	t_tm(t, 0, 0x01, 1, 0);
	ATF_CHECK_EQ(-1, tm_service(t, 0));

	/* The second half of the write */
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(IN_PROGRESS, code_of(t, 1, 1));
	ATF_REQUIRE_EQ(1, blk_npending());
	ATF_CHECK_EQ(BLK_WRITE, blk_op(0));
	ATF_CHECK_EQ(228 * UFS_BLOCK_SIZE, blk_req(0)->br_offset);
	check_unanswered(t, 0);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, code_of(t, 0, 1));
	ATF_CHECK_EQ(0, tm_service(t, 0));

	ATF_CHECK_EQ(PRE_SLEEP, power_mode(t));
	flush_lu(0, 0);
	ATF_CHECK_EQ(IN_PROGRESS, read_1(t, 1));
	flush_lu(1, 0);
	ATF_CHECK_EQ(0, code_of(t, 2, 0xd0));
	check_low_power(t, SLEEP);

	/* Commands on several LUs, and a change that needs no flush */
	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(1)));
	put_read_1(t, 0, 0, 100);
	put_read_1(t, 1, 1, 100);
	t_ring(t, 0x3);
	put_ssu(t, 2, 0xd0, PC(3) | SSU_NO_FLUSH);
	t_ring(t, 1u << 2);
	ATF_CHECK_EQ(PRE_POWERDOWN, power_mode(t));
	ATF_CHECK_EQ(IN_PROGRESS, ssu(t, 0xd0, PC(1)));
	/* An Ordered command starts when the change has ended. */
	t_cdb(t, 3, 0xd0, CDB(0x00), T_NONE, 0, 0);
	put_ordered(t, 3);
	t_ring(t, 1u << 3);
	blk_done(1, 0, 0);
	ATF_CHECK_EQ(0, code_of(t, 1, 1));
	check_unanswered(t, 2);
	check_unanswered(t, 3);
	/* The error of another command does not matter. */
	blk_done(0, EIO, UFS_BLOCK_SIZE);
	ATF_CHECK_EQ(0x31100, code_of(t, 0, 0));
	ATF_CHECK_EQ(0, code_of(t, 2, 0xd0));
	ATF_CHECK_EQ(NOT_STARTED, code_of(t, 3, 0xd0));
	ATF_CHECK_EQ(POWERDOWN, power_mode(t));
	ATF_CHECK_EQ(0, blk_npending());

	/* The unit attention of a reset during the change comes first. */
	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(1)));
	put_ssu(t, 2, 0xd0, PC(2));
	t_ring(t, 1u << 2);
	t_tm(t, 0, 0x08, 0xd0, 0);
	ATF_CHECK_EQ(-1, tm_service(t, 0));
	flush_lu(0, 0);
	flush_lu(1, 0);
	ATF_CHECK_EQ(0, code_of(t, 2, 0xd0));
	ATF_CHECK_EQ(0, tm_service(t, 0));
	ATF_CHECK_EQ(SLEEP, power_mode(t));
	ATF_CHECK_EQ(0x62900, pollable_sense(t, 0xd0));
	ATF_CHECK_EQ(NOT_STARTED, pollable_sense(t, 0xd0));
}

/* A format of the device writes to all disks from the queue of D0h. */
ATF_TC_WITHOUT_HEAD(ssu_format);
ATF_TC_BODY(ssu_format, tc)
{
	struct t_disk disk = { .path = "/a.img", .size = 200 * UFS_BLOCK_SIZE,
	    .sectsz = 512 };
	struct tctx *t;

	t_disk(&disk);
	t = new_ready("/a.img");
	put_format(t, 0, 0xd0);
	put_ssu(t, 1, 0xd0, PC(2));
	t_ring(t, 0x3);
	ATF_CHECK_EQ(PRE_SLEEP, power_mode(t));
	do_format(t, 0, 0, 0, 200);
	ATF_CHECK_EQ(0, code_of(t, 0, 0xd0));
	check_unanswered(t, 1);
	flush_lu(0, 0);
	ATF_CHECK_EQ(0, code_of(t, 1, 0xd0));
	ATF_CHECK_EQ(SLEEP, power_mode(t));

	/* One that waits for an Ordered change starts too late. */
	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(1)));
	put_ssu(t, 0, 0xd0, PC(2));
	put_ordered(t, 0);
	put_format(t, 1, 0xd0);
	t_ring(t, 0x3);
	check_unanswered(t, 1);
	flush_lu(0, 0);
	ATF_CHECK_EQ(0, code_of(t, 0, 0xd0));
	ATF_CHECK_EQ(NOT_STARTED, code_of(t, 1, 0xd0));
	ATF_CHECK_EQ(0, blk_npending());
}

ATF_TC_WITHOUT_HEAD(ssu_twice);
ATF_TC_BODY(ssu_twice, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	/* One after the other */
	put_ssu(t, 0, 0xd0, PC(3) | SSU_NO_FLUSH);
	put_ssu(t, 1, 0xd0, PC(1));
	put_ssu(t, 2, 0xd0, PC(2) | SSU_NO_FLUSH);
	t_ring(t, 0x7);
	ATF_CHECK_EQ(0, code_of(t, 0, 0xd0));
	ATF_CHECK_EQ(0, code_of(t, 1, 0xd0));
	ATF_CHECK_EQ(0, code_of(t, 2, 0xd0));
	ATF_CHECK_EQ(SLEEP, power_mode(t));
	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(1)));

	/* The second one is refused while the first one runs. */
	put_ssu(t, 0, 0xd0, PC(2));
	put_ssu(t, 1, 0xd0, PC(2));
	put_ssu(t, 2, 0xd0, PC(1));
	put_ordered(t, 2);
	t_ring(t, 0x7);
	ATF_CHECK_EQ(IN_PROGRESS, code_of(t, 1, 0xd0));
	/* An Ordered one waits for it. */
	check_unanswered(t, 2);
	flush_lu(0, 0);
	ATF_CHECK_EQ(0, code_of(t, 0, 0xd0));
	ATF_CHECK_EQ(0, code_of(t, 2, 0xd0));
	ATF_CHECK_EQ(ACTIVE, power_mode(t));

	/* A flush in Sleep does not undo a change that comes after it. */
	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(2)));
	put_ssu(t, 0, 0xd0, PC(2));
	put_ssu(t, 1, 0xd0, PC(1));
	t_ring(t, 0x3);
	ATF_CHECK_EQ(0, code_of(t, 1, 0xd0));
	ATF_CHECK_EQ(ACTIVE, power_mode(t));
	ATF_CHECK_EQ(0, test_unit_ready(t, 0));
	flush_lu(0, 0);
	ATF_CHECK_EQ(0, code_of(t, 0, 0xd0));
	ATF_CHECK_EQ(ACTIVE, power_mode(t));

	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(2)));
	put_ssu(t, 0, 0xd0, PC(2));
	put_ssu(t, 1, 0xd0, PC(3));
	t_ring(t, 0x3);
	ATF_REQUIRE_EQ(2, blk_npending());
	ATF_CHECK_EQ(PRE_POWERDOWN, power_mode(t));
	blk_done(0, EIO, 0);
	ATF_CHECK_EQ(0x30c00, code_of(t, 0, 0xd0));
	ATF_CHECK_EQ(PRE_POWERDOWN, power_mode(t));
	flush_lu(0, 0);
	ATF_CHECK_EQ(0, code_of(t, 1, 0xd0));
	ATF_CHECK_EQ(POWERDOWN, power_mode(t));
}

struct vcpu_ssu {
	struct tctx	*t;
	int		maps;	/* mappings of guest memory to skip */
	bool		sent;
};

static void *
ring_slot_1_and_return(void *arg)
{

	t_ring(arg, 1u << 1);
	return (NULL);
}

static void
ssu_on_map(void *arg)
{
	struct vcpu_ssu *vcpu = arg;

	if (vcpu->maps-- > 0) {
		t_on_map(ssu_on_map, vcpu);
		return;
	}
	vcpu->sent = true;
	run_on_other_vcpu(ring_slot_1_and_return, vcpu->t);
}

static void
ssu_on_done(void *arg)
{
	struct tctx *t = arg;

	/* The guest can see the response, but the command still counts. */
	ATF_CHECK_EQ(0, code_of(t, 0, 0));
	run_on_other_vcpu(ring_slot_1_and_return, t);
	check_unanswered(t, 1);
	ATF_CHECK_EQ(PRE_SLEEP, power_mode(t));
	ATF_CHECK_EQ(0, blk_npending());
}

/* Another vCPU puts the device to sleep while a write starts or ends. */
ATF_TC_WITHOUT_HEAD(ssu_race);
ATF_TC_BODY(ssu_race, tc)
{
	struct vcpu_ssu vcpu;
	struct tctx *t;
	int maps, nrefused, nwritten;

	t = new_ready("/a.img");
	nrefused = nwritten = 0;
	for (maps = 0;; maps++) {
		t_cdb(t, 0, 0, CDB(0x2a, 0, 0, 0, 0, 100, 0, 0, 1), T_OUT,
		    T_DATA, UFS_BLOCK_SIZE);
		put_ssu(t, 1, 0xd0, PC(2) | SSU_NO_FLUSH);
		vcpu = (struct vcpu_ssu){ .t = t, .maps = maps };
		t_on_map(ssu_on_map, &vcpu);
		t_ring(t, 1);
		t_on_map(NULL, NULL);
		if (!vcpu.sent)
			break;
		if (blk_npending() == 0) {
			/* The device slept before the write started. */
			ATF_CHECK_EQ(NOT_STARTED, code_of(t, 0, 0));
			nrefused++;
		} else {
			/* The change waits for the write. */
			check_unanswered(t, 1);
			ATF_CHECK_EQ(PRE_SLEEP, power_mode(t));
			blk_done(0, 0, 0);
			ATF_CHECK_EQ(0, code_of(t, 0, 0));
			nwritten++;
		}
		ATF_CHECK_EQ(0, code_of(t, 1, 0xd0));
		ATF_CHECK_EQ(SLEEP, power_mode(t));
		ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(1)));
	}
	ATF_CHECK(nrefused > 0);
	ATF_CHECK(nwritten > 0);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, code_of(t, 0, 0));

	put_ssu(t, 1, 0xd0, PC(2));
	put_read_1(t, 0, 0, 100);
	t_ring(t, 1);
	t_on_done(ssu_on_done, t);
	blk_done(0, 0, 0);
	flush_lu(0, 0);
	ATF_CHECK_EQ(0, code_of(t, 1, 0xd0));
	ATF_CHECK_EQ(SLEEP, power_mode(t));

	/* The same for a command that needs no block_if request */
	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(1)));
	t_cdb(t, 0, 0, CDB(0x00), T_NONE, 0, 0);
	put_ssu(t, 1, 0xd0, PC(2) | SSU_NO_FLUSH);
	t_on_done(ssu_on_done, t);
	t_ring(t, 1);
	ATF_CHECK_EQ(0, code_of(t, 1, 0xd0));
	ATF_CHECK_EQ(SLEEP, power_mode(t));
}

/* A command whose data buffer is bad has no response UPIU. */
ATF_TC_WITHOUT_HEAD(scsi_bad_buffer);
ATF_TC_BODY(scsi_bad_buffer, tc)
{
	static const struct {
		uint8_t	cdb[16];
		int	dir;
	} cmds[] = {
		{ { 0x12, 0, 0, 0, 36 }, T_IN },
		{ { 0x3b, 2, 0, 0, 0, 0, 0, 0, 36 }, T_OUT },
	};
	struct tctx *t;
	size_t i;

	t = new_ready("/a.img");
	for (i = 0; i < nitems(cmds); i++) {
		/* An address with bit 0 set */
		t_cdb(t, 5, 0, cmds[i].cdb, cmds[i].dir, T_DATA + 1, 36);
		t_ring(t, 1u << 5);
		check_completed(t, 5, 0x02);
		/* The PRDT ends too early. */
		t_cdb(t, 5, 0, cmds[i].cdb, cmds[i].dir, T_DATA, 36);
		t_prdt(t, 5, 1, T_DATA, 32, 0);
		t_ring(t, 1u << 5);
		check_completed(t, 5, 0x03);
		/* No guest memory */
		t_cdb(t, 5, 0, cmds[i].cdb, cmds[i].dir, T_MEM_SIZE, 36);
		t_ring(t, 1u << 5);
		ATF_CHECK((t_rd(t, 0x20) & (1u << 17)) != 0);
		check_unanswered(t, 5);
		t_wr(t, 0x34, 0);
		t_up(t);
		ATF_CHECK_EQ(0x62900, test_unit_ready(t, 0));
	}
	ATF_CHECK_EQ(0, test_unit_ready(t, 0));
}

/* A guest that writes the exact length of the buffer into the PRDT entry */
ATF_TC_WITHOUT_HEAD(inquiry_low_bits);
ATF_TC_BODY(inquiry_low_bits, tc)
{
	static const uint8_t cdbs[][16] = {
		{ 0x12, 1, 0x00, 0, 255 },
		{ 0x12, 0, 0, 0, 255 },
	};
	static const uint8_t lens[] = { 5, 6, 7, 33, 34, 35, 253, 254, 255 };
	uint8_t want[256];
	struct tctx *t;
	uint8_t *buf;
	size_t c, i, n, size;

	t = new_ready("/a.img");
	for (c = 0; c < nitems(cdbs); c++) {
		memcpy(want, scsi_in(t, 0, cdbs[c], sizeof(want)),
		    sizeof(want));
		for (i = 0; i < 2 * nitems(lens); i++) {
			n = lens[i / 2];
			/* The second time guest memory ends after it. */
			size = i % 2 == 0 ? sizeof(want) : roundup2(n, 4);
			buf = memset(t_mem(t, T_MEM_SIZE - size), T_FILL, size);
			t_cdb(t, 5, 0, cdbs[c], T_IN, T_MEM_SIZE - size, n);
			prdt_of(t, 5)->data_byte_count = n - 1;
			t_ring(t, 1u << 5);
			check_completed(t, 5, 0);
			ATF_CHECK_EQ_MSG(0, memcmp(want, buf, n),
			    "cdb %zu, %zu bytes", c, n);
			for (; n < size; n++)
				ATF_CHECK_EQ(T_FILL, buf[n]);
		}
	}
}

/* 10.7.10.1: a response without a data segment */
ATF_TC_WITHOUT_HEAD(command_set_type);
ATF_TC_BODY(command_set_type, tc)
{
	const struct ufshci_cmd_response_upiu *resp;
	struct ufshci_upiu_header *req;
	struct tctx *t;

	t = new_ready("/a.img");
	t_cdb(t, 5, 0, CDB(0x12, 0, 0, 0, 36), T_IN, T_DATA, 36);
	req = t_mem(t, (uint64_t)t_utrd(t, 5)->
	    utp_command_descriptor_base_address);
	req->cmd_set_type = 1;
	req->iid = 3;
	memset(t_mem(t, T_DATA), T_FILL, 36);
	t_ring(t, 1u << 5);
	check_completed(t, 5, 0);
	resp = (const void *)t_resp(t, 5);
	ATF_CHECK_EQ(0x21, resp->header.trans_type);
	ATF_CHECK_EQ(1, resp->header.cmd_set_type);
	ATF_CHECK_EQ(3, resp->header.iid);
	ATF_CHECK_EQ(0x01, resp->header.response);	/* Target Failure */
	ATF_CHECK_EQ(0, resp->header.data_segment_length);
	ATF_CHECK_EQ(T_FILL, *(uint8_t *)t_mem(t, T_DATA));
}

/*
 * Tables 14-4 and 14-10 to 14-13 for two LUs.  The size of LU 3 is not a
 * multiple of 4 MB, and its backend cannot delete.
 */
ATF_TC_WITHOUT_HEAD(desc_two_lus);
ATF_TC_BODY(desc_two_lus, tc)
{
	struct t_disk a = { .path = "/a.img", .size = 64ll * 1024 * 1024,
	    .sectsz = 512, .candelete = true };
	struct t_disk b = { .path = "/b.img",
	    .size = 8ll * 1024 * 1024 + 4096 * 10 + 512, .sectsz = 4096 };
	const struct {
		uint8_t		lun;
		uint64_t	blocks;
		uint8_t		provisioning;
	} lus[] = {
		{ 0, 64ll * 1024 * 1024 / 4096, 0x02 },
		{ 3, 8ll * 1024 * 1024 / 4096 + 10, 0x00 },
	};
	const uint8_t *desc, *unit;
	struct tctx *t;
	uint64_t capacity, units, unit_size;
	size_t i;
	int lun;

	t_disk(&a);
	t_disk(&b);
	t = new_running("/a.img,lun.3.path=/b.img");

	desc = read_desc(t, UFSHCI_DESC_TYPE_DEVICE, 0);
	ATF_REQUIRE(desc != NULL);
	ATF_CHECK_EQ(2, desc[DEV_OFF(bNumberLU)]);
	ATF_CHECK_EQ(4, desc[DEV_OFF(bNumberWLU)]);

	for (lun = 0; lun < 8; lun++) {
		desc = read_desc(t, UFSHCI_DESC_TYPE_UNIT, lun);
		ATF_REQUIRE(desc != NULL);
		ATF_CHECK_EQ(lun == 0 || lun == 3, desc[UNIT_OFF(bLUEnable)]);
	}
	for (i = 0; i < nitems(lus); i++) {
		desc = read_desc(t, UFSHCI_DESC_TYPE_UNIT, lus[i].lun);
		ATF_REQUIRE(desc != NULL);
		ATF_CHECK_EQ(12, desc[UNIT_OFF(bLogicalBlockSize)]);
		ATF_CHECK_EQ(lus[i].blocks,
		    be64dec(&desc[UNIT_OFF(qLogicalBlockCount)]));
		/* 13.4.12: they are equal until the capacity is changed. */
		ATF_CHECK_EQ(lus[i].blocks,
		    be64dec(&desc[UNIT_OFF(qPhyMemResourceCount)]));
		/* In logical blocks, each block can be erased on its own. */
		ATF_CHECK_EQ(1, be32dec(&desc[UNIT_OFF(dEraseBlockSize)]));
		ATF_CHECK_EQ(lus[i].provisioning,
		    desc[UNIT_OFF(bProvisioningType)]);
		/* 13.2.3: the last LBA of READ CAPACITY is one less. */
		(void)test_unit_ready(t, lus[i].lun);
		ATF_CHECK_EQ(lus[i].blocks - 1,
		    be32dec(scsi_in(t, lus[i].lun, CDB(0x25), 8)));
	}

	desc = read_desc(t, UFSHCI_DESC_TYPE_GEOMETRY, 0);
	ATF_REQUIRE(desc != NULL);
	unit_size = 512ull * be32dec(&desc[GEO_OFF(dSegmentSize)]) *
	    desc[GEO_OFF(bAllocationUnitSize)];
	ATF_CHECK_EQ(4 * 1024 * 1024, unit_size);
	capacity = 512 * be64dec(&desc[GEO_OFF(qTotalRawDeviceCapacity)]);

	/* dNumAllocUnits of 13.2.3 rounds up.  All LUs fit in the capacity. */
	desc = read_desc(t, UFSHCI_DESC_TYPE_CONFIGURATION, 0);
	ATF_REQUIRE(desc != NULL);
	units = 0;
	for (i = 0; i < nitems(lus); i++) {
		unit = &desc[0x16 + lus[i].lun * 0x1a];
		ATF_CHECK_EQ(1, unit[0]);		/* bLUEnable */
		ATF_CHECK_EQ(howmany(lus[i].blocks * 4096, unit_size),
		    be32dec(&unit[4]));
		ATF_CHECK_EQ(12, unit[9]);		/* bLogicalBlockSize */
		ATF_CHECK_EQ(lus[i].provisioning, unit[10]);
		units += be32dec(&unit[4]);
	}
	ATF_CHECK_EQ(16 + 3, units);
	ATF_CHECK_EQ(units * unit_size, capacity);
}

/*
 * Reads, writes and the queues of the LUs.  Every slot has its own buffer of
 * 16 blocks.
 */

#define	BLOCK		UFS_BLOCK_SIZE
#define	DATA(slot)	(T_DATA + (slot) * 16 * BLOCK)
#define	CDB10(op, flags, lba, blocks)					\
	CDB(op, flags, (uint8_t)((lba) >> 24), (uint8_t)((lba) >> 16),	\
	    (uint8_t)((lba) >> 8), (uint8_t)(lba), 0,			\
	    (uint8_t)((blocks) >> 8), (uint8_t)(blocks))
#define	WCE		0x04	/* of the caching page */
#define	RCD		0x01	/* of the caching page */
#define	SWP		0x08	/* of the control page */
#define	FUA		0x08	/* of a CDB */

enum { SIMPLE, ORDERED, HEAD };	/* table 10-7 */

/* Puts a command into slot without starting it. */
static void
put10(struct tctx *t, int slot, uint8_t lun, uint8_t op, uint32_t lba,
    uint16_t blocks)
{
	int dir;

	dir = op == 0x28 ? T_IN : op == 0x2a ? T_OUT : T_NONE;
	t_cdb(t, slot, lun, CDB10(op, 0, lba, blocks), dir, DATA(slot),
	    dir == T_NONE ? 0 : blocks * BLOCK);
}

static void
put_read(struct tctx *t, int slot, uint32_t lba, uint16_t blocks)
{

	put10(t, slot, 0, 0x28, lba, blocks);
}

static void
put_write(struct tctx *t, int slot, uint32_t lba, uint16_t blocks)
{

	put10(t, slot, 0, 0x2a, lba, blocks);
}

/* A command that needs no block_if request */
static void
put_test_unit_ready(struct tctx *t, int slot)
{

	t_cdb(t, slot, 0, CDB(0x00), T_NONE, 0, 0);
}

/* Rings slots, and clears the last response of those that did not run. */
static void
ring(struct tctx *t, uint32_t slots)
{
	uint32_t idle;
	int i;

	idle = slots & ~t_rd(t, 0x58);
	for (i = 0; i < 32; i++) {
		if ((idle & (1u << i)) == 0)
			continue;
		t_utrd(t, i)->overall_command_status = 0x0f;
		memset(t_resp(t, i), 0,
		    sizeof(struct ufshci_cmd_response_upiu));
	}
	t_ring(t, slots);
}

static void
set_attr(struct tctx *t, int slot, int attr)
{
	struct ufshci_upiu_header *req;

	req = t_mem(t, (uint64_t)t_utrd(t, slot)->
	    utp_command_descriptor_base_address);
	req->task_attribute = attr;
}

/* Checks that a command has ended.  Returns its sense code, 0 for GOOD. */
static uint32_t
ended(struct tctx *t, int slot)
{

	return (sense_code(scsi_response(t, slot, 0)->sense_data));
}

static void
check_residual_of(struct tctx *t, int slot, uint8_t flags, uint32_t count)
{
	const struct ufshci_cmd_response_upiu *resp;

	resp = (const void *)t_resp(t, slot);
	ATF_CHECK_EQ(flags, resp->header.flags);
	ATF_CHECK_EQ(count, be32toh(resp->residual_transfer_count));
}

/* Checks request i of block_if.  A flush has neither an LBA nor a length. */
static void
check_blk(int i, enum blk_op op, uint64_t lba, size_t blocks)
{

	ATF_REQUIRE_MSG(i < blk_npending(), "no request %d", i);
	ATF_CHECK_EQ_MSG(op, blk_op(i), "request %d: op %d", i, blk_op(i));
	ATF_CHECK_EQ_MSG((off_t)(lba * BLOCK), blk_req(i)->br_offset,
	    "request %d: offset %jd", i, (intmax_t)blk_req(i)->br_offset);
	ATF_CHECK_EQ_MSG((ssize_t)(blocks * BLOCK), blk_req(i)->br_resid,
	    "request %d: length %zd", i, blk_req(i)->br_resid);
}

/* Checks that request i is the only one and completes it. */
static void
do_blk(enum blk_op op, uint64_t lba, size_t blocks)
{

	ATF_CHECK_EQ(1, blk_npending());
	check_blk(0, op, lba, blocks);
	blk_done(0, 0, 0);
}

static void
do_flush(void)
{

	do_blk(BLK_FLUSH, 0, 0);
}

/* Moves the data of request i between its buffers and data, as a disk does. */
static void
disk_copy(int i, uint8_t *data)
{
	const struct blockif_req *breq = blk_req(i);
	int n;

	for (n = 0; n < breq->br_iovcnt; n++) {
		if (blk_op(i) == BLK_READ)
			memcpy(breq->br_iov[n].iov_base, data,
			    breq->br_iov[n].iov_len);
		else
			memcpy(data, breq->br_iov[n].iov_base,
			    breq->br_iov[n].iov_len);
		data += breq->br_iov[n].iov_len;
	}
}

static void
fill_pattern(uint8_t *buf, size_t len, uint32_t seed)
{
	size_t i;

	for (i = 0; i < len; i++)
		buf[i] = (i + seed) * 167 >> 3;
}

/* Changes WCE and SWP of LU 0. */
static uint32_t
set_mode(struct tctx *t, uint8_t wce, uint8_t swp)
{
	uint8_t list[MODE_LEN];

	memcpy(list, mode_sense(t, 0), sizeof(list));
	list[MODE_CACHE + 2] = wce;
	list[MODE_CONTROL + 4] = swp;
	return (scsi_out(t, 0, CDB(0x55, 0x10, 0, 0, 0, 0, 0, 0, MODE_LEN),
	    list, MODE_LEN));
}

ATF_TC_WITHOUT_HEAD(read_basic);
ATF_TC_BODY(read_basic, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	put_read(t, 0, 100, 1);
	ring(t, 1);
	ATF_REQUIRE_EQ(1, blk_npending());
	check_blk(0, BLK_READ, 100, 1);
	ATF_CHECK_EQ(409600, blk_req(0)->br_offset);
	/* The data goes straight into the guest's buffer. */
	ATF_CHECK_EQ(1, blk_req(0)->br_iovcnt);
	ATF_CHECK_EQ(t_mem(t, DATA(0)), blk_req(0)->br_iov[0].iov_base);
	ATF_CHECK_EQ(1u << 0, t_rd(t, 0x58));
	check_unanswered(t, 0);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(0, ended(t, 0));
	check_residual_of(t, 0, 0, 0);
	ATF_CHECK_EQ(0, blk_npending());
}

/* The CDBs of 11.3.5 to 11.3.7 and 11.3.14 to 11.3.16 */
ATF_TC_WITHOUT_HEAD(rw_cdbs);
ATF_TC_BODY(rw_cdbs, tc)
{
	static const struct {
		uint8_t		cdb[16];
		enum blk_op	op;
		uint64_t	lba;
		uint32_t	blocks;
	} cmds[] = {
		/* The upper 3 bits of the LBA in a 6-byte CDB are reserved. */
		{ { 0x08, 0xe0, 0x12, 0x34, 5 }, BLK_READ, 0x1234, 5 },
		{ { 0x08, 0x01, 0x00, 0x00, 1 }, BLK_READ, 0x10000, 1 },
		{ { 0x0a, 0x1f, 0xff, 0xff, 1 }, BLK_WRITE, 0x1fffff, 1 },
		{ { 0x0a, 0, 0, 2, 0 }, BLK_WRITE, 2, 256 },
		{ { 0x08, 0, 0, 2, 0 }, BLK_READ, 2, 256 },
		{ { 0x28, 0, 0x01, 0x02, 0x03, 0x04, 0, 0x01, 0x02 }, BLK_READ,
		    0x01020304, 0x102 },
		{ { 0x2a, 0, 0x01, 0x02, 0x03, 0x04, 0, 0x01, 0x02 }, BLK_WRITE,
		    0x01020304, 0x102 },
		{ { 0x88, 0, 0, 0, 0, 1, 2, 3, 4, 5, 0, 0, 1, 2 }, BLK_READ,
		    0x102030405, 0x102 },
		{ { 0x8a, 0, 0, 0, 0, 1, 2, 3, 4, 5, 0, 0, 1, 2 }, BLK_WRITE,
		    0x102030405, 0x102 },
		/* DPO, RDPROTECT, and the context IDs of GROUP NUMBER */
		{ { 0x28, 0xf0, 0, 0, 0, 9, 0x0f, 0, 1 }, BLK_READ, 9, 1 },
		{ { 0x2a, 0xf0, 0, 0, 0, 9, 0x10, 0, 1 }, BLK_WRITE, 9, 1 },
	};
	static const uint8_t bad[][16] = {
		/* A reserved GROUP NUMBER, 11.3.6.1 and 11.3.15.1 */
		{ 0x28, 0, 0, 0, 0, 0, 0x10, 0, 1 },
		{ 0x28, 0, 0, 0, 0, 0, 0x1f, 0, 1 },
		{ 0x2a, 0, 0, 0, 0, 0, 0x11, 0, 1 },
		{ 0x88, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0x10 },
		{ 0x8a, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0x1f },
		/* 4 GiB, more than EDTL can say */
		{ 0x88, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10, 0, 0 },
		{ 0x8a, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1 },
	};
	struct t_disk a = { .path = "/a.img", .size = 1ll << 46,
	    .sectsz = 4096 };
	struct tctx *t;
	size_t i;
	int dir;

	t_disk(&a);
	t = new_ready("/a.img");
	for (i = 0; i < nitems(cmds); i++) {
		dir = cmds[i].op == BLK_READ ? T_IN : T_OUT;
		t_cdb(t, 0, 0, cmds[i].cdb, dir, T_DATA, cmds[i].blocks *
		    BLOCK);
		/* A PRDT entry has at most 256 KiB. */
		t_prdt(t, 0, cmds[i].blocks, T_DATA, BLOCK, BLOCK);
		ring(t, 1);
		ATF_REQUIRE_EQ_MSG(1, blk_npending(), "command %zu", i);
		check_blk(0, cmds[i].op, cmds[i].lba, MIN(cmds[i].blocks,
		    128));
		while (blk_npending() > 0)
			blk_done(0, 0, 0);
		ATF_CHECK_EQ_MSG(0, ended(t, 0), "command %zu", i);
	}
	(void)blk_count();
	for (i = 0; i < nitems(bad); i++)
		ATF_CHECK_EQ_MSG(0x52400, scsi_code(t, 0, bad[i], bad[i][0] ==
		    0x28 || bad[i][0] == 0x88 ? T_IN : T_OUT, BLOCK),
		    "command %zu", i);
	ATF_CHECK_EQ(0, blk_count());
}

/* UFS_LU_INFLIGHT requests at a time for each LU */
ATF_TC_WITHOUT_HEAD(inflight_limit);
ATF_TC_BODY(inflight_limit, tc)
{
	struct tctx *t;
	int i;

	t = new_ready("/a.img,lun.3.path=/b.img");
	for (i = 0; i < 10; i++)
		put_read(t, i, i * 100, 1);
	ring(t, 0x3ff);
	ATF_CHECK_EQ(8, blk_npending());
	for (i = 0; i < 8; i++)
		check_blk(i, BLK_READ, i * 100, 1);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(8, blk_npending());
	check_blk(7, BLK_READ, 800, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	check_unanswered(t, 8);
	check_unanswered(t, 9);

	/* Another LU has its own queue. */
	for (i = 10; i < 20; i++)
		put10(t, i, 3, 0x28, i * 100, 1);
	ring(t, 0xffc00);
	ATF_CHECK_EQ(16, blk_npending());
	for (i = 0; i < 16; i++)
		ATF_CHECK_EQ(i < 8 ? 0 : 3, blk_lun(i));

	/* A request that ends starts one of its own LU. */
	blk_done(8, 0, 0);
	ATF_CHECK_EQ(3, blk_lun(15));
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, blk_lun(15));
	check_blk(15, BLK_READ, 900, 1);
	ATF_CHECK_EQ(16, blk_npending());
	while (blk_npending() > 0)
		blk_done(blk_npending() - 1, 0, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	for (i = 1; i < 20; i++)
		ATF_CHECK_EQ(0, sense_code(scsi_response(t, i, i < 10 ? 0 :
		    3)->sense_data));
}

/*
 * block_if delays a request that starts where another one ends, so such a
 * command waits in the queue of the LU.
 */
ATF_TC_WITHOUT_HEAD(contiguous_held);
ATF_TC_BODY(contiguous_held, tc)
{
	struct tctx *t;
	int i;

	t = new_ready("/a.img");
	put_read(t, 0, 100, 1);
	put_read(t, 1, 101, 1);
	put_write(t, 2, 102, 1);
	put_read(t, 3, 99, 1);			/* ends where slot 0 starts */
	put_read(t, 4, 0, 1);
	ring(t, 0x03);
	ATF_CHECK_EQ(1, blk_npending());
	/* A command that does not follow a running one passes. */
	ring(t, 0x1c);
	ATF_CHECK_EQ(4, blk_npending());
	check_blk(1, BLK_WRITE, 102, 1);
	check_blk(2, BLK_READ, 99, 1);
	check_blk(3, BLK_READ, 0, 1);
	check_unanswered(t, 1);

	/* The end of another command does not start it, this one does. */
	blk_done(3, 0, 0);
	ATF_CHECK_EQ(3, blk_npending());
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(3, blk_npending());
	check_blk(2, BLK_READ, 101, 1);
	while (blk_npending() > 0)
		blk_done(0, 0, 0);
	for (i = 0; i < 5; i++)
		ATF_CHECK_EQ(0, ended(t, i));

	/* In a sequential read, every second command waits. */
	for (i = 0; i < 8; i++)
		put_read(t, i, 200 + i * 2, 2);
	ring(t, 0xff);
	ATF_CHECK_EQ(4, blk_npending());
	for (i = 0; i < 4; i++)
		check_blk(i, BLK_READ, 200 + i * 4, 2);
	for (i = 0; i < 4; i++) {
		blk_done(0, 0, 0);
		ATF_CHECK_EQ(4, blk_npending());
		check_blk(3, BLK_READ, 202 + i * 4, 2);
	}
	while (blk_npending() > 0)
		blk_done(0, 0, 0);
	for (i = 0; i < 8; i++)
		ATF_CHECK_EQ(0, ended(t, i));
}

/* A stream of reads that end where a command starts does not stop it. */
ATF_TC_WITHOUT_HEAD(contiguous_stream);
ATF_TC_BODY(contiguous_stream, tc)
{
	struct tctx *t;
	int i, rounds;
	bool started;

	t = new_ready("/a.img");
	for (i = 0; i < 4; i++)
		put_read(t, i, 99, 1);
	put_read(t, 4, 100, 1);
	put_read(t, 5, 100, 1);
	ring(t, 0x1f);
	ATF_REQUIRE_EQ(4, blk_npending());

	/* Whenever a read of block 99 ends, the guest sends it again. */
	started = false;
	for (rounds = 0; !started && rounds < 100; rounds++) {
		blk_done(0, 0, 0);
		ring(t, 1u << (rounds % 4));
		for (i = 0; i < blk_npending(); i++)
			if (blk_req(i)->br_offset == 100 * BLOCK)
				started = true;
	}
	ATF_CHECK_EQ_MSG(1, rounds, "%d rounds", rounds);
	ATF_REQUIRE(started);

	/* A new read of block 100 waits for the next one that ends. */
	ATF_CHECK_EQ(5, blk_npending());
	ring(t, 1u << 5);
	ATF_CHECK_EQ(5, blk_npending());
	blk_done(0, 0, 0);
	ATF_REQUIRE_EQ(5, blk_npending());
	check_blk(4, BLK_READ, 100, 1);
	while (blk_npending() > 0)
		blk_done(0, 0, 0);
	for (i = 0; i < 6; i++)
		ATF_CHECK_EQ(0, ended(t, i));

	/* The slot is held again when it is used again. */
	ring(t, 0x11);
	ATF_CHECK_EQ(1, blk_npending());
}

/* 300 PRDT entries of 4 KiB need three requests, which run one by one. */
ATF_TC_WITHOUT_HEAD(split_command);
ATF_TC_BODY(split_command, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	put_read(t, 0, 1000, 300);
	t_prdt(t, 0, 300, T_DATA, BLOCK, BLOCK);
	/* Slot 1 starts where the first request ends, slot 2 the second. */
	put_read(t, 1, 1128, 1);
	put_read(t, 2, 1256, 1);
	put_read(t, 3, 1300, 1);
	ring(t, 0x0f);
	ATF_CHECK_EQ(3, blk_npending());
	check_blk(0, BLK_READ, 1000, 128);
	ATF_CHECK_EQ(128, blk_req(0)->br_iovcnt);
	check_blk(1, BLK_READ, 1256, 1);
	check_blk(2, BLK_READ, 1300, 1);
	blk_done(0, 0, 0);
	check_unanswered(t, 0);
	ATF_CHECK_EQ(4, blk_npending());
	check_blk(2, BLK_READ, 1128, 128);
	check_blk(3, BLK_READ, 1128, 1);
	blk_done(2, 0, 0);
	check_unanswered(t, 0);
	ATF_CHECK_EQ(4, blk_npending());
	check_blk(3, BLK_READ, 1256, 44);
	ATF_CHECK_EQ(t_mem(t, T_DATA + 256 * BLOCK),
	    blk_req(3)->br_iov[0].iov_base);
	blk_done(3, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 0));
	check_residual_of(t, 0, 0, 0);
	ATF_CHECK_EQ(3, blk_npending());
	while (blk_npending() > 0)
		blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 1));
	ATF_CHECK_EQ(0, ended(t, 2));
	ATF_CHECK_EQ(0, ended(t, 3));
}

/*
 * The data of commands whose PRDT needs the bounce buffer twice: 400 entries of
 * 28 bytes, then larger ones that do not end with a block.
 */
ATF_TC_WITHOUT_HEAD(rw_data);
ATF_TC_BODY(rw_data, tc)
{
	static uint8_t disk[8 * BLOCK], data[8 * BLOCK];
	struct ufshci_prdt_entry *prdt;
	struct tctx *t;
	uint64_t gpa;
	size_t len, off;
	int i, n, op;

	t = new_ready("/a.img");
	for (op = 0x28; op <= 0x2a; op += 2) {
		put10(t, 0, 0, op, 40, 8);
		prdt = prdt_of(t, 0);
		gpa = T_DATA + 4;
		for (i = 0, off = 0; off < sizeof(data); i++) {
			len = MIN(i < 400 ? 28 : 5000, sizeof(data) - off);
			memset(&prdt[i], 0, sizeof(prdt[i]));
			prdt[i].data_base_address = gpa;
			prdt[i].data_byte_count = len - 1;
			off += len;
			gpa += len + 8;
		}
		t_utrd(t, 0)->prdt_length = n = i;
		memset(t_mem(t, T_DATA), T_FILL, 0x100000);
		fill_pattern(op == 0x28 ? disk : data, sizeof(data), op);
		memset(op == 0x28 ? data : disk, 0, sizeof(data));
		if (op == 0x2a) {
			for (i = 0, off = 0; i < n; i++) {
				memcpy(t_mem(t, prdt[i].data_base_address),
				    &data[off], prdt[i].data_byte_count + 1);
				off += prdt[i].data_byte_count + 1;
			}
		}

		(void)blk_count();
		ring(t, 1);
		for (off = 0; blk_npending() > 0; off += len) {
			ATF_REQUIRE_EQ(1, blk_npending());
			ATF_REQUIRE_EQ(op == 0x28 ? BLK_READ : BLK_WRITE,
			    blk_op(0));
			ATF_REQUIRE_EQ((off_t)(40 * BLOCK + off),
			    blk_req(0)->br_offset);
			len = blk_req(0)->br_resid;
			ATF_REQUIRE(len <= sizeof(disk) - off);
			/* 128 entries have less than a block. */
			if (off == 0)
				ATF_CHECK_EQ(BLOCK, len);
			disk_copy(0, &disk[off]);
			blk_done(0, 0, 0);
		}
		ATF_CHECK_EQ(sizeof(disk), off);
		ATF_CHECK_EQ(3, blk_count());
		ATF_CHECK_EQ(0, ended(t, 0));
		check_residual_of(t, 0, 0, 0);
		if (op == 0x28) {
			for (i = 0, off = 0; i < n; i++) {
				len = prdt[i].data_byte_count + 1;
				memcpy(&data[off], t_mem(t,
				    prdt[i].data_base_address), len);
				off += len;
				/* The gap to the next entry is not touched. */
				ATF_REQUIRE_EQ(T_FILL, *(uint8_t *)t_mem(t,
				    prdt[i].data_base_address + len));
			}
		}
		ATF_CHECK_EQ(0, memcmp(disk, data, sizeof(disk)));
	}
}

/* EDTL and the length in the CDB differ, 10.7.2.1. */
ATF_TC_WITHOUT_HEAD(rw_residual);
ATF_TC_BODY(rw_residual, tc)
{
	static uint8_t disk[2 * BLOCK];
	const uint8_t *buf;
	struct tctx *t;
	int i;

	t = new_ready("/a.img");
	buf = t_mem(t, DATA(0));
	memset(disk, 0x11, sizeof(disk));

	/* EDTL is larger. */
	for (i = 0; i < 2; i++) {
		put10(t, 0, 0, i == 0 ? 0x28 : 0x2a, 7, 1);
		t_cdb(t, 0, 0, CDB10(i == 0 ? 0x28 : 0x2a, 0, 7, 1), i == 0 ?
		    T_IN : T_OUT, DATA(0), 3 * BLOCK);
		ring(t, 1);
		do_blk(i == 0 ? BLK_READ : BLK_WRITE, 7, 1);
		ATF_CHECK_EQ(0, ended(t, 0));
		check_residual_of(t, 0, RESP_U, 2 * BLOCK);
	}

	/* A read returns the first EDTL bytes. */
	memset(t_mem(t, DATA(0)), T_FILL, 3 * BLOCK);
	t_cdb(t, 0, 0, CDB10(0x28, 0, 7, 3), T_IN, DATA(0), BLOCK + 100);
	ring(t, 1);
	ATF_REQUIRE_EQ(1, blk_npending());
	check_blk(0, BLK_READ, 7, 1);
	disk_copy(0, disk);
	blk_done(0, 0, 0);
	ATF_REQUIRE_EQ(1, blk_npending());
	check_blk(0, BLK_READ, 8, 1);
	disk_copy(0, &disk[BLOCK]);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 0));
	check_residual_of(t, 0, RESP_O, 2 * BLOCK - 100);
	ATF_CHECK_EQ(0x11, buf[BLOCK + 99]);
	ATF_CHECK_EQ(T_FILL, buf[BLOCK + 100]);

	/* A write needs all its data, and nothing is written without it. */
	(void)blk_count();
	t_cdb(t, 0, 0, CDB10(0x2a, 0, 7, 3), T_OUT, DATA(0), 2 * BLOCK);
	ring(t, 1);
	ATF_CHECK_EQ(0x52400, ended(t, 0));
	check_residual_of(t, 0, RESP_O, BLOCK);

	/* A missing or wrong direction flag moves nothing. */
	t_cdb(t, 0, 0, CDB10(0x2a, 0, 7, 1), T_NONE, DATA(0), BLOCK);
	ring(t, 1);
	ATF_CHECK_EQ(0x52400, ended(t, 0));
	check_residual_of(t, 0, RESP_O, BLOCK);
	t_cdb(t, 0, 0, CDB10(0x2a, 0, 7, 1), T_IN, DATA(0), BLOCK);
	ring(t, 1);
	ATF_CHECK_EQ(0x52400, ended(t, 0));
	check_residual_of(t, 0, RESP_O, BLOCK);
	t_cdb(t, 0, 0, CDB10(0x28, 0, 7, 1), T_OUT, DATA(0), BLOCK);
	ring(t, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	check_residual_of(t, 0, RESP_O, BLOCK);

	/* A length of 0 is no error. */
	t_cdb(t, 0, 0, CDB10(0x28, FUA, 7, 0), T_IN, DATA(0), BLOCK);
	ring(t, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	check_residual_of(t, 0, RESP_U, BLOCK);
	t_cdb(t, 0, 0, CDB10(0x2a, FUA, 7, 0), T_NONE, 0, 0);
	ring(t, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	check_residual_of(t, 0, 0, 0);
	ATF_CHECK_EQ(0, blk_count());
}

/*
 * Moves two blocks through two PRDT entries.  Their lengths are up to 3 bytes
 * too short, and the model reads them as BLOCK.
 */
static void
check_low_bits(struct tctx *t, uint8_t op, uint64_t gpa, const uint32_t len[2],
    uint32_t edtl)
{
	static uint8_t disk[2 * BLOCK], data[2 * BLOCK];
	struct ufshci_prdt_entry *prdt;
	uint8_t *buf;
	size_t i, off;

	/* Entry 1 starts one block after the end of entry 0. */
	buf = memset(t_mem(t, gpa), T_FILL, 3 * BLOCK);
	if (op == 0x28) {
		fill_pattern(disk, sizeof(disk), edtl);
	} else {
		fill_pattern(data, sizeof(data), edtl);
		memcpy(buf, data, BLOCK);
		memcpy(buf + 2 * BLOCK, data + BLOCK, BLOCK);
	}
	t_cdb(t, 0, 0, CDB10(op, 0, 7, 2), op == 0x28 ? T_IN : T_OUT, gpa,
	    edtl);
	t_prdt(t, 0, 2, gpa, BLOCK, 2 * BLOCK);
	prdt = prdt_of(t, 0);
	prdt[0].data_byte_count = len[0] - 1;
	prdt[1].data_byte_count = len[1] - 1;

	ring(t, 1);
	for (off = 0; blk_npending() > 0; off += i) {
		ATF_REQUIRE_EQ(1, blk_npending());
		i = blk_req(0)->br_resid;
		ATF_REQUIRE(i <= sizeof(disk) - off);
		disk_copy(0, &disk[off]);
		blk_done(0, 0, 0);
	}
	ATF_REQUIRE_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(sizeof(disk), off);
	check_residual_of(t, 0, edtl < off ? RESP_O : 0, off - edtl);
	if (op == 0x2a) {
		ATF_CHECK_EQ(0, memcmp(data, disk, sizeof(disk)));
		return;
	}
	ATF_CHECK_EQ(0, memcmp(disk, buf, BLOCK));
	ATF_CHECK_EQ(0, memcmp(disk + BLOCK, buf + 2 * BLOCK, edtl - BLOCK));
	for (i = BLOCK; i < 3 * BLOCK; i++) {
		if (i < 2 * BLOCK || i >= BLOCK + edtl)
			ATF_REQUIRE_EQ_MSG(T_FILL, buf[i], "byte %zu", i);
	}
}

/* A guest that writes the exact length of each buffer into the PRDT */
ATF_TC_WITHOUT_HEAD(rw_low_bits);
ATF_TC_BODY(rw_low_bits, tc)
{
	struct tctx *t;
	uint32_t len[2], missing;
	uint64_t gpa;
	int end, which;

	t = new_ready("/a.img");
	for (missing = 1; missing <= 3; missing++) {
		/* The first entry, the second one, or both */
		for (which = 1; which <= 3; which++) {
			len[0] = BLOCK - ((which & 1) != 0 ? missing : 0);
			len[1] = BLOCK - ((which & 2) != 0 ? missing : 0);
			/* Also at the very end of guest memory */
			for (end = 0; end < 2; end++) {
				gpa = end ? T_MEM_SIZE - 3 * BLOCK : T_DATA;
				check_low_bits(t, 0x28, gpa, len,
				    len[0] + len[1]);
				check_low_bits(t, 0x28, gpa, len, 2 * BLOCK);
				check_low_bits(t, 0x2a, gpa, len, 2 * BLOCK);
			}
		}
	}
}

/* 11.3.15.1: the data is on the medium before the response. */
ATF_TC_WITHOUT_HEAD(fua_write);
ATF_TC_BODY(fua_write, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	t_cdb(t, 0, 0, CDB10(0x2a, FUA, 100, 1), T_OUT, DATA(0), BLOCK);
	/* Slot 1 starts where the write ends, and does not wait for a flush. */
	put_read(t, 1, 101, 1);
	ring(t, 0x3);
	ATF_REQUIRE_EQ(1, blk_npending());
	check_blk(0, BLK_WRITE, 100, 1);
	blk_done(0, 0, 0);
	check_unanswered(t, 0);
	ATF_REQUIRE_EQ(2, blk_npending());
	check_blk(0, BLK_FLUSH, 0, 0);
	check_blk(1, BLK_READ, 101, 1);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 0));
	do_blk(BLK_READ, 101, 1);
	ATF_CHECK_EQ(0, ended(t, 1));

	/* WRITE(16) */
	t_cdb(t, 0, 0, CDB(0x8a, FUA, 0, 0, 0, 0, 0, 0, 0, 5, 0, 0, 0, 1),
	    T_OUT, DATA(0), BLOCK);
	ring(t, 1);
	do_blk(BLK_WRITE, 5, 1);
	do_flush();
	ATF_CHECK_EQ(0, ended(t, 0));

	/* A split command flushes once, after the last piece. */
	t_cdb(t, 0, 0, CDB10(0x2a, FUA, 500, 200), T_OUT, DATA(0),
	    200 * BLOCK);
	t_prdt(t, 0, 200, T_DATA, BLOCK, BLOCK);
	ring(t, 1);
	do_blk(BLK_WRITE, 500, 128);
	do_blk(BLK_WRITE, 628, 72);
	do_flush();
	ATF_CHECK_EQ(0, ended(t, 0));

	/* 11.3.6.1: cached data is written before it is read. */
	t_cdb(t, 0, 0, CDB10(0x28, FUA, 100, 1), T_IN, DATA(0), BLOCK);
	ring(t, 1);
	do_flush();
	check_unanswered(t, 0);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));

	/* A read-only disk has nothing to flush. */
	t = new_ready("/a.img,ro");
	t_cdb(t, 0, 0, CDB10(0x28, FUA, 100, 1), T_IN, DATA(0), BLOCK);
	ring(t, 1);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
}

/* 11.4.2.3.1 and the SWP bit of 11.4.2.1.1 */
ATF_TC_WITHOUT_HEAD(write_cache);
ATF_TC_BODY(write_cache, tc)
{
	uint8_t list[MODE_LEN];
	struct tctx *t;

	t = new_ready("/a.img");
	memcpy(list, mode_sense(t, 0), sizeof(list));
	put_write(t, 1, 100, 1);
	put_write(t, 2, 200, 1);
	ring(t, 1u << 1);
	do_blk(BLK_WRITE, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 1));

	/* A MODE SELECT that turns WCE off ends after a flush. */
	list[MODE_CACHE + 2] = 0;
	memcpy(t_mem(t, DATA(0)), list, sizeof(list));
	t_cdb(t, 0, 0, CDB(0x55, 0x10, 0, 0, 0, 0, 0, 0, MODE_LEN), T_OUT,
	    DATA(0), MODE_LEN);
	ring(t, 1);
	ATF_CHECK_EQ(1, blk_npending());
	check_blk(0, BLK_FLUSH, 0, 0);
	check_unanswered(t, 0);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 0));
	/* Every write is flushed, WRITE(6) too. */
	ring(t, 1u << 1);
	do_blk(BLK_WRITE, 100, 1);
	check_unanswered(t, 1);
	do_flush();
	ATF_CHECK_EQ(0, ended(t, 1));
	t_cdb(t, 1, 0, CDB(0x0a, 0, 0, 1, 1), T_OUT, DATA(1), BLOCK);
	ring(t, 1u << 1);
	do_blk(BLK_WRITE, 1, 1);
	do_flush();
	ATF_CHECK_EQ(0, ended(t, 1));
	/* A read is not. */
	put_read(t, 1, 100, 1);
	ring(t, 1u << 1);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 1));

	/* WCE counts when the data is written, see also write_cache_off. */
	ring(t, 1u << 2);
	ATF_CHECK_EQ(0, set_mode(t, WCE, 0));
	do_blk(BLK_WRITE, 200, 1);
	ATF_CHECK_EQ(0, ended(t, 2));
	ring(t, 1u << 2);
	do_blk(BLK_WRITE, 200, 1);
	ATF_CHECK_EQ(0, ended(t, 2));

	/* SWP stops all writes after the cached data is written. */
	(void)blk_count();
	ATF_CHECK_EQ(0, set_mode(t, WCE, SWP));
	ATF_CHECK_EQ(1, blk_count());
	ring(t, 1u << 2);
	ATF_CHECK_EQ(0x72700, ended(t, 2));
	ATF_CHECK_EQ(0, set_mode(t, WCE, 0));
	ATF_CHECK_EQ(0, blk_count());

	/* The flush fails, in a slot that had a write before. */
	put_write(t, 0, 100, 1);
	ring(t, 1);
	do_blk(BLK_WRITE, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	memcpy(t_mem(t, DATA(0)), list, sizeof(list));
	t_cdb(t, 0, 0, CDB(0x55, 0x10, 0, 0, 0, 0, 0, 0, MODE_LEN), T_OUT,
	    DATA(0), MODE_LEN);
	ring(t, 1);
	ATF_REQUIRE_EQ(1, blk_npending());
	blk_done(0, EIO, 0);
	ATF_CHECK_EQ(0x30c00, ended(t, 0));
	check_residual_of(t, 0, 0, 0);
}

/*
 * MODE SELECT turns WCE off or SWP on while a write runs.  Its flush can end
 * before the data is written, so the write needs its own.
 */
ATF_TC_WITHOUT_HEAD(write_cache_off);
ATF_TC_BODY(write_cache_off, tc)
{
	struct tctx *t;
	int i;

	t = new_ready("/a.img");
	for (i = 0; i < 2; i++) {
		/* Before the first piece is written */
		put_write(t, 1, 100, 1);
		ring(t, 1u << 1);
		ATF_REQUIRE_EQ(1, blk_npending());
		ATF_CHECK_EQ(0, set_mode(t, i == 0 ? 0 : WCE, i == 0 ? 0 :
		    SWP));
		do_blk(BLK_WRITE, 100, 1);
		check_unanswered(t, 1);
		do_flush();
		ATF_CHECK_EQ(0, ended(t, 1));
		ATF_CHECK_EQ(0, blk_npending());
		ATF_CHECK_EQ(0, set_mode(t, WCE, 0));

		/* Between two pieces */
		put_write(t, 1, 500, 200);
		t_prdt(t, 1, 200, T_DATA, BLOCK, BLOCK);
		ring(t, 1u << 1);
		do_blk(BLK_WRITE, 500, 128);
		ATF_CHECK_EQ(0, set_mode(t, i == 0 ? 0 : WCE, i == 0 ? 0 :
		    SWP));
		do_blk(BLK_WRITE, 628, 72);
		check_unanswered(t, 1);
		do_flush();
		ATF_CHECK_EQ(0, ended(t, 1));
		ATF_CHECK_EQ(0, set_mode(t, WCE, 0));
	}

	/* A write that fails needs no flush. */
	put_write(t, 1, 100, 1);
	ring(t, 1u << 1);
	ATF_CHECK_EQ(0, set_mode(t, 0, 0));
	ATF_REQUIRE_EQ(1, blk_npending());
	blk_done(0, EIO, BLOCK);
	ATF_CHECK_EQ(0x30c00, ended(t, 1));
	ATF_CHECK_EQ(0, blk_npending());
}

/* No MODE SELECT with WCE 0 or SWP 1 hides that the data was not written. */
ATF_TC_WITHOUT_HEAD(mode_select_flush);
ATF_TC_BODY(mode_select_flush, tc)
{
	uint8_t list[MODE_LEN];
	struct tctx *t;
	int i, slot;

	for (i = 0; i < 2; i++) {
		t = new_ready("/a.img");
		memcpy(list, mode_sense(t, 0), sizeof(list));
		if (i == 0)
			list[MODE_CACHE + 2] = 0;
		else
			list[MODE_CONTROL + 4] = SWP;
		for (slot = 0; slot < 2; slot++) {
			memcpy(t_mem(t, DATA(slot)), list, sizeof(list));
			t_cdb(t, slot, 0, CDB(0x55, 0x10, 0, 0, 0, 0, 0, 0,
			    MODE_LEN), T_OUT, DATA(slot), MODE_LEN);
		}

		/* The flush fails, and the guest tries again. */
		ring(t, 1);
		ATF_REQUIRE_EQ(1, blk_npending());
		blk_done(0, EIO, 0);
		ATF_CHECK_EQ(0x30c00, ended(t, 0));
		ring(t, 1);
		ATF_REQUIRE_EQ(1, blk_npending());
		check_unanswered(t, 0);
		blk_done(0, EIO, 0);
		ATF_CHECK_EQ(0x30c00, ended(t, 0));
		ring(t, 1);
		do_flush();
		ATF_CHECK_EQ(0, ended(t, 0));

		/* Two at the same time, and only one flush fails. */
		ATF_CHECK_EQ(0, set_mode(t, WCE, 0));
		/* set_mode() used the buffer of slot 0. */
		memcpy(t_mem(t, DATA(0)), list, sizeof(list));
		ring(t, 0x3);
		ATF_REQUIRE_EQ(2, blk_npending());
		blk_done(0, EIO, 0);
		ATF_CHECK_EQ(0x30c00, ended(t, 0));
		check_unanswered(t, 1);
		do_flush();
		ATF_CHECK_EQ(0, ended(t, 1));
		ATF_CHECK_EQ(list[MODE_CACHE + 2], mode_sense(t, 0)[MODE_CACHE +
		    2]);
	}
}

/* 11.4.2.3.1: with RCD, a read gets its data from the medium. */
ATF_TC_WITHOUT_HEAD(read_cache_off);
ATF_TC_BODY(read_cache_off, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	ATF_CHECK_EQ(0, set_mode(t, WCE | RCD, 0));
	put_read(t, 0, 100, 1);
	ring(t, 1);
	do_flush();
	check_unanswered(t, 0);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	t_cdb(t, 0, 0, CDB(0x08, 0, 0, 1, 1), T_IN, DATA(0), BLOCK);
	ring(t, 1);
	do_flush();
	do_blk(BLK_READ, 1, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	/* A write and a read without data do not flush. */
	put_write(t, 0, 100, 1);
	ring(t, 1);
	do_blk(BLK_WRITE, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	put_read(t, 0, 100, 0);
	ring(t, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(0, blk_npending());

	ATF_CHECK_EQ(0, set_mode(t, WCE, 0));
	put_read(t, 0, 100, 1);
	ring(t, 1);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));

	t = new_ready("/a.img,ro");
	ATF_CHECK_EQ(0, set_mode(t, WCE | RCD, 0));
	put_read(t, 0, 100, 1);
	ring(t, 1);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
}

/* 11.3.24 */
ATF_TC_WITHOUT_HEAD(sync_cache);
ATF_TC_BODY(sync_cache, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	put10(t, 0, 0, 0x35, 0, 0);
	ring(t, 1);
	ATF_REQUIRE_EQ(1, blk_npending());
	check_blk(0, BLK_FLUSH, 0, 0);
	check_unanswered(t, 0);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 0));

	ring(t, 1);
	ATF_REQUIRE_EQ(1, blk_npending());
	blk_done(0, EIO, 0);
	ATF_CHECK_EQ(0x30c00, ended(t, 0));

	/* The LU has 16384 blocks.  A count of 0 means up to the last one. */
	(void)blk_count();
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB10(0x35, 0, 0x3fff, 1), T_NONE, 0));
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB10(0x35, 0, 0x3fff, 0), T_NONE, 0));
	/* SYNC_NV is ignored. */
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB10(0x35, 4, 0, 0), T_NONE, 0));
	ATF_CHECK_EQ(3, blk_count());
	ATF_CHECK_EQ(0x52100, scsi_code(t, 0, CDB10(0x35, 0, 0x3fff, 2),
	    T_NONE, 0));
	ATF_CHECK_EQ(0x52100, scsi_code(t, 0, CDB10(0x35, 0, 0x4000, 0),
	    T_NONE, 0));
	ATF_CHECK_EQ(0x52100, scsi_code(t, 0, CDB10(0x35, 0, 0xffffffff, 1),
	    T_NONE, 0));
	/* There is no response before the flush, so IMMED is not supported. */
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB10(0x35, 2, 0, 0), T_NONE,
	    0));

	/* The file of a read-only disk cannot be flushed. */
	t = new_ready("/a.img,ro");
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB10(0x35, 0, 0, 0), T_NONE, 0));
	ATF_CHECK_EQ(0, blk_count());
}

/* 10.7.1.1 and SAM: an Ordered command waits, and later ones wait for it. */
ATF_TC_WITHOUT_HEAD(attr_ordered);
ATF_TC_BODY(attr_ordered, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	put_read(t, 0, 100, 1);
	put_read(t, 1, 200, 1);
	set_attr(t, 1, ORDERED);
	put_read(t, 2, 300, 1);
	put_read(t, 3, 400, 1);
	put_test_unit_ready(t, 4);
	put_read(t, 5, 500, 1);
	set_attr(t, 5, ORDERED);
	put_read(t, 6, 600, 1);
	set_attr(t, 6, ORDERED);
	ring(t, 0x7f);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	check_unanswered(t, 1);
	check_unanswered(t, 4);
	do_blk(BLK_READ, 200, 1);
	ATF_CHECK_EQ(0, ended(t, 1));
	/* The Simple commands run together, those without I/O too. */
	ATF_CHECK_EQ(0, ended(t, 4));
	ATF_REQUIRE_EQ(2, blk_npending());
	check_blk(0, BLK_READ, 300, 1);
	check_blk(1, BLK_READ, 400, 1);
	blk_done(1, 0, 0);
	do_blk(BLK_READ, 300, 1);
	do_blk(BLK_READ, 500, 1);
	check_unanswered(t, 6);
	do_blk(BLK_READ, 600, 1);
	ATF_CHECK_EQ(0, ended(t, 6));
	ATF_CHECK_EQ(0, blk_npending());

	/* An Ordered command without I/O waits as well, on its own LU only. */
	ring(t, 1);
	set_attr(t, 4, ORDERED);
	ring(t, 1u << 4);
	check_unanswered(t, 4);
	ring(t, 1u << 2);
	ATF_CHECK_EQ(1, blk_npending());
	ATF_CHECK_EQ(0x1e, scsi_in(t, 0xd0, CDB(0x12, 0, 0, 0, 36), 36)[0]);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(0, ended(t, 4));
	do_blk(BLK_READ, 300, 1);
	ATF_CHECK_EQ(0, ended(t, 2));

	/* An Ordered command is split and flushed before the next one. */
	t_cdb(t, 1, 0, CDB10(0x2a, FUA, 500, 200), T_OUT, DATA(0),
	    200 * BLOCK);
	t_prdt(t, 1, 200, T_DATA, BLOCK, BLOCK);
	set_attr(t, 1, ORDERED);
	ring(t, 0x06);
	do_blk(BLK_WRITE, 500, 128);
	do_blk(BLK_WRITE, 628, 72);
	do_flush();
	do_blk(BLK_READ, 300, 1);
	ATF_CHECK_EQ(0, ended(t, 2));
}

ATF_TC_WITHOUT_HEAD(attr_head);
ATF_TC_BODY(attr_head, tc)
{
	struct tctx *t;
	int i;

	t = new_ready("/a.img");
	for (i = 0; i < 13; i++)
		put_read(t, i, i * 100, 1);
	set_attr(t, 9, ORDERED);
	set_attr(t, 11, HEAD);
	set_attr(t, 12, HEAD);
	ring(t, 0x1fff);
	ATF_REQUIRE_EQ(8, blk_npending());
	/* Slots 11 and 12 pass the ones that wait, and run together. */
	blk_done(0, 0, 0);
	ATF_REQUIRE_EQ(8, blk_npending());
	check_blk(7, BLK_READ, 1100, 1);
	blk_done(0, 0, 0);
	ATF_REQUIRE_EQ(8, blk_npending());
	check_blk(7, BLK_READ, 1200, 1);
	/* The others wait until both have ended. */
	for (i = 0; i < 6; i++)
		blk_done(0, 0, 0);
	ATF_REQUIRE_EQ(2, blk_npending());
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 11));
	do_blk(BLK_READ, 1200, 1);
	ATF_CHECK_EQ(0, ended(t, 12));
	do_blk(BLK_READ, 800, 1);
	do_blk(BLK_READ, 900, 1);
	do_blk(BLK_READ, 1000, 1);
	ATF_CHECK_EQ(0, blk_npending());

	/* It starts at once while a Simple command runs. */
	ring(t, 1);
	ring(t, 1u << 9);
	ring(t, 1u << 11);
	ATF_REQUIRE_EQ(2, blk_npending());
	check_blk(1, BLK_READ, 1100, 1);
	/* A later Simple command waits, a Head of Queue command does not. */
	ring(t, 1u << 10);
	put_test_unit_ready(t, 12);
	set_attr(t, 12, HEAD);
	ring(t, 1u << 12);
	ATF_CHECK_EQ(0, ended(t, 12));
	ATF_CHECK_EQ(2, blk_npending());
	blk_done(1, 0, 0);
	do_blk(BLK_READ, 0, 1);
	do_blk(BLK_READ, 900, 1);
	do_blk(BLK_READ, 1000, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));

	/* It can have to wait for the end of a request, see contiguous_held. */
	put_read(t, 0, 100, 1);
	put_read(t, 1, 101, 1);
	set_attr(t, 1, HEAD);
	put_read(t, 2, 500, 1);
	ring(t, 0x7);
	ATF_CHECK_EQ(1, blk_npending());
	do_blk(BLK_READ, 100, 1);
	do_blk(BLK_READ, 101, 1);
	do_blk(BLK_READ, 500, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));

	/* The unused value 11b counts as Simple. */
	set_attr(t, 0, 3);
	set_attr(t, 2, 3);
	ring(t, 0x5);
	ATF_CHECK_EQ(2, blk_npending());
}

/* Commands without I/O use the queue too.  A full LU makes them wait. */
ATF_TC_WITHOUT_HEAD(queue_without_io);
ATF_TC_BODY(queue_without_io, tc)
{
	struct tctx *t;
	int i;

	t = new_ready("/a.img");
	for (i = 0; i < 8; i++)
		put_read(t, i, i * 100, 1);
	put_test_unit_ready(t, 8);
	ring(t, 0x7f);
	ring(t, 1u << 8);
	ATF_CHECK_EQ(0, ended(t, 8));
	ring(t, 1u << 7);
	ring(t, 1u << 8);
	check_unanswered(t, 8);
	blk_done(3, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 8));
	ATF_CHECK_EQ(7, blk_npending());
}

/* 11.3.13 and 11.3.19 */
ATF_TC_WITHOUT_HEAD(verify_prefetch);
ATF_TC_BODY(verify_prefetch, tc)
{
	struct tctx *t;
	const uint8_t *buf;
	int i;

	t = new_ready("/a.img");
	buf = t_mem(t, T_DATA);
	memset(t_mem(t, T_DATA), T_FILL, BLOCK);
	/* Cached data is written first, then the blocks are read. */
	t_cdb(t, 0, 0, CDB10(0x2f, 0, 50, 300), T_NONE, T_DATA, 0);
	ring(t, 1);
	do_flush();
	ATF_REQUIRE_EQ(1, blk_npending());
	check_blk(0, BLK_READ, 50, 128);
	for (i = 0; i < blk_req(0)->br_iovcnt; i++)
		memset(blk_req(0)->br_iov[i].iov_base, 0,
		    blk_req(0)->br_iov[i].iov_len);
	blk_done(0, 0, 0);
	do_blk(BLK_READ, 178, 128);
	check_unanswered(t, 0);
	do_blk(BLK_READ, 306, 44);
	ATF_CHECK_EQ(0, ended(t, 0));
	check_residual_of(t, 0, 0, 0);

	/* No data goes to the guest, whatever it asks for. */
	t_cdb(t, 0, 0, CDB10(0x2f, 0, 50, 1), T_IN, T_DATA, BLOCK);
	ring(t, 1);
	do_flush();
	do_blk(BLK_READ, 50, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	check_residual_of(t, 0, RESP_U, BLOCK);
	ATF_CHECK_EQ(T_FILL, buf[0]);
	ring(t, 1);
	do_flush();
	ATF_REQUIRE_EQ(1, blk_npending());
	blk_done(0, EIO, BLOCK);
	ATF_CHECK_EQ(0x31100, ended(t, 0));
	check_residual_of(t, 0, RESP_U, BLOCK);

	(void)blk_count();
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB10(0x2f, 0, 0, 0), T_NONE, 0));
	ATF_CHECK_EQ(0x52100, scsi_code(t, 0, CDB10(0x2f, 0, 0x4000, 1),
	    T_NONE, 0));
	/* BYTCHK */
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB10(0x2f, 2, 50, 1), T_OUT,
	    BLOCK));

	/* There is no cache to fill.  A length of 0 goes to the last block. */
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB10(0x34, 0, 50, 300), T_NONE, 0));
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB10(0x34, 2, 0x3fff, 1), T_NONE, 0));
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB10(0x34, 0, 0x3fff, 0), T_NONE, 0));
	ATF_CHECK_EQ(0x52100, scsi_code(t, 0, CDB10(0x34, 0, 0x3fff, 2),
	    T_NONE, 0));
	ATF_CHECK_EQ(0x52100, scsi_code(t, 0, CDB10(0x34, 0, 0x4000, 0),
	    T_NONE, 0));
	ATF_CHECK_EQ(0, blk_count());
}

/* Fills in a parameter list of UNMAP and returns its length, 11.3.26.1. */
static uint32_t
unmap_list(uint8_t *list, int ndescs, uint64_t lba, uint32_t blocks)
{
	int i;

	memset(list, 0, 8 + ndescs * 16);
	be16enc(&list[0], 6 + ndescs * 16);
	be16enc(&list[2], ndescs * 16);
	for (i = 0; i < ndescs; i++) {
		be64enc(&list[8 + i * 16], lba);
		be32enc(&list[8 + i * 16 + 8], blocks);
	}
	return (8 + ndescs * 16);
}

static uint32_t
unmap_code(struct tctx *t, uint8_t lun, const uint8_t *list, uint32_t len)
{

	return (scsi_out(t, lun, CDB(0x42, 0, 0, 0, 0, 0, 0, len >> 8, len),
	    list, len));
}

/* The largest request, 32 MiB.  A request also ends at a multiple of this. */
#define	UNMAP_BLOCKS	8192

static void
put_unmap(struct tctx *t, int slot, uint64_t lba, uint32_t blocks)
{
	uint32_t len;

	len = unmap_list(t_mem(t, DATA(slot)), 1, lba, blocks);
	t_cdb(t, slot, 0, CDB(0x42, 0, 0, 0, 0, 0, 0, len >> 8, len), T_OUT,
	    DATA(slot), len);
}

/* A new device with an LU 0 that is large enough for several requests. */
static struct tctx *
new_unmap(void)
{
	static struct t_disk disk = { .path = "/a.img", .size = 1ll << 40,
	    .sectsz = 512, .candelete = true };

	t_disk(&disk);
	return (new_ready("/a.img"));
}

/* 11.3.26 */
ATF_TC_WITHOUT_HEAD(unmap);
ATF_TC_BODY(unmap, tc)
{
	struct t_disk a = { .path = "/a.img", .size = 1ll << 40,
	    .sectsz = 512, .candelete = true };
	static uint8_t list[8 + 300 * 16];
	struct tctx *t;
	uint32_t len;

	t_disk(&a);
	t = new_ready("/a.img,lun.1.path=/b.img,lun.1.ro=true");
	len = unmap_list(list, 1, 1000, 500);
	memcpy(t_mem(t, DATA(0)), list, len);
	t_cdb(t, 0, 0, CDB(0x42, 0, 0, 0, 0, 0, 0, 0, 24), T_OUT, DATA(0),
	    len);
	/* This one starts where the unmapped range ends. */
	put_read(t, 1, 1500, 1);
	ring(t, 0x3);
	ATF_CHECK_EQ(1, blk_npending());
	check_blk(0, BLK_DELETE, 1000, 500);
	check_unanswered(t, 0);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 0));
	check_residual_of(t, 0, 0, 0);
	do_blk(BLK_READ, 1500, 1);
	ATF_CHECK_EQ(0, ended(t, 1));

	ring(t, 1);
	ATF_REQUIRE_EQ(1, blk_npending());
	blk_done(0, EIO, 500 * BLOCK);
	ATF_CHECK_EQ(0x30c00, ended(t, 0));
	check_residual_of(t, 0, 0, 0);

	/* What B0h announces: one descriptor with up to 1048576 blocks */
	(void)blk_count();
	len = unmap_list(list, 1, (1u << 28) - 1048576, 1048576);
	ATF_CHECK_EQ(0, unmap_code(t, 0, list, len));
	ATF_CHECK_EQ(1048576 / UNMAP_BLOCKS, blk_count());
	len = unmap_list(list, 1, 0, 1048577);
	ATF_CHECK_EQ(0x52600, unmap_code(t, 0, list, len));
	len = unmap_list(list, 2, 0, 1);
	ATF_CHECK_EQ(0x52600, unmap_code(t, 0, list, len));
	len = unmap_list(list, 300, 0, 1);
	ATF_CHECK_EQ(0x52600, unmap_code(t, 0, list, len));
	/* The model has a buffer of 4096 bytes and reads no more than that. */
	ATF_CHECK_EQ(0x52600, scsi_code(t, 0, CDB(0x42, 0, 0, 0, 0, 0, 0,
	    len >> 8, len), T_OUT, 4096));

	len = unmap_list(list, 1, (1u << 28) - 1, 2);
	ATF_CHECK_EQ(0x52100, unmap_code(t, 0, list, len));
	len = unmap_list(list, 1, UINT64_MAX, 1);
	ATF_CHECK_EQ(0x52100, unmap_code(t, 0, list, len));

	/* No blocks, no descriptor, an incomplete one, and no list */
	len = unmap_list(list, 1, 5, 0);
	ATF_CHECK_EQ(0, unmap_code(t, 0, list, len));
	len = unmap_list(list, 0, 0, 0);
	ATF_CHECK_EQ(0, unmap_code(t, 0, list, len));
	len = unmap_list(list, 1, 5, 1);
	be16enc(&list[2], 15);
	ATF_CHECK_EQ(0, unmap_code(t, 0, list, len));
	ATF_CHECK_EQ(0, scsi_code(t, 0, CDB(0x42), T_NONE, 0));

	/* The list is too short for its header or for its descriptors. */
	len = unmap_list(list, 1, 5, 1);
	ATF_CHECK_EQ(0x51a00, unmap_code(t, 0, list, 7));
	ATF_CHECK_EQ(0x51a00, unmap_code(t, 0, list, len - 1));
	/* The guest offers less than the CDB says. */
	ATF_CHECK_EQ(0x51a00, scsi_code(t, 0, CDB(0x42, 0, 0, 0, 0, 0, 0, 0,
	    24), T_OUT, 16));
	check_residual(t, RESP_O, 8);
	/* ANCHOR */
	ATF_CHECK_EQ(0x52400, scsi_code(t, 0, CDB(0x42, 1, 0, 0, 0, 0, 0, 0,
	    24), T_OUT, 24));

	/* LU 1 is read-only and does not announce UNMAP. */
	ATF_CHECK_EQ(0x52000, unmap_code(t, 1, list, len));
	ATF_CHECK_EQ(0, blk_count());
	ATF_CHECK_EQ(0, set_mode(t, WCE, SWP));
	(void)blk_count();
	ATF_CHECK_EQ(0x72700, unmap_code(t, 0, list, len));
	ATF_CHECK_EQ(0, blk_count());
}

/* A long range is deleted by several requests, one after another. */
ATF_TC_WITHOUT_HEAD(unmap_split);
ATF_TC_BODY(unmap_split, tc)
{
	static const struct {
		uint64_t lba;
		uint32_t blocks;
		int	n;		/* requests */
		uint32_t first;		/* lengths of the first and the last */
		uint32_t last;
	} cases[] = {
		{ 0, 8191, 1, 8191, 8191 },
		{ 0, 8192, 1, 8192, 8192 },
		{ 0, 8193, 2, 8192, 1 },
		{ 16384, 8193, 2, 8192, 1 },
		{ 0, 20000, 3, 8192, 3616 },
		/* The range starts inside a unit of 8192 blocks. */
		{ 5, 8187, 1, 8187, 8187 },
		{ 5, 8188, 2, 8187, 1 },
		{ 5, 8192, 2, 8187, 5 },
		{ 8191, 2, 2, 1, 1 },
		{ 8190, 8195, 3, 2, 1 },
		/* The longest range, at the end of the LU */
		{ (1u << 28) - 1048576, 1048576, 128, 8192, 8192 },
		{ 1, 1048576, 129, 8191, 1 },
	};
	static const uint8_t caches[] = { WCE, 0 };
	struct tctx *t;
	uint64_t lba;
	uint32_t len;
	size_t c, i;
	int n;

	t = new_unmap();
	for (c = 0; c < nitems(caches); c++) {
		ATF_REQUIRE_EQ(0, set_mode(t, caches[c], 0));
		for (i = 0; i < nitems(cases); i++) {
			(void)blk_count();
			put_unmap(t, 0, cases[i].lba, cases[i].blocks);
			ring(t, 1);
			lba = cases[i].lba;
			for (n = 0; n < cases[i].n; n++) {
				len = n == 0 ? cases[i].first :
				    n == cases[i].n - 1 ? cases[i].last :
				    UNMAP_BLOCKS;
				check_unanswered(t, 0);
				do_blk(BLK_DELETE, lba, len);
				lba += len;
			}
			ATF_CHECK_EQ(cases[i].lba + cases[i].blocks, lba);
			/* One answer, and no flush */
			ATF_CHECK_EQ(0, blk_npending());
			ATF_CHECK_EQ_MSG(cases[i].n, blk_count(), "case %zu",
			    i);
			ATF_CHECK_EQ(0, ended(t, 0));
			check_residual_of(t, 0, 0, 0);
		}
	}
}

/* An error ends the command, and nothing is deleted after it. */
ATF_TC_WITHOUT_HEAD(unmap_error);
ATF_TC_BODY(unmap_error, tc)
{
	/* The requests have 8187, 8192 and 3626 blocks. */
	static const struct {
		int	nth;		/* of these requests fails */
		int	error;
		ssize_t	resid;
	} errors[] = {
		{ 0, EIO, 8187 * BLOCK },
		{ 1, EIO, 8192 * BLOCK },
		{ 1, 0, 512 },			/* only a part is deleted */
		{ 2, EIO, 3626 * BLOCK },
	};
	struct tctx *t;
	size_t i;
	int n, nth;

	t = new_unmap();
	for (i = 0; i < nitems(errors); i++) {
		(void)blk_count();
		put_unmap(t, 0, 5, 20005);
		ring(t, 1);
		for (n = 0; n < errors[i].nth; n++)
			blk_done(0, 0, 0);
		ATF_REQUIRE_EQ(1, blk_npending());
		blk_done(0, errors[i].error, errors[i].resid);
		ATF_CHECK_EQ_MSG(0x30c00, ended(t, 0), "case %zu", i);
		check_residual_of(t, 0, 0, 0);
		ATF_CHECK_EQ(0, blk_npending());
		ATF_CHECK_EQ(errors[i].nth + 1, blk_count());
	}

	/* block_if does not take a request. */
	for (nth = 0; nth < 3; nth++) {
		put_unmap(t, 0, 5, 20005);
		for (n = 0; n <= nth; n++) {
			if (n == nth)
				blk_fail(E2BIG);
			if (n == 0)
				ring(t, 1);
			else
				blk_done(0, 0, 0);
		}
		ATF_CHECK_EQ_MSG(0x30c00, ended(t, 0), "nth %d", nth);
		check_residual_of(t, 0, 0, 0);
		ATF_CHECK_EQ(0, blk_npending());
		ATF_CHECK_EQ(nth, blk_count());
	}

	/* The next command in the slot starts from its own beginning. */
	put_unmap(t, 0, 30000, 5000);
	ring(t, 1);
	do_blk(BLK_DELETE, 30000, 2768);
	do_blk(BLK_DELETE, 32768, 2232);
	ATF_CHECK_EQ(0, ended(t, 0));
}

/* Other commands wait for one request at most, except for an Ordered one. */
ATF_TC_WITHOUT_HEAD(unmap_queue);
ATF_TC_BODY(unmap_queue, tc)
{
	struct tctx *t;

	t = new_unmap();
	put_unmap(t, 0, 0, 20000);
	put_read(t, 1, 8192, 1);
	put_read(t, 2, 20000, 1);
	t_cdb(t, 4, 0, CDB(0x00), T_NONE, 0, 0);
	set_attr(t, 4, ORDERED);
	ring(t, 0x17);
	/* Only the read that starts where the first request ends waits. */
	ATF_REQUIRE_EQ(2, blk_npending());
	check_blk(0, BLK_DELETE, 0, 8192);
	check_blk(1, BLK_READ, 20000, 1);
	blk_done(1, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 2));
	blk_done(0, 0, 0);
	ATF_REQUIRE_EQ(2, blk_npending());
	check_blk(0, BLK_DELETE, 8192, 8192);
	check_blk(1, BLK_READ, 8192, 1);
	blk_done(1, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 1));
	do_blk(BLK_DELETE, 8192, 8192);
	/* The queue is not empty before the last request has ended. */
	ATF_CHECK_EQ(0xff, write_attr(t, 0x0c, 4));
	check_unanswered(t, 4);
	do_blk(BLK_DELETE, 16384, 3616);
	ATF_CHECK_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(0, ended(t, 4));
	ATF_CHECK_EQ(0, write_attr(t, 0x0c, 4));
}

ATF_TC_WITHOUT_HEAD(io_error);
ATF_TC_BODY(io_error, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	put_read(t, 0, 100, 2);
	put_write(t, 1, 200, 2);
	ring(t, 1);
	ATF_REQUIRE_EQ(1, blk_npending());
	blk_done(0, EIO, 2 * BLOCK);
	ATF_CHECK_EQ(0x31100, ended(t, 0));
	check_residual_of(t, 0, RESP_U, 2 * BLOCK);
	ring(t, 1u << 1);
	ATF_REQUIRE_EQ(1, blk_npending());
	blk_done(0, ENOSPC, 2 * BLOCK);
	ATF_CHECK_EQ(0x30c00, ended(t, 1));
	check_residual_of(t, 1, RESP_U, 2 * BLOCK);

	/* A short transfer has no error number. */
	ring(t, 1);
	ATF_REQUIRE_EQ(1, blk_npending());
	blk_done(0, 0, 512);
	ATF_CHECK_EQ(0x31100, ended(t, 0));
	ring(t, 1u << 1);
	ATF_REQUIRE_EQ(1, blk_npending());
	blk_done(0, 0, 512);
	ATF_CHECK_EQ(0x30c00, ended(t, 1));

	/* Later commands are not affected. */
	ring(t, 0x3);
	ATF_REQUIRE_EQ(2, blk_npending());
	blk_done(0, 0, 0);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(0, ended(t, 1));

	/* The flush of a write fails. */
	t_cdb(t, 1, 0, CDB10(0x2a, FUA, 100, 1), T_OUT, DATA(1), BLOCK);
	ring(t, 1u << 1);
	do_blk(BLK_WRITE, 100, 1);
	ATF_REQUIRE_EQ(1, blk_npending());
	blk_done(0, EIO, 0);
	ATF_CHECK_EQ(0x30c00, ended(t, 1));
	check_residual_of(t, 1, 0, 0);
	/* Without the data there is no flush, also not by the next command. */
	ring(t, 1u << 1);
	ATF_REQUIRE_EQ(1, blk_npending());
	blk_done(0, EIO, BLOCK);
	ATF_CHECK_EQ(0x30c00, ended(t, 1));
	ATF_CHECK_EQ(0, blk_npending());
	put_test_unit_ready(t, 1);
	ring(t, 1u << 1);
	ATF_CHECK_EQ(0, ended(t, 1));
	ATF_CHECK_EQ(0, blk_npending());
	/* The flush before a read fails, so nothing is read. */
	t_cdb(t, 1, 0, CDB10(0x28, FUA, 100, 1), T_IN, DATA(1), BLOCK);
	ring(t, 1u << 1);
	ATF_REQUIRE_EQ(1, blk_npending());
	blk_done(0, EIO, 0);
	ATF_CHECK_EQ(0x30c00, ended(t, 1));
	ATF_CHECK_EQ(0, blk_npending());

	/* A command that waits starts after one that failed. */
	put_read(t, 0, 100, 2);
	put_read(t, 1, 102, 1);
	ring(t, 0x3);
	ATF_REQUIRE_EQ(1, blk_npending());
	blk_done(0, EIO, 2 * BLOCK);
	do_blk(BLK_READ, 102, 1);
	ATF_CHECK_EQ(0, ended(t, 1));
}

/* An error after a part of the data was moved */
ATF_TC_WITHOUT_HEAD(late_error);
ATF_TC_BODY(late_error, tc)
{
	struct ufshci_prdt_entry *prdt;
	struct tctx *t;
	int op;

	t = new_ready("/a.img");
	for (op = 0x28; op <= 0x2a; op += 2) {
		put10(t, 0, 0, op, 1000, 300);
		t_prdt(t, 0, 300, T_DATA, BLOCK, BLOCK);
		(void)blk_count();
		ring(t, 1);
		blk_done(0, 0, 0);
		ATF_REQUIRE_EQ(1, blk_npending());
		blk_done(0, EIO, 128 * BLOCK);
		ATF_CHECK_EQ(op == 0x28 ? 0x31100 : 0x30c00, ended(t, 0));
		check_residual_of(t, 0, RESP_U, 172 * BLOCK);
		ATF_CHECK_EQ(2, blk_count());

		ring(t, 1);
		blk_done(0, 0, 0);
		ATF_REQUIRE_EQ(1, blk_npending());
		blk_done(0, 0, 512);
		ATF_CHECK_EQ(op == 0x28 ? 0x31100 : 0x30c00, ended(t, 0));
		ATF_CHECK_EQ(2, blk_count());

		/* The table ends in the second piece. */
		t_prdt(t, 0, 200, T_DATA, BLOCK, BLOCK);
		ring(t, 1);
		blk_done(0, 0, 0);
		check_completed(t, 0, 0x03);
		ATF_CHECK_EQ(1, blk_count());

		/* It has a bad entry there. */
		t_prdt(t, 0, 300, T_DATA, BLOCK, BLOCK);
		prdt = prdt_of(t, 0);
		prdt[150].data_base_address++;
		ring(t, 1);
		blk_done(0, 0, 0);
		check_completed(t, 0, 0x02);
		ATF_CHECK_EQ(1, blk_count());
	}

	/* The last block goes through the bounce buffer, which has no room. */
	t_cdb(t, 0, 0, CDB10(0x28, 0, 7, 2), T_IN, T_DATA, BLOCK + 100);
	t_prdt(t, 0, 1, T_DATA, BLOCK + 60, 0);
	ring(t, 1);
	do_blk(BLK_READ, 7, 1);
	do_blk(BLK_READ, 8, 1);
	check_completed(t, 0, 0x03);

	/* An address outside guest memory */
	put10(t, 0, 0, 0x28, 1000, 300);
	t_prdt(t, 0, 300, T_DATA, BLOCK, BLOCK);
	prdt = prdt_of(t, 0);
	prdt[150].data_base_address = T_MEM_SIZE;
	put_read(t, 1, 1500, 1);
	set_attr(t, 1, ORDERED);
	(void)blk_count();
	ring(t, 0x3);
	blk_done(0, 0, 0);
	ATF_CHECK((t_rd(t, 0x20) & (1u << 17)) != 0);	/* IS.SBFES */
	check_unanswered(t, 0);
	/* The queue goes on. */
	do_blk(BLK_READ, 1500, 1);
	ATF_CHECK_EQ(0, ended(t, 1));
	ATF_CHECK_EQ(2, blk_count());
}

/* block_if does not take the request. */
ATF_TC_WITHOUT_HEAD(blockif_refuses);
ATF_TC_BODY(blockif_refuses, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	put_read(t, 0, 100, 1);
	put_write(t, 1, 200, 1);
	put_read(t, 2, 101, 1);
	put10(t, 3, 0, 0x35, 0, 0);
	blk_fail(E2BIG);
	ring(t, 0x7);
	ATF_CHECK_EQ(0x31100, ended(t, 0));
	/* Slot 0 does not hold back slot 2. */
	ATF_REQUIRE_EQ(2, blk_npending());
	blk_done(0, 0, 0);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 1));
	ATF_CHECK_EQ(0, ended(t, 2));
	blk_fail(E2BIG);
	ring(t, 1u << 1);
	ATF_CHECK_EQ(0x30c00, ended(t, 1));
	blk_fail(E2BIG);
	ring(t, 1u << 3);
	ATF_CHECK_EQ(0x30c00, ended(t, 3));

	/* The next request of a split command */
	put_read(t, 0, 1000, 300);
	t_prdt(t, 0, 300, T_DATA, BLOCK, BLOCK);
	ring(t, 1);
	blk_fail(E2BIG);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0x31100, ended(t, 0));
	check_residual_of(t, 0, RESP_U, 172 * BLOCK);
	ATF_CHECK_EQ(0, blk_npending());
}

/* The callback can run before block_if returns to the model. */
ATF_TC_WITHOUT_HEAD(blockif_fast);
ATF_TC_BODY(blockif_fast, tc)
{
	struct tctx *t;
	int i;

	t = new_ready("/a.img");
	blk_sync(true);
	for (i = 0; i < 32; i++) {
		put10(t, i, 0, i % 2 == 0 ? 0x28 : 0x2a, 100 + i / 2, 1);
		set_attr(t, i, i % 5 == 0 ? ORDERED : i % 7 == 0 ? HEAD :
		    SIMPLE);
	}
	t_cdb(t, 9, 0, CDB10(0x2a, FUA, 500, 300), T_OUT, DATA(0),
	    300 * BLOCK);
	t_prdt(t, 9, 300, T_DATA, BLOCK, BLOCK);
	(void)blk_count();
	ring(t, 0xffffffff);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(31 + 4, blk_count());
	for (i = 0; i < 32; i++)
		ATF_CHECK_EQ(0, ended(t, i));
}

/* The LU has 16384 blocks. */
ATF_TC_WITHOUT_HEAD(lba_range);
ATF_TC_BODY(lba_range, tc)
{
	static const struct {
		uint8_t	cdb[16];
		int	dir;
	} bad[] = {
		{ { 0x28, 0, 0, 0, 0x3f, 0xff, 0, 0, 2 }, T_IN },
		{ { 0x28, 0, 0, 0, 0x40, 0x00, 0, 0, 1 }, T_IN },
		{ { 0x28, 0, 0xff, 0xff, 0xff, 0xff, 0, 0, 1 }, T_IN },
		{ { 0x28, 0, 0xff, 0xff, 0xff, 0xff, 0, 0, 0 }, T_IN },
		{ { 0x28, 0, 0xff, 0xff, 0xff, 0xff, 0, 0xff, 0xff }, T_IN },
		{ { 0x2a, 0, 0, 0, 0x3f, 0xff, 0, 0, 2 }, T_OUT },
		{ { 0x2a, 0, 0xff, 0xff, 0xff, 0xff, 0, 0, 1 }, T_OUT },
		{ { 0x08, 0, 0x3f, 0xff, 2 }, T_IN },
		{ { 0x0a, 0, 0x3f, 0x01, 0 }, T_OUT },
		/* These sums wrap around in 64 bits. */
		{ { 0x88, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		    0, 0, 0, 1 }, T_IN },
		{ { 0x8a, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		    0, 0, 0, 1 }, T_OUT },
		{ { 0x88, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00,
		    0xff, 0xff, 0xff, 0xff }, T_IN },
		/* This LBA becomes 0 when it is turned into an offset. */
		{ { 0x88, 0, 0x00, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 },
		    T_IN },
		{ { 0x88, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0xff, 0xff },
		    T_IN },
	};
	struct tctx *t;
	size_t i;

	t = new_ready("/a.img");
	for (i = 0; i < nitems(bad); i++) {
		ATF_CHECK_EQ_MSG(0x52100, scsi_code(t, 0, bad[i].cdb,
		    bad[i].dir, BLOCK), "command %zu", i);
		check_residual(t, RESP_U, BLOCK);
	}
	ATF_CHECK_EQ(0, blk_count());

	put_read(t, 0, 0x3fff, 1);
	ring(t, 1);
	do_blk(BLK_READ, 0x3fff, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	put_write(t, 0, 0x3ff0, 16);
	ring(t, 1);
	do_blk(BLK_WRITE, 0x3ff0, 16);
	ATF_CHECK_EQ(0, ended(t, 0));
}

ATF_TC_WITHOUT_HEAD(read_only);
ATF_TC_BODY(read_only, tc)
{
	struct tctx *t;

	t = new_ready("/a.img,ro");
	ATF_CHECK_EQ(0x72700, scsi_code(t, 0, CDB10(0x2a, 0, 5, 1), T_OUT,
	    BLOCK));
	ATF_CHECK_EQ(0x72700, scsi_code(t, 0, CDB(0x0a, 0, 0, 5, 1), T_OUT,
	    BLOCK));
	ATF_CHECK_EQ(0x72700, scsi_code(t, 0, CDB(0x8a, 0, 0, 0, 0, 0, 0, 0, 0,
	    5, 0, 0, 0, 1), T_OUT, BLOCK));
	/* Neither SWP nor WCE needs a flush here. */
	ATF_CHECK_EQ(0, set_mode(t, 0, SWP));
	ATF_CHECK_EQ(0, blk_count());
	put_read(t, 0, 5, 1);
	ring(t, 1);
	do_blk(BLK_READ, 5, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	/* VERIFY only reads. */
	put10(t, 0, 0, 0x2f, 5, 1);
	ring(t, 1);
	do_blk(BLK_READ, 5, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
}

ATF_TC_WITHOUT_HEAD(doorbell_again);
ATF_TC_BODY(doorbell_again, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	put_read(t, 0, 100, 1);
	put_read(t, 1, 101, 1);
	ring(t, 1);
	ring(t, 1);
	ATF_CHECK_EQ(1, blk_npending());
	/* Slot 1 waits for slot 0. */
	ring(t, 0x3);
	ring(t, 0x3);
	ATF_CHECK_EQ(1, blk_npending());
	(void)t_irqs(t);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	do_blk(BLK_READ, 101, 1);
	ATF_CHECK_EQ(0, ended(t, 1));
	ATF_CHECK_EQ(2, t_irqs(t));
	ATF_CHECK_EQ(0, blk_npending());

	/* The slot can be used again. */
	ring(t, 1);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
}

/* The PRDT is shorter than the data. */
ATF_TC_WITHOUT_HEAD(prdt_short);
ATF_TC_BODY(prdt_short, tc)
{
	const uint8_t *buf;
	struct tctx *t;
	size_t i;

	t = new_ready("/a.img");
	buf = memset(t_mem(t, T_DATA), T_FILL, 4 * BLOCK);
	(void)blk_count();
	put_read(t, 0, 100, 4);
	t_prdt(t, 0, 1, T_DATA, 3 * BLOCK, 0);
	ring(t, 1);
	check_completed(t, 0, 0x03);
	put_write(t, 0, 100, 4);
	t_prdt(t, 0, 3, T_DATA, BLOCK, BLOCK);
	ring(t, 1);
	check_completed(t, 0, 0x03);
	put_read(t, 0, 100, 1);
	t_utrd(t, 0)->prdt_length = 0;
	ring(t, 1);
	check_completed(t, 0, 0x03);
	/* Neither the buffer nor what follows it was used. */
	for (i = 0; i < 4 * BLOCK; i++)
		ATF_REQUIRE_EQ(T_FILL, buf[i]);
	ATF_CHECK_EQ(0, blk_count());

	/* An entry with an address that is not a multiple of 4 */
	put_read(t, 0, 100, 1);
	prdt_of(t, 0)->data_base_address += 2;
	ring(t, 1);
	check_completed(t, 0, 0x02);
	ATF_CHECK_EQ(0, blk_count());
	ATF_CHECK_EQ(0, test_unit_ready(t, 0));
}

/* Table 14-27 note 8, and 12.2.3.3 for the purge */
ATF_TC_WITHOUT_HEAD(query_queue_busy);
ATF_TC_BODY(query_queue_busy, tc)
{
	static const uint8_t idle_only[] = { 0x07, 0x08, 0x0c };
	struct tctx *t;
	size_t i;

	t = new_ready("/a.img,lun.3.path=/b.img");
	put10(t, 0, 3, 0x28, 100, 1);
	ring(t, 1);
	for (i = 0; i < nitems(idle_only); i++) {
		ATF_CHECK_EQ(0xff, write_attr(t, idle_only[i], 4));
		ATF_CHECK(read_attr(t, idle_only[i]) != 4);
	}
	ATF_CHECK_EQ(0, write_attr(t, 0x0a, 2));
	ATF_CHECK_EQ(0xff, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x06));
	ATF_CHECK_EQ(0x04, read_attr(t, 0x06));
	ATF_CHECK_EQ(0, read_attr(t, 0x06));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x06));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x01));

	blk_done(0, 0, 0);
	for (i = 0; i < nitems(idle_only); i++) {
		ATF_CHECK_EQ(0, write_attr(t, idle_only[i], 4));
		ATF_CHECK_EQ(4, read_attr(t, idle_only[i]));
	}
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x06));
	ATF_CHECK_EQ(0x05, read_attr(t, 0x06));
}

static void
ring_slot_1(void *arg)
{

	ring(arg, 1u << 1);
	ATF_CHECK_EQ(0, blk_npending());
	/* The queue is empty as soon as the guest can see the response. */
	ATF_CHECK_EQ(0xff, write_attr(arg, 0x0c, 4));
}

static void
write_rtt(void *arg)
{

	ATF_CHECK_EQ(0, write_attr(arg, 0x0c, 5));
}

/* What another vCPU does while the response of slot 0 is written */
ATF_TC_WITHOUT_HEAD(queue_while_ending);
ATF_TC_BODY(queue_while_ending, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	put_read(t, 0, 100, 1);
	put_read(t, 1, 200, 1);
	set_attr(t, 1, ORDERED);
	/* An Ordered command waits until it is written. */
	ring(t, 1);
	t_on_map(ring_slot_1, t);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 0));
	do_blk(BLK_READ, 200, 1);
	ATF_CHECK_EQ(0, ended(t, 1));

	/* So does a Simple one, after an Ordered or a Head of Queue command. */
	set_attr(t, 0, ORDERED);
	set_attr(t, 1, SIMPLE);
	ring(t, 1);
	t_on_map(ring_slot_1, t);
	blk_done(0, 0, 0);
	do_blk(BLK_READ, 200, 1);
	ATF_CHECK_EQ(0, ended(t, 1));

	/* The command itself has left the queue. */
	ring(t, 1);
	t_on_map(write_rtt, t);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(5, read_attr(t, 0x0c));
}

/* A read that a controller reset dropped ends without a trace. */
ATF_TC_WITHOUT_HEAD(reset_during_read);
ATF_TC_BODY(reset_during_read, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	put_read(t, 0, 100, 1);
	ring(t, 1);
	ATF_REQUIRE_EQ(1, blk_npending());
	(void)start_reset(t);
	(void)t_irqs(t);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0x0f, t_utrd(t, 0)->overall_command_status);
	check_after_reset(t);
	ATF_CHECK_EQ(0x62900, test_unit_ready(t, 0));
	ring(t, 1);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
}

/*
 * Task management, UFS 2.2 sections 10.7.6, 10.7.7 and 10.9.8.
 */

enum {
	ABORT_TASK	= 0x01,
	ABORT_TASK_SET	= 0x02,
	CLEAR_TASK_SET	= 0x04,
	LUN_RESET	= 0x08,
	QUERY_TASK	= 0x80,
	QUERY_TASK_SET	= 0x81,
};
static const uint8_t canceling[] = {
	ABORT_TASK, ABORT_TASK_SET, CLEAR_TASK_SET, LUN_RESET
};

#define	UTMRCS		(1u << 9)
#define	UA_RESET	0x62900u

/* Checks that a task management request was accepted and has no answer. */
static void
check_tm_waits(struct tctx *t, int slot)
{
	static const uint8_t zeros[UFSHCI_UTP_TASK_MGMT_RESP_SIZE];

	ATF_CHECK_EQ(-1, tm_service(t, slot));
	ATF_CHECK_EQ(1u << slot, t_rd(t, 0x78) & (1u << slot));
	ATF_CHECK_EQ(0, memcmp(zeros, t_utmrd(t, slot)->response_upiu,
	    sizeof(zeros)));
}

/* Checks a whole answer.  Returns the service response in it. */
static int
tm_answer(struct tctx *t, int slot)
{
	const struct ufshci_utp_task_mgmt_req_desc *utmrd = t_utmrd(t, slot);
	const struct ufshci_upiu_header *req =
	    (const void *)utmrd->request_upiu;
	uint8_t expected[UFSHCI_UTP_TASK_MGMT_RESP_SIZE] = { 0x24 };
	int service;

	service = tm_service(t, slot);
	ATF_REQUIRE_MSG(service != -1, "slot %d has no answer", slot);
	ATF_CHECK_EQ(0, t_rd(t, 0x78) & (1u << slot));
	expected[2] = req->lun;
	expected[3] = req->task_tag;
	expected[4] = req->iid << 4;
	/* Response, 10.7.7.1: whether the request succeeded */
	expected[6] = service == 0x04 || service == 0x09;
	expected[15] = service;
	ATF_CHECK_EQ_MSG(0, memcmp(expected, utmrd->response_upiu,
	    sizeof(expected)), "slot %d has a wrong answer", slot);
	return (service);
}

/* Sends a request that is answered at once.  Returns its service response. */
static int
tm(struct tctx *t, int slot, uint8_t func, uint8_t lun, uint8_t tag)
{

	t_tm(t, slot, func, lun, tag);
	return (tm_answer(t, slot));
}

static void
ring_tm(struct tctx *t, uint32_t slots)
{

	t_wr(t, 0x78, slots);
}

/* LBA 100 runs in slot 0.  LBA 101 waits for it in slot 1. */
static struct tctx *
new_busy(const char *opts)
{
	struct tctx *t;

	t = new_ready(opts);
	put_read(t, 0, 100, 1);
	put_read(t, 1, 101, 1);
	ring(t, 0x3);
	ATF_REQUIRE_EQ(1, blk_npending());
	t_wr(t, 0x20, 0xffffffff);
	(void)t_irqs(t);
	(void)blk_count();
	return (t);
}

/* The request of block_if that starts at lba */
static int
blk_index(uint64_t lba)
{
	int i;

	for (i = 0; i < blk_npending(); i++)
		if (blk_req(i)->br_offset == (off_t)(lba * BLOCK))
			return (i);
	atf_tc_fail("block_if has no request at LBA %ju", (uintmax_t)lba);
}

/* Reads the pending unit attention of any LU.  This clears it. */
static uint32_t
take_ua(struct tctx *t, uint8_t lun)
{

	return (sense_code(scsi_in(t, lun, CDB(0x03, 0, 0, 0, 18), 18)));
}

/* UFSHCI 5.5.1 to 5.5.3 and 5.5.5 */
ATF_TC_WITHOUT_HEAD(tm_registers);
ATF_TC_BODY(tm_registers, tc)
{
	struct ufshci_utp_task_mgmt_req_desc *utmrd;
	struct tctx *t;

	t = new_running("/a.img");
	t_wr(t, 0x70, 0xffffffff);
	ATF_CHECK_EQ(0xfffffc00, t_rd(t, 0x70));	/* 1 KB aligned */
	t_wr(t, 0x74, 0x12345678);
	ATF_CHECK_EQ(0x12345678, t_rd(t, 0x74));
	t_wr(t, 0x34, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x70));
	ATF_CHECK_EQ(0, t_rd(t, 0x74));

	/* A request that comes while the list is stopped is lost. */
	t_up(t);
	t_wr(t, 0x80, 0);
	t_tm(t, 0, ABORT_TASK, 0, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x78));
	t_wr(t, 0x80, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x78));
	ATF_CHECK_EQ(-1, tm_service(t, 0));

	/* It needs the other list neither for that nor to run. */
	t_wr(t, 0x60, 0);
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 0));
	t_wr(t, 0x60, 1);

	/* The list above 4 GiB */
	t_wr(t, 0x34, 0);
	t->base = T_HIGH;
	t_up(t);
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 0));

	/* There are 8 slots, and the other bits are reserved. */
	ATF_CHECK_EQ(0x00, tm(t, 7, ABORT_TASK, 0, 0));
	t = new_busy("/a.img");
	t_tm_put(t, 7, ABORT_TASK, 0, 0);
	utmrd = t_utmrd(t, 7);
	utmrd[1] = utmrd[0];
	ring_tm(t, 0xffffff80);
	ATF_CHECK_EQ(0x80, t_rd(t, 0x78));
	ATF_CHECK_EQ(UFSHCI_UTMR_OCS_INVALID, utmrd[1].overall_command_status);
	ring_tm(t, 0);
	ATF_CHECK_EQ(0x80, t_rd(t, 0x78));

	/* A bit that is set starts nothing, whatever the guest wrote there. */
	t_utmrd(t, 7)->request_upiu[5] = QUERY_TASK;
	ring_tm(t, 0x80);
	check_tm_waits(t, 7);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0x00, tm_answer(t, 7));
	ATF_CHECK_EQ(0, t_rd(t, 0x78));
	/* The transfer list has no trace of it. */
	ATF_CHECK_EQ(1, t_rd(t, 0x64));
}

ATF_TC_WITHOUT_HEAD(abort_queued);
ATF_TC_BODY(abort_queued, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	t_tm(t, 0, ABORT_TASK, 0, 1);
	ATF_CHECK_EQ(0x00, tm_service(t, 0));		/* FUNCTION COMPLETE */
	ATF_CHECK_EQ(0, t_rd(t, 0x78));			/* UTMRLDBR */
	ATF_CHECK_EQ(0x3, t_rd(t, 0x58));		/* slot 1 stays set */
	ATF_CHECK_EQ(0x00, tm_answer(t, 0));
	check_unanswered(t, 0);
	check_unanswered(t, 1);
	/* The slot is not free until the guest clears it. */
	t_ring(t, 1u << 1);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(0, blk_npending());
	ATF_CHECK_EQ(0, blk_count());
	check_unanswered(t, 1);
	ATF_CHECK_EQ(0, t_resp(t, 1)[0]);
	/* The queue is empty. */
	ATF_CHECK_EQ(0, write_attr(t, 0x0c, 4));
}

ATF_TC_WITHOUT_HEAD(abort_running);
ATF_TC_BODY(abort_running, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	t_tm(t, 0, ABORT_TASK, 0, 0);
	ATF_CHECK_EQ(1, t_rd(t, 0x78));			/* no answer yet */
	check_tm_waits(t, 0);
	check_unanswered(t, 0);
	ATF_CHECK_EQ(1, blk_npending());
	ATF_CHECK_EQ(0, t_irqs(t));
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, t_utrd(t, 0)->overall_command_status);
	ATF_CHECK_EQ(0, ended(t, 0));			/* a normal response */
	ATF_CHECK_EQ(0, t_rd(t, 0x78));			/* then the answer */
	ATF_CHECK_EQ(0x00, tm_answer(t, 0));
	ATF_CHECK_EQ(2, t_irqs(t));
	/* Slot 1 was not a target. */
	do_blk(BLK_READ, 101, 1);
	ATF_CHECK_EQ(0, ended(t, 1));

	/* An error is a normal response too. */
	ring(t, 1);
	t_tm(t, 0, ABORT_TASK, 0, 0);
	blk_done(0, EIO, 0);
	ATF_CHECK_EQ(0x31100, ended(t, 0));
	ATF_CHECK_EQ(0x00, tm_answer(t, 0));
	ATF_CHECK_EQ(0, test_unit_ready(t, 0));
}

/* 10.9.8.1: a command that is not in the task set counts as aborted. */
ATF_TC_WITHOUT_HEAD(abort_unknown);
ATF_TC_BODY(abort_unknown, tc)
{
	struct tctx *t;

	t = new_busy("/a.img,lun.3.path=/b.img");
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 7));
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 3, 0));
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0xd0, 0));
	ATF_CHECK_EQ(1, blk_npending());
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 0));
	do_blk(BLK_READ, 101, 1);
	ATF_CHECK_EQ(0, ended(t, 1));
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 1));
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
}

/* 10.9.8.5 and 10.9.8.6 */
ATF_TC_WITHOUT_HEAD(query_task);
ATF_TC_BODY(query_task, tc)
{
	struct tctx *t;

	t = new_busy("/a.img,lun.3.path=/b.img");
	ATF_CHECK_EQ(0x08, tm(t, 0, QUERY_TASK, 0, 0));	/* it runs */
	ATF_CHECK_EQ(0x08, tm(t, 0, QUERY_TASK, 0, 1));	/* it waits */
	ATF_CHECK_EQ(0x00, tm(t, 0, QUERY_TASK, 0, 7));
	ATF_CHECK_EQ(0x00, tm(t, 0, QUERY_TASK, 3, 0));
	ATF_CHECK_EQ(0x08, tm(t, 0, QUERY_TASK_SET, 0, 7));
	ATF_CHECK_EQ(0x00, tm(t, 0, QUERY_TASK_SET, 3, 0));

	/* An aborted command is gone at once if it waits, else when it ends. */
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 1));
	ATF_CHECK_EQ(0x00, tm(t, 0, QUERY_TASK, 0, 1));
	t_tm(t, 0, ABORT_TASK, 0, 0);
	ATF_CHECK_EQ(0x08, tm(t, 1, QUERY_TASK, 0, 0));
	ATF_CHECK_EQ(0x08, tm(t, 1, QUERY_TASK_SET, 0, 0));
	/* A query changes nothing. */
	check_tm_waits(t, 0);
	check_unanswered(t, 0);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0x00, tm_answer(t, 0));
	ATF_CHECK_EQ(0x00, tm(t, 0, QUERY_TASK, 0, 0));
	ATF_CHECK_EQ(0x00, tm(t, 0, QUERY_TASK_SET, 0, 0));
}

/*
 * Runs a function that cancels all commands of LU 0.  Slots 0 and 2 run there,
 * slots 1 and 4 wait.  Slot 6 runs on LU 3, and slot 7 waits.
 */
static struct tctx *
cancel_all(uint8_t func)
{
	struct tctx *t;

	t = new_ready("/a.img,lun.3.path=/b.img");
	ATF_REQUIRE_EQ(0, set_mode(t, 0, 0));
	put_read(t, 0, 100, 1);
	put_read(t, 1, 101, 1);
	put_read(t, 2, 300, 1);
	put_read(t, 4, 400, 1);
	set_attr(t, 4, ORDERED);
	put10(t, 6, 3, 0x28, 100, 1);
	put10(t, 7, 3, 0x28, 101, 1);
	ring(t, 0xd7);
	ATF_REQUIRE_EQ(3, blk_npending());
	(void)blk_count();

	/* The tag means nothing here. */
	t_tm(t, 3, func, 0, 0x55);
	check_tm_waits(t, 3);
	blk_done(1, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 2));
	check_tm_waits(t, 3);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(0x00, tm_answer(t, 3));
	check_unanswered(t, 1);
	check_unanswered(t, 4);
	ATF_CHECK_EQ(0xd2, t_rd(t, 0x58));

	/* LU 3 goes on, and nothing else was started. */
	ATF_CHECK_EQ(0, blk_count());
	ATF_CHECK_EQ(3, blk_lun(0));
	do_blk(BLK_READ, 100, 1);
	do_blk(BLK_READ, 101, 1);
	(void)scsi_response(t, 6, 3);
	(void)scsi_response(t, 7, 3);
	ATF_CHECK_EQ(0, test_unit_ready(t, 3));
	ATF_CHECK_EQ(0x12, t_rd(t, 0x58));
	return (t);
}

/* 10.9.8.2: mode parameters do not change. */
ATF_TC_WITHOUT_HEAD(abort_task_set);
ATF_TC_BODY(abort_task_set, tc)
{
	struct tctx *t;

	t = cancel_all(ABORT_TASK_SET);
	ATF_CHECK_EQ(0, test_unit_ready(t, 0));
	ATF_CHECK_EQ(0, mode_sense(t, 0)[MODE_CACHE + 2] & WCE);
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK_SET, 0, 0));
}

/* 10.9.8.3 */
ATF_TC_WITHOUT_HEAD(clear_task_set);
ATF_TC_BODY(clear_task_set, tc)
{
	struct tctx *t;

	t = cancel_all(CLEAR_TASK_SET);
	ATF_CHECK_EQ(0, test_unit_ready(t, 0));
	ATF_CHECK_EQ(0, mode_sense(t, 0)[MODE_CACHE + 2] & WCE);
	ATF_CHECK_EQ(0x00, tm(t, 0, CLEAR_TASK_SET, 0, 0));
}

/* 10.9.8.4, and table 7-3 for what does not change */
ATF_TC_WITHOUT_HEAD(lun_reset);
ATF_TC_BODY(lun_reset, tc)
{
	uint8_t list[MODE_LEN];
	struct tctx *t;

	t = cancel_all(LUN_RESET);
	ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
	ATF_CHECK_EQ(0, test_unit_ready(t, 0));
	/* The current mode parameters are the saved ones again. */
	ATF_CHECK_EQ(WCE, mode_sense(t, 0)[MODE_CACHE + 2] & WCE);

	/* Saved values stay, and so do attributes and flags. */
	memcpy(list, mode_sense(t, 0), sizeof(list));
	list[MODE_CACHE + 2] = 0;
	ATF_CHECK_EQ(0, scsi_out(t, 0, CDB(0x55, 0x11, 0, 0, 0, 0, 0, 0,
	    MODE_LEN), list, MODE_LEN));
	ATF_CHECK_EQ(0, set_mode(t, WCE, 0));
	ATF_CHECK_EQ(0, write_attr(t, 0x0c, 4));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x04));
	ATF_CHECK_EQ(0x00, tm(t, 0, LUN_RESET, 0, 0));
	ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
	ATF_CHECK_EQ(0, mode_sense(t, 0)[MODE_CACHE + 2] & WCE);
	ATF_CHECK_EQ(0, mode_sense(t, 0xc0)[MODE_CACHE + 2] & WCE);
	ATF_CHECK_EQ(4, read_attr(t, 0x0c));
	ATF_CHECK_EQ(0, read_flag(t, 0x04));

	/* The two resets of an LU leave one unit attention. */
	ATF_CHECK_EQ(0x00, tm(t, 0, LUN_RESET, 0, 0));
	ATF_CHECK_EQ(0x00, tm(t, 0, LUN_RESET, 0, 0));
	ATF_CHECK_EQ(UA_RESET, take_ua(t, 0));
	ATF_CHECK_EQ(0, take_ua(t, 0));
	ATF_CHECK_EQ(0, take_ua(t, 3));
	ATF_CHECK_EQ(0, take_ua(t, 0xd0));
}

/* The unit attention is there after the answer, whatever ran before it. */
ATF_TC_WITHOUT_HEAD(lun_reset_late_command);
ATF_TC_BODY(lun_reset_late_command, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	t_tm(t, 0, LUN_RESET, 0, 0);
	ATF_CHECK_EQ(0, test_unit_ready(t, 0));
	ATF_CHECK_EQ(0, set_mode(t, WCE, SWP));
	/* This one waits longer than the reset. */
	put_test_unit_ready(t, 4);
	set_attr(t, 4, ORDERED);
	ring(t, 1u << 4);
	check_unanswered(t, 4);
	check_tm_waits(t, 0);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0x00, tm_answer(t, 0));
	ATF_CHECK_EQ(UA_RESET, ended(t, 4));
	ATF_CHECK_EQ(0, test_unit_ready(t, 0));
	ATF_CHECK_EQ(0, mode_sense(t, 0)[MODE_CONTROL + 4] & SWP);
}

/* 10.9.8.4 is for all LUs.  Table 7-2: the power mode does not change. */
ATF_TC_WITHOUT_HEAD(lun_reset_wlun);
ATF_TC_BODY(lun_reset_wlun, tc)
{
	static const uint8_t luns[] = { 0, 3, 0x81, 0xb0, 0xc4, 0xd0 };
	struct tctx *t;
	uint32_t mode;
	size_t i, j;

	t = new_busy("/a.img,lun.3.path=/b.img");
	mode = read_attr(t, 0x02);
	for (i = 2; i < nitems(luns); i++) {
		ATF_CHECK_EQ(0x00, tm(t, 0, LUN_RESET, luns[i], 0));
		for (j = 0; j < nitems(luns); j++)
			ATF_CHECK_EQ_MSG(i == j ? UA_RESET : 0,
			    take_ua(t, luns[j]), "reset of %#x, LUN %#x",
			    luns[i], luns[j]);
	}
	ATF_CHECK_EQ(mode, read_attr(t, 0x02));
	/* The commands of LU 0 go on. */
	do_blk(BLK_READ, 100, 1);
	do_blk(BLK_READ, 101, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(0, ended(t, 1));
}

/* Tables 10-23 and 10-27 */
ATF_TC_WITHOUT_HEAD(tm_errors);
ATF_TC_BODY(tm_errors, tc)
{
	static const uint8_t luns[] = {
		5, 7, 8, 0x7f, 0x80, 0x83, 0xd1, 0xff
	};
	static const uint8_t funcs[] = {
		0x55, 0x00, 0x03, 0x06, 0x09, 0x10, 0x20, 0x40, 0x82, 0xff
	};
	struct ufshci_task_mgmt_request_upiu *upiu;
	struct tctx *t;
	size_t i, j;

	t = new_busy("/a.img");
	ATF_CHECK_EQ(0x09, tm(t, 0, ABORT_TASK, 5, 0));
	ATF_CHECK_EQ(0x04, tm(t, 0, 0x55, 0, 0));
	for (i = 0; i < nitems(luns); i++) {
		for (j = 0; j < nitems(canceling); j++)
			ATF_CHECK_EQ(0x09, tm(t, 0, canceling[j], luns[i],
			    0));
		ATF_CHECK_EQ(0x09, tm(t, 0, QUERY_TASK, luns[i], 0));
		ATF_CHECK_EQ(0x09, tm(t, 0, QUERY_TASK_SET, luns[i], 0));
	}
	for (i = 0; i < nitems(funcs); i++)
		ATF_CHECK_EQ(0x04, tm(t, 0, funcs[i], 0, 1));
	/* The LU is found before the function is looked at. */
	ATF_CHECK_EQ(0x09, tm(t, 0, 0x55, 5, 0));
	/* None of them did anything. */
	ATF_CHECK_EQ(0x08, tm(t, 0, QUERY_TASK, 0, 0));
	ATF_CHECK_EQ(0x08, tm(t, 0, QUERY_TASK, 0, 1));

	/* The LUN of the header counts, and reserved bytes do not. */
	t_tm_put(t, 0, ABORT_TASK, 0, 1);
	upiu = (void *)t_utmrd(t, 0)->request_upiu;
	upiu->input_param1 = htobe32(5);
	upiu->input_param2 = htobe32(0xffffff01);
	upiu->input_param3 = htobe32(0xfffffff0);
	upiu->header.task_tag = 0xa5;
	ring_tm(t, 1);
	ATF_CHECK_EQ(0x00, tm_answer(t, 0));
	ATF_CHECK_EQ(0x00, tm(t, 0, QUERY_TASK, 0, 1));
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, blk_npending());
}

/* 10.7.10 */
ATF_TC_WITHOUT_HEAD(tm_reject);
ATF_TC_BODY(tm_reject, tc)
{
	/* The last two have the DD and the HD bit. */
	static const uint8_t types[] = { 0x00, 0x01, 0x16, 0x24, 0x44, 0x84 };
	static const uint8_t reject[UFSHCI_UTP_TASK_MGMT_RESP_SIZE] = {
		0x3f, 0, 0, 3, 0x20, 0, 0x01, 0, 0, 0, 0, 0, 0x01
	};
	struct ufshci_utp_task_mgmt_req_desc *utmrd;
	struct ufshci_upiu_header *header;
	struct tctx *t;
	size_t i;

	t = new_busy("/a.img");
	for (i = 0; i < nitems(types); i++) {
		t_tm_put(t, 3, ABORT_TASK, 0, 1);
		utmrd = t_utmrd(t, 3);
		header = (void *)utmrd->request_upiu;
		header->trans_type = types[i];
		header->iid = 2;
		ring_tm(t, 1u << 3);
		ATF_CHECK_EQ(0, utmrd->overall_command_status);
		ATF_CHECK_EQ(0, t_rd(t, 0x78));
		ATF_CHECK_EQ_MSG(0, memcmp(reject, utmrd->response_upiu,
		    sizeof(reject)), "type %#x", types[i]);
	}
	ATF_CHECK_EQ(0x08, tm(t, 0, QUERY_TASK, 0, 1));
}

/* UFSHCI 5.3.1: only the I bit of the UTMRD counts. */
ATF_TC_WITHOUT_HEAD(tm_interrupt);
ATF_TC_BODY(tm_interrupt, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 7));
	ATF_CHECK_EQ(UTMRCS, t_rd(t, 0x20));
	ATF_CHECK_EQ(1, t_irqs(t));
	/* An error is sent the same way, also when the bit is still set. */
	ATF_CHECK_EQ(0x09, tm(t, 0, ABORT_TASK, 5, 0));
	ATF_CHECK_EQ(1, t_irqs(t));
	t_wr(t, 0x20, UTMRCS);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));

	t_tm_put(t, 0, ABORT_TASK, 5, 7);
	t_utmrd(t, 0)->interrupt = 0;
	ring_tm(t, 1);
	ATF_CHECK_EQ(0x09, tm_answer(t, 0));
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_irqs(t));

	/* Without UTMRCE, only the response of the command interrupts. */
	t_tm(t, 0, ABORT_TASK, 0, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	t_wr(t, 0x24, t_rd(t, 0x24) & ~UTMRCS);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0x00, tm_answer(t, 0));
	ATF_CHECK_EQ(1 | UTMRCS, t_rd(t, 0x20));
	ATF_CHECK_EQ(1, t_irqs(t));
}

/* The UTMRD is read once, UFSHCI 6.3.1. */
ATF_TC_WITHOUT_HEAD(tm_request_copy);
ATF_TC_BODY(tm_request_copy, tc)
{
	struct ufshci_utp_task_mgmt_req_desc *utmrd;
	struct tctx *t;

	t = new_busy("/a.img");
	t_tm(t, 2, LUN_RESET, 0, 0);
	utmrd = t_utmrd(t, 2);
	utmrd->interrupt = 0;
	memset(utmrd->request_upiu, 0x55, sizeof(utmrd->request_upiu));
	t_wr(t, 0x70, 0x40000000);			/* UTMRLBA */
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0x00, tm_service(t, 2));
	ATF_CHECK_EQ(0, utmrd->response_upiu[2]);
	ATF_CHECK_EQ(2, utmrd->response_upiu[3]);
	ATF_CHECK_EQ(0, utmrd->response_upiu[4]);
	ATF_CHECK_EQ(1 | UTMRCS, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_rd(t, 0x78));
	ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
}

/* UFSHCI 5.5.3 and 7.5.1 */
ATF_TC_WITHOUT_HEAD(tm_order);
ATF_TC_BODY(tm_order, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	t_tm_put(t, 0, QUERY_TASK, 0, 1);
	t_tm_put(t, 3, ABORT_TASK, 0, 1);
	t_tm_put(t, 7, QUERY_TASK, 0, 1);
	ring_tm(t, 0x89);
	ATF_CHECK_EQ(0x08, tm_answer(t, 0));
	ATF_CHECK_EQ(0x00, tm_answer(t, 3));
	ATF_CHECK_EQ(0x00, tm_answer(t, 7));
	ATF_CHECK_EQ(0, t_rd(t, 0x78));
}

static void
set_tag(struct tctx *t, int slot, uint8_t tag)
{
	struct ufshci_upiu_header *req;

	req = t_mem(t, (uint64_t)t_utrd(t, slot)->
	    utp_command_descriptor_base_address);
	req->task_tag = tag;
}

/* A command is known by its LU and its tag, not by its slot. */
ATF_TC_WITHOUT_HEAD(tm_targets);
ATF_TC_BODY(tm_targets, tc)
{
	struct tctx *t;

	t = new_ready("/a.img,lun.3.path=/b.img");
	put_read(t, 0, 100, 1);
	set_tag(t, 0, 0x90);
	put_read(t, 1, 200, 1);
	set_tag(t, 1, 0x90);			/* the same tag again */
	put10(t, 4, 3, 0x28, 400, 1);
	set_tag(t, 4, 0x90);
	put_read(t, 8, 500, 1);
	set_attr(t, 8, ORDERED);
	set_tag(t, 8, 0);			/* the number of slot 0 */
	put_read(t, 9, 600, 1);
	set_tag(t, 9, 0x90);
	ring(t, 0x313);
	ATF_REQUIRE_EQ(3, blk_npending());

	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 1));
	ATF_CHECK_EQ(0x08, tm(t, 0, QUERY_TASK, 0, 0));
	ATF_CHECK_EQ(0x08, tm(t, 0, QUERY_TASK, 3, 0x90));

	/* The targets are slots 0, 1 and 9. */
	t_tm(t, 0, ABORT_TASK, 0, 0x90);
	check_tm_waits(t, 0);
	blk_done(blk_index(100), 0, 0);
	check_completed(t, 0, 0);
	check_tm_waits(t, 0);
	blk_done(blk_index(200), 0, 0);
	check_completed(t, 1, 0);
	ATF_CHECK_EQ(0x00, tm_answer(t, 0));
	check_unanswered(t, 9);
	ATF_CHECK_EQ(0x00, tm(t, 0, QUERY_TASK, 0, 0x90));

	/* Slot 8 has the number of another slot as its tag. */
	ATF_REQUIRE_EQ(2, blk_npending());
	t_tm(t, 0, ABORT_TASK, 0, 0);
	check_tm_waits(t, 0);
	blk_done(blk_index(500), 0, 0);
	check_completed(t, 8, 0);
	ATF_CHECK_EQ(0x00, tm_answer(t, 0));

	/* LU 3 has its command still. */
	do_blk(BLK_READ, 400, 1);
	check_completed(t, 4, 0);
	ATF_CHECK_EQ(0x200, t_rd(t, 0x58));
}

static void
set_iid(struct tctx *t, int slot, uint8_t iid)
{
	struct ufshci_upiu_header *req;

	req = t_mem(t, (uint64_t)t_utrd(t, slot)->
	    utp_command_descriptor_base_address);
	req->iid = iid;
}

/* Sends a request of the initiator iid. */
static void
t_tm_iid(struct tctx *t, int slot, uint8_t func, uint8_t iid, uint8_t tag)
{
	struct ufshci_task_mgmt_request_upiu *upiu;

	t_tm_put(t, slot, func, 0, tag);
	upiu = (void *)t_utmrd(t, slot)->request_upiu;
	upiu->header.iid = iid;
	upiu->input_param3 = htobe32(iid);
	ring_tm(t, 1u << slot);
}

static int
tm_iid(struct tctx *t, int slot, uint8_t func, uint8_t iid, uint8_t tag)
{

	t_tm_iid(t, slot, func, iid, tag);
	return (tm_answer(t, slot));
}

/*
 * Slots 0 and 1 belong to initiator 0, slots 2, 3 and 4 to initiator 5.  Slots
 * 0 and 2 run.  Slots 1 and 3 have the same tag.
 */
static struct tctx *
new_initiators(void)
{
	struct tctx *t;

	t = new_ready("/a.img");
	put_read(t, 0, 100, 1);
	put_read(t, 1, 101, 1);
	put_read(t, 2, 300, 1);
	put_read(t, 3, 301, 1);
	set_tag(t, 3, 1);
	put_read(t, 4, 301, 1);
	set_iid(t, 2, 5);
	set_iid(t, 3, 5);
	set_iid(t, 4, 5);
	ring(t, 0x1f);
	ATF_REQUIRE_EQ(2, blk_npending());
	return (t);
}

/* 10.9.8: which commands belong to an Initiator ID */
ATF_TC_WITHOUT_HEAD(tm_initiators);
ATF_TC_BODY(tm_initiators, tc)
{
	static const uint8_t all[] = { CLEAR_TASK_SET, LUN_RESET };
	struct tctx *t;
	size_t i;

	t = new_initiators();
	ATF_CHECK_EQ(0x08, tm_iid(t, 0, QUERY_TASK, 0, 0));
	ATF_CHECK_EQ(0x00, tm_iid(t, 0, QUERY_TASK, 5, 0));
	ATF_CHECK_EQ(0x08, tm_iid(t, 0, QUERY_TASK, 5, 2));
	ATF_CHECK_EQ(0x00, tm_iid(t, 0, QUERY_TASK, 0, 2));
	ATF_CHECK_EQ(0x08, tm_iid(t, 0, QUERY_TASK_SET, 0, 0));
	ATF_CHECK_EQ(0x08, tm_iid(t, 0, QUERY_TASK_SET, 5, 0));
	ATF_CHECK_EQ(0x00, tm_iid(t, 0, QUERY_TASK_SET, 1, 0));

	/* ABORT TASK does not wait for the command of another initiator. */
	ATF_CHECK_EQ(0x00, tm_iid(t, 0, ABORT_TASK, 5, 0));
	ATF_CHECK_EQ(0x00, tm_iid(t, 0, ABORT_TASK, 5, 1));
	ATF_CHECK_EQ(0x00, tm_iid(t, 0, QUERY_TASK, 5, 1));
	ATF_CHECK_EQ(0x08, tm_iid(t, 0, QUERY_TASK, 0, 1));

	/* ABORT TASK SET */
	ATF_CHECK_EQ(0x00, tm_iid(t, 0, ABORT_TASK_SET, 1, 0));
	ATF_CHECK_EQ(0x08, tm_iid(t, 0, QUERY_TASK, 5, 4));
	t_tm_iid(t, 0, ABORT_TASK_SET, 5, 0);
	check_tm_waits(t, 0);
	ATF_CHECK_EQ(0x00, tm_iid(t, 1, QUERY_TASK, 5, 4));
	ATF_CHECK_EQ(0x08, tm_iid(t, 1, QUERY_TASK, 0, 1));
	blk_done(blk_index(300), 0, 0);
	ATF_CHECK_EQ(0, ended(t, 2));
	ATF_CHECK_EQ(0x00, tm_answer(t, 0));
	/* The commands of initiator 0 go on. */
	do_blk(BLK_READ, 100, 1);
	do_blk(BLK_READ, 101, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	check_completed(t, 1, 0);
	check_unanswered(t, 3);
	check_unanswered(t, 4);
	ATF_CHECK_EQ(0, blk_npending());

	/* These two are for the commands of all initiators. */
	for (i = 0; i < nitems(all); i++) {
		t = new_initiators();
		t_tm_iid(t, 0, all[i], 1, 0);
		check_tm_waits(t, 0);
		blk_done(blk_index(300), 0, 0);
		check_tm_waits(t, 0);
		blk_done(blk_index(100), 0, 0);
		ATF_CHECK_EQ(0x00, tm_answer(t, 0));
		ATF_CHECK_EQ(0, ended(t, 0));
		ATF_CHECK_EQ(0, ended(t, 2));
		ATF_CHECK_EQ(0x1a, t_rd(t, 0x58));
		ATF_CHECK_EQ(0, blk_npending());
	}
}

/* All slots wait for the same command. */
ATF_TC_WITHOUT_HEAD(abort_twice);
ATF_TC_BODY(abort_twice, tc)
{
	struct tctx *t;
	int i;

	t = new_busy("/a.img");
	for (i = 0; i < 8; i++)
		t_tm(t, i, canceling[i % nitems(canceling)], 0, 0);
	for (i = 0; i < 8; i++)
		check_tm_waits(t, i);
	ATF_CHECK_EQ(0, t_irqs(t));
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	for (i = 0; i < 8; i++)
		ATF_CHECK_EQ(0x00, tm_answer(t, i));
	ATF_CHECK_EQ(1 + 8, t_irqs(t));
	check_unanswered(t, 1);

	/* All slots can be used again. */
	for (i = 0; i < 8; i++)
		ATF_CHECK_EQ(0x00, tm(t, i, ABORT_TASK, 0, 0));
	ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
}

/* A command that comes after the request is not its target. */
ATF_TC_WITHOUT_HEAD(abort_later_commands);
ATF_TC_BODY(abort_later_commands, tc)
{
	struct tctx *t;
	size_t i;

	t = new_busy("/a.img");
	put_read(t, 2, 500, 1);
	set_tag(t, 2, 0);
	put_read(t, 3, 600, 1);
	set_tag(t, 3, 0);
	for (i = 0; i < nitems(canceling); i++) {
		/* Slot 0 runs, slot 2 comes while the request waits. */
		if (i != 0)
			ring(t, 1);
		t_tm(t, 0, canceling[i], 0, 0);
		ring(t, 1u << 2);
		ATF_REQUIRE_EQ(2, blk_npending());
		check_tm_waits(t, 0);
		blk_done(blk_index(100), 0, 0);
		ATF_CHECK_EQ(0, ended(t, 0));
		ATF_CHECK_EQ(0x00, tm_answer(t, 0));
		check_unanswered(t, 2);
		(void)test_unit_ready(t, 0);

		/* Slot 2 is a target of the next one, slot 3 is not. */
		t_tm(t, 0, canceling[i], 0, 0);
		ring(t, 1u << 3);
		check_tm_waits(t, 0);
		blk_done(blk_index(500), 0, 0);
		check_completed(t, 2, 0);
		ATF_CHECK_EQ(0x00, tm_answer(t, 0));
		check_unanswered(t, 3);
		blk_done(blk_index(600), 0, 0);
		check_completed(t, 3, 0);
		if (i == 0) {
			do_blk(BLK_READ, 101, 1);
			ATF_CHECK_EQ(0, ended(t, 1));
		}
		ATF_REQUIRE_EQ(0, blk_npending());
	}
}

/* The same for an UNMAP, which has several requests too */
ATF_TC_WITHOUT_HEAD(abort_unmap);
ATF_TC_BODY(abort_unmap, tc)
{
	struct tctx *t;
	size_t i;

	t = new_unmap();
	for (i = 0; i < nitems(canceling); i++) {
		put_unmap(t, 0, 0, 20000);
		ring(t, 1);
		do_blk(BLK_DELETE, 0, 8192);
		t_tm(t, 0, canceling[i], 0, 0);
		do_blk(BLK_DELETE, 8192, 8192);
		check_unanswered(t, 0);
		check_tm_waits(t, 0);
		do_blk(BLK_DELETE, 16384, 3616);
		ATF_CHECK_EQ(0, ended(t, 0));
		check_residual_of(t, 0, 0, 0);
		ATF_CHECK_EQ(0x00, tm_answer(t, 0));
		ATF_CHECK_EQ(0, blk_npending());
	}
}

/* A command with several requests to block_if runs to its end. */
ATF_TC_WITHOUT_HEAD(abort_split);
ATF_TC_BODY(abort_split, tc)
{
	struct tctx *t;
	size_t i;

	t = new_ready("/a.img");
	for (i = 0; i < nitems(canceling); i++) {
		t_cdb(t, 0, 0, CDB10(0x2a, FUA, 1000, 300), T_OUT, T_DATA,
		    300 * BLOCK);
		t_prdt(t, 0, 300, T_DATA, BLOCK, BLOCK);
		ring(t, 1);
		check_blk(0, BLK_WRITE, 1000, 128);
		t_tm(t, 0, canceling[i], 0, 0);
		do_blk(BLK_WRITE, 1000, 128);
		check_tm_waits(t, 0);
		do_blk(BLK_WRITE, 1128, 128);
		do_blk(BLK_WRITE, 1256, 44);
		check_unanswered(t, 0);
		check_tm_waits(t, 0);
		do_flush();
		ATF_CHECK_EQ(0, ended(t, 0));
		check_residual_of(t, 0, 0, 0);
		ATF_CHECK_EQ(0x00, tm_answer(t, 0));
		ATF_CHECK_EQ(0, blk_npending());
	}
}

/* Commands can start that waited for the one that is removed. */
ATF_TC_WITHOUT_HEAD(abort_starts_others);
ATF_TC_BODY(abort_starts_others, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	put_read(t, 0, 100, 1);
	put_read(t, 1, 200, 1);
	set_attr(t, 1, ORDERED);
	put_read(t, 2, 300, 1);
	put_test_unit_ready(t, 3);
	ring(t, 0x0f);
	ATF_REQUIRE_EQ(1, blk_npending());
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 1));
	ATF_REQUIRE_EQ(2, blk_npending());
	check_blk(1, BLK_READ, 300, 1);
	ATF_CHECK_EQ(0, ended(t, 3));

	/* A Head of Queue command that is held stops all Simple ones. */
	put_read(t, 4, 101, 1);
	set_attr(t, 4, HEAD);
	put_read(t, 6, 400, 1);
	ring(t, 0x50);
	ATF_REQUIRE_EQ(2, blk_npending());
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 4));
	ATF_REQUIRE_EQ(3, blk_npending());
	check_blk(2, BLK_READ, 400, 1);
	while (blk_npending() > 0)
		blk_done(0, 0, 0);
	/* The removed ones do not count: an Ordered command can start. */
	put_read(t, 7, 700, 1);
	set_attr(t, 7, ORDERED);
	ring(t, 1u << 7);
	do_blk(BLK_READ, 700, 1);
	ATF_CHECK_EQ(0, ended(t, 7));
	ATF_CHECK_EQ(0x12, t_rd(t, 0x58));
}

/* What the other vCPU sends, one after another from slot 1 on */
struct vcpu_tms {
	struct tctx	*t;
	uint8_t		func[2];
	uint8_t		tag[2];
	int		n;
};

static void *
send_tms(void *arg)
{
	struct vcpu_tms *tms = arg;
	int i;

	for (i = 0; i < tms->n; i++)
		t_tm(tms->t, 1 + i, tms->func[i], 0, tms->tag[i]);
	return (NULL);
}

static void
abort_while_writing(void *arg)
{
	struct vcpu_tms *tms = arg;

	/* The response of slot 0 is not written yet. */
	run_on_other_vcpu(send_tms, tms);
	check_unanswered(tms->t, 0);
	check_tm_waits(tms->t, 1);
	/* The command is not gone before the guest has its response. */
	check_tm_waits(tms->t, 2);
}

static void
abort_while_returning(void *arg)
{
	struct vcpu_tms *tms = arg;
	struct tctx *t = tms->t;

	/*
	 * The guest can see the response of slot 0 and use the slot again, for
	 * a command with the same tag.
	 */
	ATF_CHECK_EQ(0, ended(t, 0));
	run_on_other_vcpu(send_tms, tms);
	put_read(t, 0, 700, 1);
	ring(t, 1);
	check_unanswered(t, 0);
	check_tm_waits(t, 1);
	check_tm_waits(t, 2);
	/* A query that comes now is for the new command. */
	ATF_CHECK_EQ(0x08, tm(t, 3, QUERY_TASK, 0, 0));
	ATF_CHECK_EQ(0x08, tm(t, 3, QUERY_TASK_SET, 0, 0));
}

/* Requests that come between the end of their target and the response */
ATF_TC_WITHOUT_HEAD(abort_while_ending);
ATF_TC_BODY(abort_while_ending, tc)
{
	struct vcpu_tms tms;
	struct tctx *t;
	size_t i;

	t = new_ready("/a.img");
	for (i = 0; i < nitems(canceling); i++) {
		tms = (struct vcpu_tms){ .t = t, .n = 2,
		    .func = { canceling[i], i % 2 == 0 ? QUERY_TASK :
		    QUERY_TASK_SET } };
		put_read(t, 0, 100, 1);
		ring(t, 1);
		t_on_map(abort_while_writing, &tms);
		do_blk(BLK_READ, 100, 1);
		ATF_CHECK_EQ(0, ended(t, 0));
		ATF_CHECK_EQ(0x00, tm_answer(t, 1));
		ATF_CHECK_EQ(0x00, tm_answer(t, 2));
		(void)test_unit_ready(t, 0);

		ring(t, 1);
		t_on_done(abort_while_returning, &tms);
		blk_done(0, 0, 0);
		ATF_CHECK_EQ(0x00, tm_answer(t, 1));
		ATF_CHECK_EQ(0x00, tm_answer(t, 2));
		/* The new command in slot 0 is not aborted. */
		check_unanswered(t, 0);
		do_blk(BLK_READ, 700, 1);
		ATF_CHECK_EQ(0, ended(t, 0));
		(void)test_unit_ready(t, 0);
	}
}

static void *
send_initiator_tms(void *arg)
{
	struct tctx *t = arg;

	/* For the command that is ending, then for another initiator */
	t_tm_iid(t, 1, ABORT_TASK, 5, 0);
	t_tm_iid(t, 2, ABORT_TASK_SET, 5, 0);
	t_tm_iid(t, 3, QUERY_TASK, 5, 0);
	t_tm_iid(t, 4, ABORT_TASK, 0, 0);
	t_tm_iid(t, 5, ABORT_TASK_SET, 0, 0);
	t_tm_iid(t, 6, QUERY_TASK, 0, 0);
	return (NULL);
}

static void
abort_initiators(void *arg)
{
	struct tctx *t = arg;
	int slot;

	run_on_other_vcpu(send_initiator_tms, t);
	for (slot = 1; slot < 4; slot++)
		check_tm_waits(t, slot);
	for (; slot < 7; slot++)
		ATF_CHECK_EQ(0x00, tm_answer(t, slot));
}

/* As abort_while_ending, for a command that has an Initiator ID */
ATF_TC_WITHOUT_HEAD(tm_initiators_ending);
ATF_TC_BODY(tm_initiators_ending, tc)
{
	struct tctx *t;
	int slot;

	t = new_ready("/a.img");
	put_read(t, 0, 100, 1);
	set_iid(t, 0, 5);
	ring(t, 1);
	t_on_map(abort_initiators, t);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	for (slot = 1; slot < 4; slot++)
		ATF_CHECK_EQ(0x00, tm_answer(t, slot));

	ring(t, 1);
	t_on_done(abort_initiators, t);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	for (slot = 1; slot < 4; slot++)
		ATF_CHECK_EQ(0x00, tm_answer(t, slot));
}

static void
abort_while_removing(void *arg)
{
	struct vcpu_tms *tms = arg;

	/* Slot 1 is being removed.  Any thread may remove slot 4 next. */
	run_on_other_vcpu(send_tms, tms);
	check_tm_waits(tms->t, 0);
	check_tm_waits(tms->t, 1);
	check_tm_waits(tms->t, 2);
}

/* An abort of commands that another vCPU is removing */
ATF_TC_WITHOUT_HEAD(abort_while_aborting);
ATF_TC_BODY(abort_while_aborting, tc)
{
	static const uint8_t first[] = { ABORT_TASK, LUN_RESET };
	struct vcpu_tms tms;
	struct tctx *t;
	size_t i;

	for (i = 0; i < nitems(first); i++) {
		t = new_ready("/a.img");
		put_read(t, 0, 100, 1);
		put_read(t, 1, 101, 1);
		put_read(t, 4, 400, 1);
		set_attr(t, 4, ORDERED);
		set_tag(t, 4, 1);
		ring(t, 0x13);
		ATF_REQUIRE_EQ(1, blk_npending());

		tms = (struct vcpu_tms){ .t = t, .n = 2,
		    .func = { ABORT_TASK, QUERY_TASK }, .tag = { 1, 1 } };
		t_on_done(abort_while_removing, &tms);
		t_tm(t, 0, first[i], 0, 1);
		ATF_CHECK_EQ(0x00, tm_answer(t, 1));
		ATF_CHECK_EQ(0x00, tm_answer(t, 2));
		/* The reset waits for slot 0 too. */
		if (first[i] == LUN_RESET)
			check_tm_waits(t, 0);
		else
			ATF_CHECK_EQ(0x00, tm_answer(t, 0));
		do_blk(BLK_READ, 100, 1);
		ATF_CHECK_EQ(0, ended(t, 0));
		ATF_CHECK_EQ(0x00, tm_answer(t, 0));
		check_unanswered(t, 1);
		check_unanswered(t, 4);
		ATF_CHECK_EQ(0, blk_npending());
	}
}

static void
query_while_removing(void *arg)
{
	struct vcpu_tms *tms = arg;

	/* Slot 1 is being removed.  Slot 4 is next. */
	run_on_other_vcpu(send_tms, tms);
	check_tm_waits(tms->t, 1);
	/* These two do not have to wait. */
	ATF_CHECK_EQ(0x00, tm(tms->t, 2, QUERY_TASK, 0, 5));
	ATF_CHECK_EQ(0x08, tm(tms->t, 2, QUERY_TASK, 0, 0));
}

/* A query for a command that is removed, but not completed yet */
ATF_TC_WITHOUT_HEAD(query_while_aborting);
ATF_TC_BODY(query_while_aborting, tc)
{
	struct vcpu_tms tms;
	struct tctx *t;

	t = new_busy("/a.img");
	put_read(t, 4, 101, 1);
	ring(t, 0x10);
	tms = (struct vcpu_tms){ .t = t, .n = 1, .func = { QUERY_TASK },
	    .tag = { 4 } };
	t_on_done(query_while_removing, &tms);
	t_tm(t, 0, ABORT_TASK_SET, 0, 0);
	/* The query does not wait for slot 0, as the other request does. */
	ATF_CHECK_EQ(0x00, tm_answer(t, 1));
	check_tm_waits(t, 0);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0x00, tm_answer(t, 0));
	ATF_CHECK_EQ(0x12, t_rd(t, 0x58));
}

static void
end_running(void *arg)
{
	struct tctx *t = arg;

	/* Slot 5 is still to be removed.  The end of slot 0 changes nothing. */
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 0));
	check_tm_waits(t, 0);
	check_tm_waits(t, 1);
}

static void
abort_the_last(void *arg)
{
	struct vcpu_tms *tms = arg;

	/* Slot 1 is being removed.  The other vCPU goes on with slot 4. */
	t_on_done(end_running, tms->t);
	run_on_other_vcpu(send_tms, tms);
	check_tm_waits(tms->t, 0);
	ATF_CHECK_EQ(0x00, tm_answer(tms->t, 1));
}

/* A command ends while others are removed, but not completed yet. */
ATF_TC_WITHOUT_HEAD(end_while_aborting);
ATF_TC_BODY(end_while_aborting, tc)
{
	struct vcpu_tms tms;
	struct tctx *t;

	t = new_busy("/a.img");
	put_read(t, 4, 101, 1);
	put_read(t, 5, 101, 1);
	ring(t, 0x30);
	ATF_REQUIRE_EQ(1, blk_npending());
	tms = (struct vcpu_tms){ .t = t, .n = 1, .func = { ABORT_TASK },
	    .tag = { 5 } };
	t_on_done(abort_the_last, &tms);
	t_tm(t, 0, ABORT_TASK_SET, 0, 0);
	ATF_CHECK_EQ(0x00, tm_answer(t, 0));
	ATF_CHECK_EQ(0x32, t_rd(t, 0x58));
	ATF_CHECK_EQ(0, blk_npending());
}

static void
note_map(void *arg)
{

	*(bool *)arg = true;
}

struct watched_reset {
	struct tctx	*t;
	bool		mapped;		/* guest memory, after the reset */
};

static void
reset_and_watch(void *arg)
{
	struct watched_reset *reset = arg;

	reset_on_other_vcpu(reset->t);
	t_on_map(note_map, &reset->mapped);
}

/* A reset while requests wait for their answer, or are fetched */
ATF_TC_WITHOUT_HEAD(tm_hce_reset);
ATF_TC_BODY(tm_hce_reset, tc)
{
	struct ufshci_utp_task_mgmt_req_desc saved[8];
	struct watched_reset reset;
	struct tctx *t;

	t = new_busy("/a.img");
	t_tm(t, 0, ABORT_TASK, 0, 0);
	t_tm(t, 5, LUN_RESET, 0, 0);
	memcpy(saved, t_utmrd(t, 0), sizeof(saved));
	(void)start_reset(t);
	ATF_CHECK_EQ(0, t_rd(t, 0x78));
	/* A slot whose old request still waits takes no new one. */
	ring_tm(t, 0x21);
	ATF_CHECK_EQ(0, t_rd(t, 0x78));
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, memcmp(saved, t_utmrd(t, 0), sizeof(saved)));
	check_after_reset(t);
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 0));
	ATF_CHECK_EQ(0x00, tm(t, 5, LUN_RESET, 0, 0));
	t_wr(t, 0x20, UTMRCS);
	(void)t_irqs(t);

	/* The reset drops the one that is fetched and those after it. */
	t_tm_put(t, 0, ABORT_TASK, 0, 0);
	t_tm_put(t, 1, ABORT_TASK, 0, 0);
	reset = (struct watched_reset){ .t = t };
	t_on_map(reset_and_watch, &reset);
	ring_tm(t, 0x3);
	ATF_CHECK(!reset.mapped);
	t_on_map(NULL, NULL);
	ATF_CHECK_EQ(-1, tm_service(t, 0));
	ATF_CHECK_EQ(-1, tm_service(t, 1));
	ATF_CHECK_EQ(0, t_rd(t, 0x78));
	check_after_reset(t);

	/* A bad address from before the reset is not a new bus error. */
	t_wr(t, 0x70, 0x40000000);			/* UTMRLBA */
	t_on_map(reset_on_other_vcpu, t);
	ring_tm(t, 0x1);
	ATF_CHECK_EQ(0, t_rd(t, 0x78));
	check_after_reset(t);
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 0));
	ATF_CHECK_EQ(0x00, tm(t, 1, ABORT_TASK, 0, 0));
}

/* UFSHCI 5.5.5 and 8.2.1 */
ATF_TC_WITHOUT_HEAD(tm_bus_error);
ATF_TC_BODY(tm_bus_error, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	t_tm(t, 3, ABORT_TASK, 0, 0);
	t_wr(t, 0x70, 0x40000000);			/* UTMRLBA */
	ring_tm(t, 1);
	ATF_CHECK_EQ(1u << 17, t_rd(t, 0x20));		/* SBFES */
	ATF_CHECK_EQ(1, t_irqs(t));
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	ATF_CHECK_EQ(0, t_rd(t, 0x80));
	ATF_CHECK_EQ(0x9, t_rd(t, 0x30));		/* lists not ready */
	ATF_CHECK_EQ(0x9, t_rd(t, 0x78));
	t_wr(t, 0x70, 0x2000);
	t_wr(t, 0x80, 1);
	t_tm(t, 1, ABORT_TASK, 0, 0);
	ATF_CHECK_EQ(0x9, t_rd(t, 0x78));
	ATF_CHECK_EQ(-1, tm_service(t, 1));

	/* An accepted request is still completed. */
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0x00, tm_answer(t, 3));
	ATF_CHECK_EQ(1, t_rd(t, 0x78));
	do_blk(BLK_READ, 101, 1);

	t_wr(t, 0x34, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x78));
	t_up(t);
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 0));
	t_wr(t, 0x20, 0xffffffff);

	/* An address that needs 64 bits */
	t_wr(t, 0x74, 2);
	t_tm(t, 0, ABORT_TASK, 0, 0);
	ATF_CHECK_EQ(1u << 17, t_rd(t, 0x20));
	ATF_CHECK_EQ(1, t_rd(t, 0x78));
	ATF_CHECK_EQ(-1, tm_service(t, 0));
}

/*
 * Cleared slots, stopped lists and resets.  UFSHCI sections 5.3.5, 5.4.4,
 * 5.4.5, 5.5.4 and 5.5.5, UFS 2.2 sections 7.1.3 and 7.1.5.
 */

/* Checks that slot is free although its command has no answer. */
static void
check_cleared(struct tctx *t, int slot)
{

	ATF_CHECK_EQ(0x0f, t_utrd(t, slot)->overall_command_status);
	ATF_CHECK_EQ(0, t_resp(t, slot)[0]);
	ATF_CHECK_EQ(0, t_rd(t, 0x58) & (1u << slot));
	ATF_CHECK_EQ(1u << slot, t_rd(t, 0x64) & (1u << slot));
	t_wr(t, 0x64, 1u << slot);
}

static void
clear_slots(struct tctx *t, uint32_t slots)
{

	t_wr(t, 0x5c, ~slots);
}

/* Checks that there was no interrupt and no reason for one. */
static void
check_quiet(struct tctx *t)
{

	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_irqs(t));
}

/* A read of 300 blocks, which needs three requests to block_if */
static void
put_split(struct tctx *t, int slot)
{

	put_read(t, slot, 1000, 300);
	t_prdt(t, slot, 300, T_DATA, BLOCK, BLOCK);
}

ATF_TC_WITHOUT_HEAD(utrlclr_after_abort);
ATF_TC_BODY(utrlclr_after_abort, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 1));
	check_unanswered(t, 1);
	t_wr(t, 0x20, UTMRCS);
	(void)t_irqs(t);
	clear_slots(t, 1u << 1);
	ATF_CHECK_EQ(1, t_rd(t, 0x58));
	ATF_CHECK_EQ(2, t_rd(t, 0x64) & 2);
	ATF_CHECK_EQ(0, t_rd(t, 0x5c));			/* write only */
	check_quiet(t);
	check_cleared(t, 1);

	/* The slot can be used again. */
	put_read(t, 1, 500, 1);
	ring(t, 1u << 1);
	ATF_REQUIRE_EQ(2, blk_npending());
	blk_done(1, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 1));
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
}

ATF_TC_WITHOUT_HEAD(utrlclr_queued);
ATF_TC_BODY(utrlclr_queued, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	clear_slots(t, 1u << 1);
	check_cleared(t, 1);
	check_quiet(t);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(0, blk_npending());
	ATF_CHECK_EQ(0, blk_count());

	/* Commands start that waited for the one that is gone. */
	put_read(t, 1, 200, 1);
	set_attr(t, 1, ORDERED);
	put_read(t, 2, 300, 1);
	ring(t, 0x7);
	ATF_REQUIRE_EQ(1, blk_npending());
	clear_slots(t, 1u << 1);
	check_cleared(t, 1);
	ATF_REQUIRE_EQ(2, blk_npending());
	check_blk(1, BLK_READ, 300, 1);

	/* An abort that waits for a running command does not wait longer. */
	put_read(t, 4, 101, 1);
	ring(t, 1u << 4);
	t_tm(t, 0, ABORT_TASK, 0, 2);
	clear_slots(t, 1u << 4);
	check_cleared(t, 4);
	check_tm_waits(t, 0);
	blk_done(1, 0, 0);
	ATF_CHECK_EQ(0x00, tm_answer(t, 0));
	do_blk(BLK_READ, 100, 1);

	/* The last LU */
	t = new_ready("/a.img,lun.7.path=/b.img");
	put10(t, 0, 7, 0x28, 100, 1);
	put10(t, 1, 7, 0x28, 101, 1);
	ring(t, 0x3);
	ATF_REQUIRE_EQ(1, blk_npending());
	clear_slots(t, 1u << 1);
	check_cleared(t, 1);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, blk_npending());
}

ATF_TC_WITHOUT_HEAD(utrlclr_running);
ATF_TC_BODY(utrlclr_running, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	clear_slots(t, 1u << 0);
	check_unanswered(t, 0);
	/* Neither a second write nor the doorbell changes that. */
	clear_slots(t, 1u << 0);
	ring(t, 1);
	check_unanswered(t, 0);
	ATF_CHECK_EQ(1, blk_npending());
	blk_done(0, 0, 0);
	check_cleared(t, 0);
	check_quiet(t);

	/* The other command goes on, and the slot can be used again. */
	do_blk(BLK_READ, 101, 1);
	ATF_CHECK_EQ(0, ended(t, 1));
	ring(t, 1);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));

	/* It ends the same way when its I/O fails. */
	ring(t, 1);
	clear_slots(t, 1);
	t_wr(t, 0x20, 1);
	(void)t_irqs(t);
	blk_done(0, EIO, 0);
	check_cleared(t, 0);
	check_quiet(t);
}

/* Bits that are 1, slots that are free, and a list that does not run */
ATF_TC_WITHOUT_HEAD(utrlclr_ignored);
ATF_TC_BODY(utrlclr_ignored, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	t_wr(t, 0x5c, 0xffffffff);
	check_unanswered(t, 0);
	check_unanswered(t, 1);
	/* Only a slot that had a command gets a notification. */
	t_wr(t, 0x5c, 0);
	ATF_CHECK_EQ(1, t_rd(t, 0x58));
	ATF_CHECK_EQ(2, t_rd(t, 0x64));
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(3, t_rd(t, 0x64));
	ATF_CHECK_EQ(0, blk_npending());

	/* After a bus error both lists are stopped, with some bits set. */
	t = new_busy("/a.img");
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 1));
	t_wr(t, 0x70, 0x40000000);			/* UTMRLBA */
	ring_tm(t, 1u << 2);
	ATF_REQUIRE_EQ(0, t_rd(t, 0x60));
	ATF_REQUIRE_EQ(0, t_rd(t, 0x80));
	t_wr(t, 0x5c, 0);
	t_wr(t, 0x7c, 0);
	ATF_CHECK_EQ(3, t_rd(t, 0x58));
	ATF_CHECK_EQ(4, t_rd(t, 0x78));
	ATF_CHECK_EQ(0, t_rd(t, 0x64));
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
}

/* UFSHCI 7.2.3: a cleared command is no completion. */
ATF_TC_WITHOUT_HEAD(utrlclr_aggregation);
ATF_TC_BODY(utrlclr_aggregation, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	do_blk(BLK_READ, 100, 1);
	do_blk(BLK_READ, 101, 1);
	t_utrd(t, 0)->interrupt = 0;
	ring(t, 0x3);
	t_wr(t, 0x64, 0x3);
	t_wr(t, 0x4c, 0x81010164);
	t_wr(t, 0x20, 1);
	(void)t_irqs(t);
	clear_slots(t, 0x3);
	do_blk(BLK_READ, 100, 1);
	check_cleared(t, 0);
	check_cleared(t, 1);
	check_ia(t, false, false);
	ATF_CHECK_EQ(0, timer_msecs());
	run_regular(t, 0);
	check_ia(t, true, true);
}

ATF_TC_WITHOUT_HEAD(utrlclr_split);
ATF_TC_BODY(utrlclr_split, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	put_split(t, 0);
	ring(t, 1);
	clear_slots(t, 1);
	do_blk(BLK_READ, 1000, 128);
	check_cleared(t, 0);
	ATF_CHECK_EQ(0, blk_npending());

	/* The same without the flush after a write */
	put_write(t, 0, 100, 1);
	set_attr(t, 0, ORDERED);
	ATF_REQUIRE_EQ(0, set_mode(t, 0, 0));
	ring(t, 1);
	clear_slots(t, 1);
	do_blk(BLK_WRITE, 100, 1);
	check_cleared(t, 0);
	ATF_CHECK_EQ(0, blk_npending());
	ATF_CHECK_EQ(0, test_unit_ready(t, 0));
}

static void *
clear_slot_0(void *arg)
{

	clear_slots(arg, 1);
	return (NULL);
}

static void
clear_while_writing(void *arg)
{

	/* The response of slot 0 is not written yet. */
	run_on_other_vcpu(clear_slot_0, arg);
	check_unanswered(arg, 0);
}

static void
clear_while_returning(void *arg)
{

	/* Slot 0 is free, so there is nothing to clear. */
	ATF_CHECK_EQ(0, ended(arg, 0));
	run_on_other_vcpu(clear_slot_0, arg);
	ATF_CHECK_EQ(0, t_rd(arg, 0x64));
}

static void *
abort_slot_1(void *arg)
{

	t_tm(arg, 0, ABORT_TASK, 0, 1);
	return (NULL);
}

static void
abort_while_clearing(void *arg)
{

	/* The device layer is not done with slot 1 yet. */
	run_on_other_vcpu(abort_slot_1, arg);
	check_tm_waits(arg, 0);
}

ATF_TC_WITHOUT_HEAD(utrlclr_while_ending);
ATF_TC_BODY(utrlclr_while_ending, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	t_wr(t, 0x20, 1);
	(void)t_irqs(t);
	put_read(t, 0, 100, 1);
	ring(t, 1);
	t_on_map(clear_while_writing, t);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(1, t_rd(t, 0x64));
	check_quiet(t);
	t_wr(t, 0x64, 1);

	ring(t, 1);
	t_on_done(clear_while_returning, t);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(1, t_irqs(t));

	/* An abort waits for a command that is removed from the queue. */
	put_read(t, 1, 101, 1);
	ring(t, 0x3);
	t_on_done(abort_while_clearing, t);
	clear_slots(t, 1u << 1);
	check_cleared(t, 1);
	ATF_CHECK_EQ(0x00, tm_answer(t, 0));
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
}

static void
reuse_slot_1(void *arg)
{
	struct tctx *t = arg;

	/* The command in slot 1 ends when it is its turn. */
	check_unanswered(t, 1);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	check_cleared(t, 1);
	ATF_CHECK_EQ(0, blk_npending());
	/* The new one in slot 1 waits too. */
	ring(t, 0x3);
}

/*
 * A slot is cleared, and before its command is removed from the queue, the
 * command ends and the slot gets a new one.
 */
ATF_TC_WITHOUT_HEAD(utrlclr_slot_reused);
ATF_TC_BODY(utrlclr_slot_reused, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	t_on_cancel(reuse_slot_1, t);
	clear_slots(t, 1u << 1);
	ATF_CHECK_EQ(1, blk_count());			/* the new slot 0 */
	check_unanswered(t, 0);
	check_unanswered(t, 1);
	do_blk(BLK_READ, 100, 1);
	do_blk(BLK_READ, 101, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(0, ended(t, 1));
}

static void *
abort_and_clear(void *arg)
{
	struct tctx *t = arg;

	/* No queue has the command. */
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 1));
	clear_slots(t, 1u << 1);
	check_unanswered(t, 1);
	/* The slot takes nothing new until the bit is 0. */
	t_ring(t, 1u << 1);
	return (NULL);
}

static void
abort_while_fetching(void *arg)
{

	run_on_other_vcpu(abort_and_clear, arg);
}

/* An abort overtakes a command that the controller still fetches. */
ATF_TC_WITHOUT_HEAD(utrlclr_not_queued);
ATF_TC_BODY(utrlclr_not_queued, tc)
{
	struct tctx *t;

	/* Alone, and behind a command that runs */
	t = new_ready("/a.img");
	put_read(t, 0, 100, 1);
	put_read(t, 1, 101, 1);
	t_on_map(abort_while_fetching, t);
	ring(t, 1u << 1);
	check_cleared(t, 1);
	ATF_CHECK_EQ(0, blk_npending());

	ring(t, 1);
	t_on_map(abort_while_fetching, t);
	ring(t, 1u << 1);
	check_unanswered(t, 1);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	check_cleared(t, 1);
	ATF_CHECK_EQ(0, blk_npending());

	/* A command that does no I/O, and a query */
	t_cdb(t, 1, 0, CDB(0x12, 0, 0, 0, 36), T_IN, DATA(1), 36);
	memset(t_mem(t, DATA(1)), T_FILL, 36);
	t_on_map(abort_while_fetching, t);
	ring(t, 1u << 1);
	check_cleared(t, 1);
	ATF_CHECK_EQ(T_FILL, *(uint8_t *)t_mem(t, DATA(1)));
	t_nop(t, 1);
	t_on_map(abort_while_fetching, t);
	ring(t, 1u << 1);
	check_cleared(t, 1);

	/* A bad address of a command that was given up is no bus error. */
	t_wr(t, 0x20, 0xffffffff);
	t_utrd(t, 1)->utp_command_descriptor_base_address = T_MEM_SIZE;
	t_on_map(abort_while_fetching, t);
	t_ring(t, 1u << 1);
	ATF_CHECK_EQ(UTMRCS, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(1, t_rd(t, 0x60));
}

static void *
clear_tms(void *arg)
{

	t_wr(arg, 0x7c, 0);
	return (NULL);
}

static void
clear_tms_while_fetching(void *arg)
{

	run_on_other_vcpu(clear_tms, arg);
}

/* UFSHCI 5.5.4 */
ATF_TC_WITHOUT_HEAD(utmrlclr);
ATF_TC_BODY(utmrlclr, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	t_tm(t, 0, ABORT_TASK, 0, 0);
	t_tm(t, 3, QUERY_TASK, 5, 0);
	t_tm(t, 7, LUN_RESET, 0, 0);
	ATF_CHECK_EQ(0x09, tm_answer(t, 3));
	t_wr(t, 0x20, UTMRCS);
	(void)t_irqs(t);
	t_wr(t, 0x7c, 0xffffffff);
	check_tm_waits(t, 0);
	check_tm_waits(t, 7);
	/* A request that runs keeps its bit, as a command does. */
	t_wr(t, 0x7c, ~(1u << 0 | 1u << 3 | 1u << 7));
	ATF_CHECK_EQ(0, t_rd(t, 0x7c));			/* write only */
	check_tm_waits(t, 0);
	check_tm_waits(t, 7);
	ring_tm(t, 1);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(-1, tm_service(t, 0));
	ATF_CHECK_EQ(-1, tm_service(t, 7));
	ATF_CHECK_EQ(0, t_utmrd(t, 0)->response_upiu[0]);
	ATF_CHECK_EQ(0, t_rd(t, 0x78));
	ATF_CHECK_EQ(1, t_rd(t, 0x20));
	ATF_CHECK_EQ(1, t_irqs(t));
	/* The clear of a slot has no effect on the device. */
	ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 0));
	ATF_CHECK_EQ(0x00, tm(t, 7, ABORT_TASK, 0, 0));

	/* A bad address of a request that was given up is no bus error. */
	t_wr(t, 0x20, 0xffffffff);
	t_wr(t, 0x70, 0x40000000);
	t_on_map(clear_tms_while_fetching, t);
	ring_tm(t, 1u << 2);
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, t_rd(t, 0x78));
	ATF_CHECK_EQ(1, t_rd(t, 0x80));
}

/* UFSHCI 5.4.3 and 5.4.5 */
ATF_TC_WITHOUT_HEAD(utrlrsr_stop);
ATF_TC_BODY(utrlrsr_stop, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	t_wr(t, 0x60, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	put_read(t, 2, 300, 1);
	ring(t, 1u << 2);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));			/* not accepted */
	ATF_CHECK_EQ(1, blk_npending());
	ATF_CHECK_EQ(0x0f, t_utrd(t, 0)->overall_command_status);
	ATF_CHECK_EQ(0, t_rd(t, 0x64));

	/* The list cannot run again before it has stopped, 5.3.4. */
	ATF_CHECK_EQ(0xd, t_rd(t, 0x30));		/* no UTRLRDY */
	t_wr(t, 0x60, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	t_ring(t, 0x7);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));

	/* Both accepted commands are answered. */
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, t_utrd(t, 0)->overall_command_status);
	ATF_CHECK_EQ(1, t_rd(t, 0x64));
	ATF_CHECK_EQ(1, t_rd(t, 0x20));
	ATF_CHECK_EQ(1, t_irqs(t));
	ATF_CHECK_EQ(0xd, t_rd(t, 0x30));
	t_wr(t, 0x60, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	do_blk(BLK_READ, 101, 1);
	ATF_CHECK_EQ(0, t_utrd(t, 1)->overall_command_status);
	ATF_CHECK_EQ(3, t_rd(t, 0x64));
	ATF_CHECK_EQ(1, t_irqs(t));
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));
	ATF_CHECK_EQ(0x0f, t_utrd(t, 2)->overall_command_status);

	/* The three slots work after a restart. */
	t_wr(t, 0x60, 1);
	ATF_CHECK_EQ(1, t_rd(t, 0x60));
	ATF_CHECK_EQ(0, t_rd(t, 0x64));
	ring(t, 0x7);
	ATF_CHECK_EQ(0x7, t_rd(t, 0x58));
	while (blk_npending() > 0)
		blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(0, ended(t, 1));
	ATF_CHECK_EQ(0, ended(t, 2));
}

/* Slots without a command that runs: aborted, cleared and idle ones */
ATF_TC_WITHOUT_HEAD(utrlrsr_stop_idle);
ATF_TC_BODY(utrlrsr_stop_idle, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 1));
	clear_slots(t, 1);
	t_wr(t, 0x20, 0xffffffff);
	(void)t_irqs(t);
	t_wr(t, 0x60, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x58));
	ATF_CHECK_EQ(0xd, t_rd(t, 0x30));
	/* A cleared command is not answered after a stop either. */
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0x0f, t_utrd(t, 0)->overall_command_status);
	ATF_CHECK_EQ(1, t_rd(t, 0x64));
	check_quiet(t);
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));

	t_wr(t, 0x60, 1);
	t_wr(t, 0x60, 0);
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));		/* nothing runs */
	t_wr(t, 0x60, 1);
	ATF_CHECK_EQ(1, t_rd(t, 0x60));
	ring(t, 0x3);
	do_blk(BLK_READ, 100, 1);
	do_blk(BLK_READ, 101, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(0, ended(t, 1));
}

/* UFSHCI 5.5.3 and 5.5.5 */
ATF_TC_WITHOUT_HEAD(utmrlrsr_stop);
ATF_TC_BODY(utmrlrsr_stop, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	t_tm(t, 0, ABORT_TASK, 0, 0);
	t_tm(t, 1, ABORT_TASK, 0, 0);
	t_wr(t, 0x7c, ~(1u << 1));
	t_wr(t, 0x80, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x80));
	ATF_CHECK_EQ(0, t_rd(t, 0x78));
	ATF_CHECK_EQ(0xb, t_rd(t, 0x30));		/* no UTMRLRDY */
	ATF_CHECK_EQ(-1, tm_service(t, 0));
	t_wr(t, 0x80, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x80));
	t_tm(t, 2, ABORT_TASK, 0, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x78));

	/* The transfer request list runs on. */
	ATF_CHECK_EQ(3, t_rd(t, 0x58));
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(0x00, tm_answer(t, 0));
	ATF_CHECK_EQ(-1, tm_service(t, 1));
	ATF_CHECK_EQ(-1, tm_service(t, 2));
	ATF_CHECK_EQ(1 | UTMRCS, t_rd(t, 0x20));
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));
	t_wr(t, 0x80, 1);
	ATF_CHECK_EQ(1, t_rd(t, 0x80));
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 0));
	ATF_CHECK_EQ(0x00, tm(t, 2, ABORT_TASK, 0, 0));
	do_blk(BLK_READ, 101, 1);
	ATF_CHECK_EQ(0, ended(t, 1));
}

/* UFSHCI 5.3.4: a list that runs is ready while it has a free slot. */
ATF_TC_WITHOUT_HEAD(ready_full_lists);
ATF_TC_BODY(ready_full_lists, tc)
{
	struct tctx *t;
	int slot;

	t = new_ready("/a.img");
	for (slot = 0; slot < 32; slot++)
		put_read(t, slot, 100 + 2 * slot, 1);
	ring(t, 0x7fffffff);
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));
	ring(t, 1u << 31);
	ATF_CHECK_EQ(0xffffffff, t_rd(t, 0x58));
	ATF_CHECK_EQ(0xd, t_rd(t, 0x30));		/* no UTRLRDY */
	ATF_CHECK_EQ(1, t_rd(t, 0x60));

	/* A slot is free when its command has ended or was cleared. */
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));
	ring(t, 1);
	ATF_CHECK_EQ(0xd, t_rd(t, 0x30));
	clear_slots(t, 1u << 31);
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));
	ring(t, 1u << 31);
	ATF_CHECK_EQ(0xd, t_rd(t, 0x30));
	clear_slots(t, 1u << 1);
	ATF_CHECK_EQ(0xd, t_rd(t, 0x30));		/* it runs */
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));
	ring(t, 1u << 1);

	/* An abort frees no slot. */
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 31));
	ATF_CHECK_EQ(0xd, t_rd(t, 0x30));
	clear_slots(t, 1u << 31);
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));

	/* The task management list is full while all requests wait. */
	ring(t, 1u << 31);
	for (slot = 0; slot < 7; slot++)
		t_tm(t, slot, ABORT_TASK, 0, 2);
	ATF_CHECK_EQ(0xd, t_rd(t, 0x30));
	t_tm(t, 7, ABORT_TASK, 0, 2);
	ATF_CHECK_EQ(0xff, t_rd(t, 0x78));
	ATF_CHECK_EQ(0x9, t_rd(t, 0x30));		/* no UTMRLRDY */
	ATF_CHECK_EQ(1, t_rd(t, 0x80));
	blk_done(blk_index(104), 0, 0);
	ATF_CHECK_EQ(0x00, tm_answer(t, 7));
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));

	/* A list that is stopped has no slot in use when nothing runs. */
	ring(t, 1u << 2);
	ATF_CHECK_EQ(0xd, t_rd(t, 0x30));
	t_wr(t, 0x60, 0);
	ATF_CHECK_EQ(0xd, t_rd(t, 0x30));
	while (blk_npending() > 0)
		blk_done(0, 0, 0);
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));
}

#define	NREGS	(sizeof(struct ufshci_registers) / 4)

static void
read_regs(struct tctx *t, uint32_t regs[NREGS])
{
	size_t i;

	for (i = 0; i < NREGS; i++)
		regs[i] = t_rd(t, i * 4);
}

/* Checks all registers against regs, but expects hce in HCE. */
static void
check_regs(struct tctx *t, const uint32_t regs[NREGS], uint32_t hce)
{
	uint32_t expected, value;
	size_t i;

	for (i = 0; i < NREGS; i++) {
		expected = i * 4 == 0x34 ? hce : regs[i];
		value = t_rd(t, i * 4);
		ATF_CHECK_EQ_MSG(expected, value, "register %#zx is %#x, "
		    "not %#x", i * 4, value, expected);
	}
}

/* Gives a value to every register that the guest can write. */
static void
write_regs(struct tctx *t)
{
	size_t i;

	for (i = 0; i < NREGS; i++)
		if (i * 4 != 0x34)
			t_wr(t, i * 4, 0xffffffff);
}

/* UFSHCI 5.3.5 */
ATF_TC_WITHOUT_HEAD(hce_idle);
ATF_TC_BODY(hce_idle, tc)
{
	uint32_t regs[NREGS];
	struct tctx *other, *t;

	other = new_busy("/b.img");
	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	read_regs(t, regs);
	t_up(t);
	t_nop(t, 0);
	t_ring(t, 1);
	check_completed(t, 0, 0);
	write_regs(t);
	(void)t_resets();
	t_wr(t, 0x34, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x34));
	check_regs(t, regs, 0);
	ATF_CHECK_EQ(1, t_resets());
	/* It is over: writing 0 again has no effect. */
	t_wr(t, 0x34, 0);
	ATF_CHECK_EQ(0, t_resets());

	/* Another device is not affected. */
	ATF_CHECK_EQ(1, t_rd(other, 0x34));
	do_blk(BLK_READ, 100, 1);
	do_blk(BLK_READ, 101, 1);
	ATF_CHECK_EQ(0, ended(other, 0));
	ATF_CHECK_EQ(0, ended(other, 1));
}

ATF_TC_WITHOUT_HEAD(hce_busy);
ATF_TC_BODY(hce_busy, tc)
{
	uint32_t regs[NREGS];
	struct tctx *t;

	t = t_new("/a.img");
	ATF_REQUIRE(t != NULL);
	read_regs(t, regs);
	t_up(t);
	(void)test_unit_ready(t, 0);
	put_read(t, 0, 100, 1);
	put_read(t, 1, 101, 1);
	ring(t, 0x3);
	(void)t_irqs(t);
	(void)t_resets();
	t_wr(t, 0x34, 0);
	ATF_CHECK_EQ(1, t_rd(t, 0x34));
	t_wr(t, 0x34, 1);				/* ignored */
	ATF_CHECK_EQ(1, blk_npending());
	/* Only HCE shows that the reset is not complete. */
	check_regs(t, regs, 1);
	write_regs(t);
	check_regs(t, regs, 1);
	t_wr(t, 0x34, 0);
	check_regs(t, regs, 1);
	ATF_CHECK_EQ(0, t_resets());

	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x34));
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0x0f, t_utrd(t, 0)->overall_command_status);
	ATF_CHECK_EQ(0x0f, t_utrd(t, 1)->overall_command_status);
	ATF_CHECK_EQ(0, blk_npending());	/* the queued read is gone */
	ATF_CHECK_EQ(1, t_resets());
	check_regs(t, regs, 0);
	check_after_reset(t);
	ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
	ring(t, 0x3);
	do_blk(BLK_READ, 100, 1);
	do_blk(BLK_READ, 101, 1);
	ATF_CHECK_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(0, ended(t, 1));
}

/* All commands that run have to end, on all LUs. */
ATF_TC_WITHOUT_HEAD(hce_busy_lus);
ATF_TC_BODY(hce_busy_lus, tc)
{
	struct tctx *t;
	int i, n;

	t = new_ready("/a.img,lun.3.path=/b.img,lun.7.path=/c.img");
	for (i = 0; i < 24; i++)
		put10(t, i, i % 3 == 0 ? 0 : i % 3 == 1 ? 3 : 7,
		    i % 2 == 0 ? 0x28 : 0x2a, 100 + 10 * i, 1);
	/* Two more that wait, of the other task attributes */
	put10(t, 24, 3, 0x35, 0, 0);
	set_attr(t, 24, ORDERED);
	put10(t, 25, 7, 0x28, 1000, 1);
	set_attr(t, 25, HEAD);
	ring(t, 0x3ffffff);
	n = blk_npending();
	ATF_REQUIRE_EQ(24, n);
	(void)start_reset(t);
	(void)t_irqs(t);
	for (; n > 0; n--) {
		ATF_REQUIRE_EQ(n, blk_npending());
		ATF_CHECK_EQ(1, t_rd(t, 0x34));
		/* An I/O error changes nothing. */
		blk_done(n / 2, n % 5 == 0 ? EIO : 0, 0);
	}
	ATF_CHECK_EQ(0, t_rd(t, 0x34));
	for (i = 0; i < 26; i++)
		ATF_CHECK_EQ(0x0f, t_utrd(t, i)->overall_command_status);
	check_after_reset(t);
}

ATF_TC_WITHOUT_HEAD(hce_split);
ATF_TC_BODY(hce_split, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	put_split(t, 0);
	ring(t, 1);
	(void)start_reset(t);
	(void)t_irqs(t);
	do_blk(BLK_READ, 1000, 128);
	ATF_CHECK_EQ(0, blk_npending());
	ATF_CHECK_EQ(0x0f, t_utrd(t, 0)->overall_command_status);
	check_after_reset(t);

	/* Between the data and the flush of a write */
	ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
	t_cdb(t, 0, 0, CDB10(0x2a, FUA, 100, 1), T_OUT, DATA(0), BLOCK);
	ring(t, 1);
	(void)start_reset(t);
	(void)t_irqs(t);
	do_blk(BLK_WRITE, 100, 1);
	ATF_CHECK_EQ(0, blk_npending());
	check_after_reset(t);

	/* An error of block_if itself */
	ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
	put_split(t, 0);
	ring(t, 1);
	do_blk(BLK_READ, 1000, 128);
	(void)start_reset(t);
	(void)t_irqs(t);
	blk_done(0, EIO, 0);
	ATF_CHECK_EQ(0, blk_npending());
	check_after_reset(t);
}

/* UFSHCI 8.2.1 */
ATF_TC_WITHOUT_HEAD(hce_after_bus_error);
ATF_TC_BODY(hce_after_bus_error, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	t_nop(t, 2);
	t_utrd(t, 2)->utp_command_descriptor_base_address = T_MEM_SIZE;
	t_ring(t, 1u << 2);
	ATF_REQUIRE_EQ(1u << 17, t_rd(t, 0x20));
	ATF_REQUIRE_EQ(0, t_rd(t, 0x60));
	ATF_CHECK_EQ(0x9, t_rd(t, 0x30));

	/* The first step of the recovery leaves the lists stopped. */
	t_wr(t, 0x90, 0x15);
	ATF_CHECK_EQ(0x1, t_rd(t, 0x30));
	(void)start_reset(t);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x34));
	ATF_CHECK_EQ(0, t_rd(t, 0x20));

	/* The lists wait for the link. */
	t_wr(t, 0x34, 1);
	ATF_CHECK_EQ(0x8, t_rd(t, 0x30));
	t_wr(t, 0x60, 1);
	t_wr(t, 0x80, 1);
	ATF_CHECK_EQ(0, t_rd(t, 0x60));
	ATF_CHECK_EQ(0, t_rd(t, 0x80));
	t_wr(t, 0x34, 0);
	(void)t_irqs(t);
	check_after_reset(t);
	ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
	put_read(t, 2, 300, 1);
	ring(t, 1u << 2);
	do_blk(BLK_READ, 300, 1);
	ATF_CHECK_EQ(0, ended(t, 2));
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 0));
}

/* What was pending is gone at once, and nothing new comes. */
ATF_TC_WITHOUT_HEAD(hce_interrupts);
ATF_TC_BODY(hce_interrupts, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	t->pi->pi_msix.enabled = 0;
	t_wr(t, 0x4c, 0x81010264);
	run_regular(t, 5);
	ATF_REQUIRE_EQ(4, timer_msecs());
	t_uic(t, 0x01, 0x15a8u << 16, 0);
	t_wr(t, 0x24, 0x003f1fff);
	ATF_REQUIRE(t_lintr(t));

	(void)start_reset(t);
	ATF_CHECK(!t_lintr(t));
	ATF_CHECK_EQ(0, timer_msecs());
	t_wr(t, 0x24, 0x003f1fff);
	t_wr(t, 0x4c, 0x81010164);
	timer_fire_late();
	ATF_CHECK(!t_lintr(t));
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x34));
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	timer_fire_late();
	ATF_CHECK_EQ(0, t_rd(t, 0x20));
	ATF_CHECK_EQ(0, timer_msecs());
	ATF_CHECK(!t_lintr(t));
}

/* A reset while another thread writes a response, or has just done so */
ATF_TC_WITHOUT_HEAD(hce_while_ending);
ATF_TC_BODY(hce_while_ending, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	t_on_map(reset_on_other_vcpu, t);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, t_irqs(t));
	ATF_CHECK_EQ(0x0f, t_utrd(t, 1)->overall_command_status);
	ATF_CHECK_EQ(0, blk_npending());
	check_after_reset(t);

	/*
	 * No request is left, but the thread that ended the last one still
	 * has to start slot 1.
	 */
	ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
	t_wr(t, 0x20, 1);
	ring(t, 0x3);
	(void)t_irqs(t);
	t_on_done(reset_on_other_vcpu, t);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(1, t_irqs(t));
	ATF_CHECK_EQ(0, t_utrd(t, 0)->overall_command_status);
	ATF_CHECK_EQ(0x0f, t_utrd(t, 1)->overall_command_status);
	ATF_CHECK_EQ(0, blk_npending());
	check_after_reset(t);
}

static void
fail_when_mapped(void *arg __unused)
{

	atf_tc_fail_nonfatal("the controller fetches a dropped request");
}

static void
reset_before_next_slot(void *arg)
{

	reset_on_other_vcpu(arg);
	t_on_map(fail_when_mapped, NULL);
}

/* A reset while another vCPU sends a request that enters no queue */
ATF_TC_WITHOUT_HEAD(hce_during_query);
ATF_TC_BODY(hce_during_query, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	t_wr(t, 0x20, 1);
	(void)t_irqs(t);
	t_query(t, 3, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST,
	    UFSHCI_QUERY_OPCODE_WRITE_ATTRIBUTE, 0x03, 0, 0, 5);
	t_on_map(reset_on_other_vcpu, t);
	ring(t, 1u << 3);
	ATF_CHECK_EQ(0x0f, t_utrd(t, 3)->overall_command_status);
	check_after_reset(t);
	/* The device was reset after the query. */
	ATF_CHECK_EQ(0, read_attr(t, 0x03));

	/* The thread that ran it still has to start the next slot. */
	t_wr(t, 0x20, 1);
	(void)t_irqs(t);
	t_nop(t, 0);
	t_nop(t, 1);
	t_on_done(reset_before_next_slot, t);
	ring(t, 0x3);
	t_on_map(NULL, NULL);
	ATF_CHECK_EQ(0, t_utrd(t, 0)->overall_command_status);
	ATF_CHECK_EQ(0x0f, t_utrd(t, 1)->overall_command_status);
	ATF_CHECK_EQ(1, t_irqs(t));
	check_after_reset(t);
}

/* A command that enters its queue after the reset has emptied it */
ATF_TC_WITHOUT_HEAD(hce_late_command);
ATF_TC_BODY(hce_late_command, tc)
{
	struct tctx *t;

	t = new_ready("/a.img");
	t_wr(t, 0x20, 1);
	(void)t_irqs(t);
	put_read(t, 1, 101, 1);
	t_on_map(reset_on_other_vcpu, t);
	ring(t, 1u << 1);
	ATF_CHECK_EQ(0, blk_npending());
	check_after_reset(t);

	ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
	t_wr(t, 0x20, 1);
	(void)t_irqs(t);
	put_read(t, 0, 100, 1);
	set_attr(t, 1, ORDERED);
	ring(t, 1);
	t_on_map(reset_on_other_vcpu, t);
	ring(t, 1u << 1);
	ATF_CHECK_EQ(1, t_rd(t, 0x34));
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(0, blk_npending());
	ATF_CHECK_EQ(0x0f, t_utrd(t, 1)->overall_command_status);
	check_after_reset(t);
}

static void
start_two_resets(void *arg)
{

	run_on_other_vcpu(start_reset, arg);
	run_on_other_vcpu(start_reset, arg);
}

struct race {
	struct tctx		*t;
	pthread_barrier_t	start;
};

static void *
race_hce(void *arg)
{
	struct race *race = arg;

	pthread_barrier_wait(&race->start);
	t_wr(race->t, 0x34, 0);
	return (NULL);
}

/* Two vCPUs reset the controller.  It is reset once. */
ATF_TC_WITHOUT_HEAD(hce_twice);
ATF_TC_BODY(hce_twice, tc)
{
	struct race race;
	struct tctx *t;
	pthread_t vcpu;
	int i;

	t = new_busy("/a.img");
	(void)t_resets();
	start_two_resets(t);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(1, t_resets());
	check_after_reset(t);

	/* Both while the last command ends */
	ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
	t_wr(t, 0x20, 1);
	ring(t, 0x1);
	(void)t_irqs(t);
	t_on_done(start_two_resets, t);
	do_blk(BLK_READ, 100, 1);
	ATF_CHECK_EQ(1, t_resets());
	(void)t_irqs(t);
	check_after_reset(t);

	race.t = t;
	ATF_REQUIRE_EQ(0, pthread_barrier_init(&race.start, NULL, 2));
	for (i = 0; i < 200; i++) {
		ATF_REQUIRE_EQ(0, pthread_create(&vcpu, NULL, race_hce,
		    &race));
		(void)race_hce(&race);
		ATF_REQUIRE_EQ(0, pthread_join(vcpu, NULL));
		ATF_REQUIRE_EQ(0, t_rd(t, 0x34));
		ATF_REQUIRE_EQ(1, t_resets());
		t_up(t);
	}
}

/* Sets saved and current mode pages.  See set_mode(). */
static uint32_t
set_saved_mode(struct tctx *t, uint8_t wce)
{
	uint8_t list[MODE_LEN];

	memcpy(list, mode_sense(t, 0), sizeof(list));
	list[MODE_CACHE + 2] = wce;
	return (scsi_out(t, 0, CDB(0x55, 0x11, 0, 0, 0, 0, 0, 0, MODE_LEN),
	    list, MODE_LEN));
}

/* The UIC commands that reset the device: DME_RESET, DME_ENDPOINTRESET */
static const uint8_t uic_resets[] = { 0x14, 0x15 };

/* What such a command sets in IS: UCCS, and for 15h ULLS and ULSS */
static uint32_t
uic_reset_status(uint8_t op)
{

	return (op == 0x15 ? 1u << 10 | 1u << 8 | 1u << 7 : 1u << 10);
}

/* Checks that such a command is complete, and starts the link again. */
static void
end_uic_reset(struct tctx *t, uint8_t op)
{

	ATF_CHECK_EQ(uic_reset_status(op), t_rd(t, 0x20));
	ATF_CHECK_EQ(1, t_rd(t, 0x34));
	ATF_CHECK_EQ(0x8, t_rd(t, 0x30));		/* only UCRDY */
	ATF_CHECK_EQ(0, t_uic(t, 0x16, 0, 0));
	ATF_CHECK_EQ(0x1, t_rd(t, 0x30) & 0x1);
	t_wr(t, 0x20, 0xffffffff);
}

static const uint8_t reset_luns[] = { 0, 3, 0x81, 0xb0, 0xc4, 0xd0 };

/* Changes what a reset restores, and what it keeps, UFS 2.2 table 7-3. */
static void
change_device(struct tctx *t)
{
	size_t i;

	for (i = 0; i < nitems(reset_luns); i++)
		(void)take_ua(t, reset_luns[i]);
	ATF_CHECK_EQ(0, write_attr(t, 0x0a, 2));	/* bRefClkFreq */
	ATF_CHECK_EQ(0, write_attr(t, 0x03, 5));	/* bActiveICCLevel */
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_CLEAR_FLAG, 0x04));
	ATF_CHECK_EQ(0, write_flag(t, UFSHCI_QUERY_OPCODE_SET_FLAG, 0x08));
	/* The saved mode pages have WCE = 0, the current ones RCD = 1. */
	ATF_REQUIRE_EQ(0, set_saved_mode(t, 0));
	ATF_REQUIRE_EQ(0, set_mode(t, RCD, 0));
}

/* Checks a device after change_device() and a reset. */
static void
check_device(struct tctx *t, uint8_t removal)
{
	size_t i;

	for (i = 0; i < nitems(reset_luns); i++) {
		ATF_CHECK_EQ_MSG(UA_RESET, take_ua(t, reset_luns[i]), "LUN %#x",
		    reset_luns[i]);
		ATF_CHECK_EQ(0, take_ua(t, reset_luns[i]));
	}
	ATF_CHECK_EQ(2, read_attr(t, 0x0a));
	ATF_CHECK_EQ(0, read_attr(t, 0x03));
	ATF_CHECK_EQ(1, read_flag(t, 0x04));
	ATF_CHECK_EQ(removal, read_flag(t, 0x08));
	ATF_CHECK_EQ(0x11, read_attr(t, 0x02));
	ATF_CHECK_EQ(0, mode_sense(t, 0)[MODE_CACHE + 2] & (WCE | RCD));
}

/* UFS 2.2 tables 7-2 and 7-3, for HCE and for the UIC commands */
ATF_TC_WITHOUT_HEAD(reset_attributes);
ATF_TC_BODY(reset_attributes, tc)
{
	struct tctx *t;
	size_t i;

	t = new_running("/a.img,lun.3.path=/b.img");
	change_device(t);
	ufs_dev_set_power_mode(t_dev(), 0x22);
	t_wr(t, 0x34, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x34));
	t_up(t);
	check_device(t, 1);

	for (i = 0; i < nitems(uic_resets); i++) {
		change_device(t);
		ufs_dev_set_power_mode(t_dev(), 0x22);
		t_wr(t, 0x20, 0xffffffff);
		t_wr(t, 0x90, uic_resets[i]);
		end_uic_reset(t, uic_resets[i]);
		/* Only an EndPointReset ends the resource removal. */
		check_device(t, uic_resets[i] != 0x15);
	}
}

ATF_TC_WITHOUT_HEAD(tm_pending_reset);
ATF_TC_BODY(tm_pending_reset, tc)
{
	struct tctx *t;

	t = new_busy("/a.img");
	t_tm(t, 0, ABORT_TASK, 0, 0);
	check_tm_waits(t, 0);
	(void)start_reset(t);
	ATF_CHECK_EQ(-1, tm_service(t, 0));
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(-1, tm_service(t, 0));
	ATF_CHECK_EQ(0, t_utmrd(t, 0)->response_upiu[0]);
	check_after_reset(t);
	ATF_CHECK_EQ(-1, tm_service(t, 0));

	/* A slot that was cleared, and a list that was stopped */
	ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
	ring(t, 0x3);
	t_tm(t, 0, ABORT_TASK, 0, 0);
	t_wr(t, 0x7c, 0);
	clear_slots(t, 1);
	t_wr(t, 0x60, 0);
	t_wr(t, 0x80, 0);
	(void)start_reset(t);
	(void)t_irqs(t);
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(-1, tm_service(t, 0));
	ATF_CHECK_EQ(0, t_rd(t, 0x64));
	check_after_reset(t);
	ATF_CHECK_EQ(0, blk_npending());
}

/*
 * A reset comes while an abort is fetched.  The abort must not remove a command
 * of the new session that has the same tag.
 */
ATF_TC_WITHOUT_HEAD(hce_old_abort);
ATF_TC_BODY(hce_old_abort, tc)
{
	struct tctx *t;
	size_t i;

	for (i = 0; i < nitems(canceling); i++) {
		t = new_ready("/a.img");
		t_wr(t, 0x20, 1);
		(void)t_irqs(t);
		put_read(t, 0, 100, 1);
		put_read(t, 1, 101, 1);
		t_tm_put(t, 0, canceling[i], 0, 1);
		/* HCE must read 1 until the abort is over. */
		t_on_map(reset_on_other_vcpu, t);
		ring_tm(t, 1);
		check_after_reset(t);
		(void)test_unit_ready(t, 0);
		ring(t, 0x3);
		check_unanswered(t, 1);
		do_blk(BLK_READ, 100, 1);
		do_blk(BLK_READ, 101, 1);
		ATF_CHECK_EQ(0, ended(t, 0));
		ATF_CHECK_EQ(0, ended(t, 1));
		ATF_CHECK_EQ(-1, tm_service(t, 0));
	}
}

static void
fail_when_done(void *arg __unused)
{

	atf_tc_fail_nonfatal("the controller took a command during a reset");
}

/*
 * The UIC commands DME_RESET and DME_ENDPOINTRESET.  UFSHCI 5.3.1, 5.3.4 and
 * 5.6.1 to 5.6.4, UFS 2.2 sections 7.1.3 and 7.1.5
 */
static void
check_uic_reset(uint8_t op)
{
	uint32_t ie;
	struct tctx *t;

	t = new_busy("/a.img");
	ie = t_rd(t, 0x24) | 1u << 10;
	t_wr(t, 0x24, ie);
	t_tm(t, 0, ABORT_TASK, 0, 0);
	t_wr(t, 0x94, 0x15a8u << 16);
	t_wr(t, 0x98, 0xff);
	(void)t_resets();
	t_wr(t, 0x90, op);
	check_quiet(t);
	ATF_CHECK_EQ(0x7, t_rd(t, 0x30));		/* no UCRDY */
	ATF_CHECK_EQ(0xff, t_rd(t, 0x98) & 0xff);
	ATF_CHECK_EQ(1, blk_npending());

	/* A second UIC command is not taken, 5.3.4. */
	t_wr(t, 0x90, 0x01);
	t_wr(t, 0x90, 0x16);
	t_wr(t, 0x90, 0x14);
	t_wr(t, 0x90, 0x15);
	ATF_CHECK_EQ(op, t_rd(t, 0x90));
	check_quiet(t);

	/* A request that comes now is lost as well. */
	put_read(t, 2, 300, 1);
	put_read(t, 3, 400, 1);
	t_on_done(fail_when_done, NULL);
	ring(t, 0xc);
	t_on_done(NULL, NULL);
	t_tm(t, 1, QUERY_TASK, 0, 0);
	ATF_CHECK_EQ(0xf, t_rd(t, 0x58));
	ATF_CHECK_EQ(0x3, t_rd(t, 0x78));
	ATF_CHECK_EQ(1, blk_npending());
	/* A slot that nobody runs is cleared at once. */
	clear_slots(t, 1u << 3);
	check_cleared(t, 3);

	blk_done(0, 0, 0);
	ATF_CHECK_EQ(1, t_irqs(t));
	ATF_CHECK_EQ(0, t_rd(t, 0x98) & 0xff);
	ATF_CHECK_EQ(1, t_resets());
	ATF_CHECK_EQ(0, blk_npending());

	/* The controller goes on.  Forgotten requests keep their bits. */
	end_uic_reset(t, op);
	ATF_CHECK_EQ(0xf, t_rd(t, 0x30));
	ATF_CHECK_EQ(ie, t_rd(t, 0x24));
	ATF_CHECK_EQ(1, t_rd(t, 0x60));
	ATF_CHECK_EQ(1, t_rd(t, 0x80));
	check_unanswered(t, 0);
	check_unanswered(t, 1);
	check_unanswered(t, 2);
	check_tm_waits(t, 0);
	check_tm_waits(t, 1);
	/* The other slots work already. */
	ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
	ring(t, 1u << 3);
	do_blk(BLK_READ, 400, 1);
	ATF_CHECK_EQ(0, ended(t, 3));
	ATF_CHECK_EQ(0x00, tm(t, 2, QUERY_TASK, 0, 0));
	clear_slots(t, 0x7);
	check_cleared(t, 0);
	check_cleared(t, 1);
	check_cleared(t, 2);
	t_wr(t, 0x7c, 0);
	ATF_CHECK_EQ(0, t_rd(t, 0x78));

	/* All slots work again. */
	ATF_CHECK_EQ(0x00, tm(t, 0, ABORT_TASK, 0, 0));
	ATF_CHECK_EQ(0x00, tm(t, 1, QUERY_TASK, 0, 0));
	ring(t, 0x7);
	while (blk_npending() > 0)
		blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, ended(t, 0));
	ATF_CHECK_EQ(0, ended(t, 1));
	ATF_CHECK_EQ(0, ended(t, 2));
}

ATF_TC_WITHOUT_HEAD(dme_reset);
ATF_TC_BODY(dme_reset, tc)
{

	check_uic_reset(0x14);
}

ATF_TC_WITHOUT_HEAD(endpoint_reset);
ATF_TC_BODY(endpoint_reset, tc)
{

	check_uic_reset(0x15);
}

/* The controller is not reset, but both ends of the link are. */
ATF_TC_WITHOUT_HEAD(uic_reset_registers);
ATF_TC_BODY(uic_reset_registers, tc)
{
	uint32_t regs[NREGS];
	struct tctx *t;
	size_t i;
	uint8_t op;

	for (i = 0; i < nitems(uic_resets); i++) {
		op = uic_resets[i];
		t = new_running("/a.img");
		ATF_CHECK_EQ(0, t_uic(t, 0x02, 0x15a8u << 16, 7));
		ATF_CHECK_EQ(0, t_uic(t, 0x04, 0x15a8u << 16, 9));
		t_wr(t, 0x18, 0x1c01);
		t_wr(t, 0x4c, 0x81000264);
		t_wr(t, 0x20, 0xffffffff);
		ATF_CHECK_EQ(0, t_uic(t, op, 0, 0));
		read_regs(t, regs);
		ATF_CHECK_EQ(0, t_uic(t, op, 0, 0));
		check_regs(t, regs, 1);
		ATF_CHECK_EQ(0x1c01, t_rd(t, 0x18));
		ATF_CHECK_EQ(1, t_rd(t, 0x60));

		end_uic_reset(t, op);
		ATF_CHECK_EQ(0, t_uic(t, 0x01, 0x15a8u << 16, 0));
		ATF_CHECK_EQ(2, t_rd(t, 0x9c));
		ATF_CHECK_EQ(0, t_uic(t, 0x03, 0x15a8u << 16, 0));
		ATF_CHECK_EQ(2, t_rd(t, 0x9c));

		/* The aggregation of earlier completions goes on. */
		t_wr(t, 0x20, 0xffffffff);
		t_wr(t, 0x4c, 0x81010264);
		run_regular(t, 0);
		ATF_REQUIRE_EQ(4, timer_msecs());
		ATF_CHECK_EQ(0, t_uic(t, op, 0, 0));
		t_wr(t, 0x20, uic_reset_status(op));
		ATF_CHECK_EQ(4, timer_msecs());
		timer_fire();
		ATF_CHECK_EQ(1, t_rd(t, 0x20));
	}
}

/*
 * The doorbells between the end of a reset and DME_LINKSTARTUP.  A request
 * that is sent without a link is lost, but its bit stays set.
 */
ATF_TC_WITHOUT_HEAD(uic_reset_no_link);
ATF_TC_BODY(uic_reset_no_link, tc)
{
	struct ufshci_utp_task_mgmt_req_desc saved[8];
	struct tctx *t;
	size_t i;
	uint8_t op;
	int slot;

	for (i = 0; i < nitems(uic_resets); i++) {
		op = uic_resets[i];
		t = new_ready("/a.img");
		put_read(t, 0, 100, 1);
		put_test_unit_ready(t, 1);
		t_nop(t, 2);
		for (slot = 0; slot < 8; slot++)
			t_tm_put(t, slot, LUN_RESET, 0, 0);
		memcpy(saved, t_utmrd(t, 0), sizeof(saved));
		t_wr(t, 0x20, 0xffffffff);
		(void)t_irqs(t);
		(void)blk_count();
		ATF_CHECK_EQ(0, t_uic(t, op, 0, 0));

		t_on_map(fail_when_mapped, NULL);
		t_on_done(fail_when_done, NULL);
		ring(t, 0x7);
		ring(t, 0x7);
		ring_tm(t, 0xff);
		ATF_CHECK_EQ(0x7, t_rd(t, 0x58));
		ATF_CHECK_EQ(0xff, t_rd(t, 0x78));
		ATF_CHECK_EQ(0, t_rd(t, 0x64));

		/* The start of the link does not send them again. */
		end_uic_reset(t, op);
		t_on_map(NULL, NULL);
		t_on_done(NULL, NULL);
		ATF_CHECK_EQ(0xb, t_rd(t, 0x30));	/* no UTMRLRDY */
		ATF_CHECK_EQ(0x7, t_rd(t, 0x58));
		ATF_CHECK_EQ(0xff, t_rd(t, 0x78));
		check_quiet(t);
		ATF_CHECK_EQ(0, blk_count());
		for (slot = 0; slot < 3; slot++)
			check_unanswered(t, slot);
		ATF_CHECK_EQ(0, memcmp(saved, t_utmrd(t, 0), sizeof(saved)));

		/* The next requests are normal I/O. */
		put_read(t, 4, 200, 1);
		ring(t, 1u << 4);
		ATF_CHECK_EQ(UA_RESET, ended(t, 4));
		ring(t, 1u << 4);
		do_blk(BLK_READ, 200, 1);
		ATF_CHECK_EQ(0, ended(t, 4));

		/* UTRLCLR and UTMRLCLR free the slots. */
		t_wr(t, 0x7c, ~(1u << 6));
		ATF_CHECK_EQ(0xbf, t_rd(t, 0x78));
		ATF_CHECK_EQ(0xf, t_rd(t, 0x30));
		ATF_CHECK_EQ(0x00, tm(t, 6, QUERY_TASK, 0, 0));
		clear_slots(t, 0x3);
		check_cleared(t, 0);
		check_cleared(t, 1);
		ring(t, 0x1);
		do_blk(BLK_READ, 100, 1);
		ATF_CHECK_EQ(0, ended(t, 0));

		/* So does a stop of the list. */
		t_wr(t, 0x60, 0);
		ATF_CHECK_EQ(0, t_rd(t, 0x58));
		ATF_CHECK_EQ(0xf, t_rd(t, 0x30));
		t_wr(t, 0x60, 1);
		ATF_CHECK_EQ(1, t_rd(t, 0x60));
		ring(t, 1u << 2);
		check_completed(t, 2, 0);
	}
}

/* Lists, slots and a bus error while the device waits for its reset */
ATF_TC_WITHOUT_HEAD(uic_reset_lists);
ATF_TC_BODY(uic_reset_lists, tc)
{
	struct tctx *t;
	size_t i;
	uint8_t op;

	for (i = 0; i < nitems(uic_resets); i++) {
		op = uic_resets[i];
		/*
		 * A command that runs is cleared: it keeps its bit until it
		 * ends.
		 */
		t = new_busy("/a.img");
		t_wr(t, 0x90, op);
		clear_slots(t, 0x3);
		check_cleared(t, 1);
		check_unanswered(t, 0);
		blk_done(0, 0, 0);
		check_cleared(t, 0);
		end_uic_reset(t, op);
		ATF_CHECK_EQ(0xf, t_rd(t, 0x30));

		/*
		 * A stopped list is not ready before the old command has ended
		 * and the link has started.
		 */
		ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
		t_wr(t, 0x20, 0xffffffff);
		ring(t, 0x3);
		t_wr(t, 0x90, op);
		t_wr(t, 0x60, 0);
		ATF_CHECK_EQ(0, t_rd(t, 0x58));
		ATF_CHECK_EQ(0x5, t_rd(t, 0x30));
		t_wr(t, 0x60, 1);
		ATF_CHECK_EQ(0, t_rd(t, 0x60));
		blk_done(0, 0, 0);
		ATF_CHECK_EQ(0x8, t_rd(t, 0x30));
		t_wr(t, 0x60, 1);
		ATF_CHECK_EQ(0, t_rd(t, 0x60));
		end_uic_reset(t, op);
		ATF_CHECK_EQ(0xf, t_rd(t, 0x30));
		ATF_CHECK_EQ(0, t_rd(t, 0x64));
		ATF_CHECK_EQ(0x0f, t_utrd(t, 0)->overall_command_status);
		t_wr(t, 0x60, 1);
		ATF_CHECK_EQ(1, t_rd(t, 0x60));

		/* Nothing of the split read is left after the reset. */
		ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
		put_split(t, 0);
		ring(t, 1);
		t_wr(t, 0x20, 0xffffffff);
		t_wr(t, 0x90, op);
		do_blk(BLK_READ, 1000, 128);
		ATF_CHECK_EQ(0, blk_npending());
		end_uic_reset(t, op);
		check_unanswered(t, 0);

		/* After a bus error, only an HCE reset helps the lists. */
		t_nop(t, 2);
		t_utrd(t, 2)->utp_command_descriptor_base_address = T_MEM_SIZE;
		t_ring(t, 1u << 2);
		ATF_REQUIRE_EQ(1u << 17, t_rd(t, 0x20));
		t_wr(t, 0x20, 0xffffffff);
		t_wr(t, 0x90, op);
		end_uic_reset(t, op);
		ATF_CHECK_EQ(0x9, t_rd(t, 0x30));
	}
}

struct uic_reset {
	struct tctx	*t;
	uint8_t		op;
};

static void *
uic_reset_vcpu(void *arg)
{
	struct uic_reset *reset = arg;

	t_wr(reset->t, 0x90, reset->op);
	ATF_CHECK_EQ(0, t_rd(reset->t, 0x20));
	return (NULL);
}

static void
uic_reset_on_other_vcpu(void *arg)
{

	run_on_other_vcpu(uic_reset_vcpu, arg);
}

/* The device is reset while other threads use it. */
ATF_TC_WITHOUT_HEAD(uic_reset_threads);
ATF_TC_BODY(uic_reset_threads, tc)
{
	struct uic_reset reset;
	struct tctx *t;
	size_t i;

	for (i = 0; i < nitems(uic_resets); i++) {
		/* The response of slot 0 is being written. */
		t = new_busy("/a.img");
		reset.t = t;
		reset.op = uic_resets[i];
		t_on_map(uic_reset_on_other_vcpu, &reset);
		do_blk(BLK_READ, 100, 1);
		ATF_CHECK_EQ(0x3, t_rd(t, 0x58));
		ATF_CHECK_EQ(0, t_rd(t, 0x64));
		ATF_CHECK_EQ(0, t_irqs(t));
		ATF_CHECK_EQ(0, blk_npending());
		end_uic_reset(t, reset.op);
		clear_slots(t, 0x3);
		ATF_CHECK_EQ(0, t_rd(t, 0x58));

		/* A query runs, and an abort is fetched. */
		t_query(t, 3, UFSHCI_QUERY_FUNC_STANDARD_WRITE_REQUEST,
		    UFSHCI_QUERY_OPCODE_WRITE_ATTRIBUTE, 0x03, 0, 0, 5);
		t_on_map(uic_reset_on_other_vcpu, &reset);
		ring(t, 1u << 3);
		check_unanswered(t, 3);
		clear_slots(t, 1u << 3);
		check_cleared(t, 3);
		end_uic_reset(t, reset.op);
		ATF_CHECK_EQ(0, read_attr(t, 0x03));
		t_wr(t, 0x20, 0xffffffff);
		t_tm_put(t, 0, ABORT_TASK, 0, 0);
		t_on_map(uic_reset_on_other_vcpu, &reset);
		ring_tm(t, 1);
		check_tm_waits(t, 0);
		end_uic_reset(t, reset.op);
	}
}

/* HCE = 0 comes before the end of a reset by a UIC command. */
ATF_TC_WITHOUT_HEAD(hce_during_uic_reset);
ATF_TC_BODY(hce_during_uic_reset, tc)
{
	uint32_t regs[NREGS];
	struct tctx *t;
	size_t i;
	uint8_t op;

	for (i = 0; i < nitems(uic_resets); i++) {
		op = uic_resets[i];
		t = t_new("/a.img,lun.3.path=/b.img");
		ATF_REQUIRE(t != NULL);
		read_regs(t, regs);
		t_up(t);
		change_device(t);
		put_write(t, 1, 100, 1);
		ring(t, 1u << 1);
		t_wr(t, 0x20, 0xffffffff);
		t_wr(t, 0x24, 0x003f1fff);
		(void)t_irqs(t);
		(void)t_resets();
		t_wr(t, 0x90, op);
		ring(t, 1u << 6);
		(void)start_reset(t);
		check_regs(t, regs, 1);
		do_blk(BLK_WRITE, 100, 1);
		/*
		 * The controller is reset, so the UIC command has no
		 * completion.
		 */
		check_regs(t, regs, 0);
		ATF_CHECK_EQ(0, t_irqs(t));
		ATF_CHECK_EQ(1, t_resets());
		check_after_reset(t);
		/* The device got both resets. */
		check_device(t, op != 0x15);

		/* It comes while the device is being reset. */
		change_device(t);
		t_wr(t, 0x20, 0xffffffff);
		(void)t_irqs(t);
		t_on_reset(reset_on_other_vcpu, t);
		t_wr(t, 0x90, op);
		check_regs(t, regs, 0);
		check_after_reset(t);
		check_device(t, op != 0x15);
	}
}

struct late_reset {
	struct tctx	*t;
	pthread_t	vcpu;
	sem_t		inside;
	sem_t		go_on;
};

static void
wait_in_cancel(void *arg)
{
	struct late_reset *late = arg;

	sem_post(&late->inside);
	wait_for(&late->go_on);
}

static void *
late_reset_vcpu(void *arg)
{
	struct late_reset *late = arg;

	t_on_cancel(wait_in_cancel, late);
	t_wr(late->t, 0x34, 0);
	return (NULL);
}

static void
start_late_reset(void *arg)
{
	struct late_reset *late = arg;

	ATF_REQUIRE_EQ(0, pthread_create(&late->vcpu, NULL, late_reset_vcpu,
	    late));
	wait_for(&late->inside);
}

/*
 * The thread that resets the device for a UIC command is done before the one
 * that wrote HCE = 0 has left the device layer.
 */
ATF_TC_WITHOUT_HEAD(hce_finished_late);
ATF_TC_BODY(hce_finished_late, tc)
{
	struct late_reset late;
	struct tctx *t;
	size_t i;

	for (i = 0; i < nitems(uic_resets); i++) {
		t = new_ready("/a.img");
		t_wr(t, 0x20, 0xffffffff);
		(void)t_irqs(t);
		late.t = t;
		late.vcpu = NULL;
		ATF_REQUIRE_EQ(0, sem_init(&late.inside, 0, 0));
		ATF_REQUIRE_EQ(0, sem_init(&late.go_on, 0, 0));
		t_on_reset(start_late_reset, &late);
		t_wr(t, 0x90, uic_resets[i]);
		ATF_REQUIRE(late.vcpu != NULL);
		ATF_CHECK_EQ(1, t_rd(t, 0x34));
		ATF_CHECK_EQ(0, t_rd(t, 0x20));
		sem_post(&late.go_on);
		ATF_REQUIRE_EQ(0, pthread_join(late.vcpu, NULL));
		check_after_reset(t);
		ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
	}
}

/* The resets that a guest can start: HCE = 0, or a UIC command */
#define	HCE_RESET	0
static const uint8_t resets[] = { HCE_RESET, 0x14, 0x15 };

static void
start_device_reset(struct tctx *t, uint8_t reset)
{

	t_wr(t, 0x20, 0xffffffff);
	(void)t_irqs(t);
	if (reset != HCE_RESET)
		t_wr(t, 0x90, reset);
	else
		t_wr(t, 0x34, 0);
}

/* Checks that the reset is complete, and gets the device ready for use. */
static void
end_device_reset(struct tctx *t, uint8_t reset)
{

	ATF_REQUIRE_EQ(0, blk_npending());
	if (reset != HCE_RESET) {
		end_uic_reset(t, reset);
		clear_slots(t, 0xffffffff);
		ATF_CHECK_EQ(0, t_rd(t, 0x58));
		t_wr(t, 0x64, 0xffffffff);
	} else
		check_after_reset(t);
	ATF_CHECK_EQ(ACTIVE, power_mode(t));
}

/* UFS 2.2 table 7-2: the device is in the Active mode after a reset. */
ATF_TC_WITHOUT_HEAD(reset_power_mode);
ATF_TC_BODY(reset_power_mode, tc)
{
	static const uint8_t conditions[] = { 2, 3 };
	struct tctx *t;
	size_t i, j;

	t = new_ready("/a.img");
	for (i = 0; i < nitems(resets); i++) {
		for (j = 0; j < nitems(conditions); j++) {
			ATF_REQUIRE_EQ(0, ssu(t, 0xd0, PC(conditions[j])));
			ATF_CHECK_EQ(NOT_STARTED, read_1(t, 0));
			start_device_reset(t, resets[i]);
			end_device_reset(t, resets[i]);
			ATF_CHECK_EQ(UA_RESET, read_1(t, 0));
			ATF_CHECK_EQ(0, read_1(t, 0));
			ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0xd0));
			ATF_CHECK_EQ(0, test_unit_ready(t, 0xd0));
		}
	}
}

/* A change of the power mode ends early, and without its flushes. */
ATF_TC_WITHOUT_HEAD(reset_power_change);
ATF_TC_BODY(reset_power_change, tc)
{
	struct tctx *t;
	size_t i;

	for (i = 0; i < nitems(resets); i++) {
		/* It waits for a read that runs. */
		t = new_ready("/a.img,lun.1.path=/b.img");
		put_read_1(t, 0, 1, 100);
		put_ssu(t, 1, 0xd0, PC(2));
		ring(t, 0x3);
		ATF_REQUIRE_EQ(1, blk_npending());
		ATF_CHECK_EQ(PRE_SLEEP, power_mode(t));
		(void)blk_count();
		start_device_reset(t, resets[i]);
		ATF_CHECK_EQ(1, t_rd(t, 0x34));
		ATF_CHECK_EQ(0, t_rd(t, 0x20));
		blk_done(0, 0, 0);
		ATF_CHECK_EQ(0, blk_count());
		end_device_reset(t, resets[i]);
		ATF_CHECK_EQ(0x0f, t_utrd(t, 1)->overall_command_status);

		/* It flushes the first of two disks. */
		ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0xd0));
		(void)blk_count();
		put_ssu(t, 1, 0xd0, PC(3));
		ring(t, 1u << 1);
		start_device_reset(t, resets[i]);
		flush_lu(0, 0);
		ATF_CHECK_EQ(1, blk_count());
		end_device_reset(t, resets[i]);
		ATF_CHECK_EQ(UA_RESET, read_1(t, 0));
		ATF_CHECK_EQ(0, read_1(t, 0));

		/* The next change works. */
		ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0xd0));
		ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(2)));
		ATF_CHECK_EQ(SLEEP, power_mode(t));
	}
}

/* The disks are not flushed, so the mode has to stay as it was. */
ATF_TC_WITHOUT_HEAD(utrlclr_power_change);
ATF_TC_BODY(utrlclr_power_change, tc)
{
	struct tctx *t;

	t = new_ready("/a.img,lun.1.path=/b.img");
	put_read_1(t, 0, 1, 100);
	put_ssu(t, 1, 0xd0, PC(2));
	ring(t, 0x3);
	(void)blk_count();
	clear_slots(t, 1u << 1);
	check_unanswered(t, 1);
	ATF_CHECK_EQ(PRE_SLEEP, power_mode(t));
	blk_done(0, 0, 0);
	ATF_CHECK_EQ(0, code_of(t, 0, 1));
	check_cleared(t, 1);
	ATF_CHECK_EQ(0, blk_count());
	ATF_CHECK_EQ(ACTIVE, power_mode(t));
	ATF_CHECK_EQ(0, read_1(t, 0));

	/* From Sleep, and after the first flush */
	ATF_REQUIRE_EQ(0, ssu(t, 0xd0, PC(2)));
	put_ssu(t, 1, 0xd0, PC(3));
	ring(t, 1u << 1);
	clear_slots(t, 1u << 1);
	ATF_CHECK_EQ(PRE_POWERDOWN, power_mode(t));
	flush_lu(0, 0);
	check_cleared(t, 1);
	ATF_CHECK_EQ(0, blk_npending());
	ATF_CHECK_EQ(SLEEP, power_mode(t));
	ATF_CHECK_EQ(0, ssu(t, 0xd0, PC(1)));
	ATF_CHECK_EQ(0, read_1(t, 0));
}

/* A format of the device ends after the request that runs. */
ATF_TC_WITHOUT_HEAD(reset_format);
ATF_TC_BODY(reset_format, tc)
{
	struct t_disk disk = { .path = "/a.img", .size = 3 * UFS_BLOCK_SIZE,
	    .sectsz = 512 };
	struct tctx *t;
	size_t i;

	t_disk(&disk);
	t = new_ready("/a.img,lun.1.path=/b.img,lun.2.path=/c.img");
	for (i = 0; i < nitems(resets); i++) {
		put_format(t, 0, 0xd0);
		ring(t, 1);
		do_format(t, 0, 0, 0, 3);
		/* LU 1 has more than one request. */
		check_zeros(0, 1, 0, FORMAT_BLOCKS);
		(void)blk_count();
		start_device_reset(t, resets[i]);
		ATF_CHECK_EQ(1, t_rd(t, 0x34));
		blk_done(0, 0, 0);
		ATF_CHECK_EQ(0, blk_count());
		end_device_reset(t, resets[i]);
		ATF_CHECK_EQ(0x0f, t_utrd(t, 0)->overall_command_status);
		ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0xd0));
	}

	/* The same for a slot that is cleared, and for one LU */
	ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 2));
	t_wr(t, 0x64, 0xffffffff);
	put_format(t, 0, 0xd0);
	put_format(t, 1, 2);
	t_cdb(t, 2, 0xd0, CDB(0x00), T_NONE, 0, 0);
	put_ordered(t, 2);
	ring(t, 0x7);
	ATF_REQUIRE_EQ(2, blk_npending());
	/* The last command waits in the queue of the device. */
	clear_slots(t, 1u << 2);
	check_cleared(t, 2);
	(void)blk_count();
	clear_slots(t, 0x3);
	blk_done(1, 0, 0);
	check_cleared(t, 1);
	check_unanswered(t, 0);
	blk_done(0, 0, 0);
	check_cleared(t, 0);
	ATF_CHECK_EQ(0, blk_count());
}

/* An UNMAP ends after the request that runs. */
ATF_TC_WITHOUT_HEAD(reset_unmap);
ATF_TC_BODY(reset_unmap, tc)
{
	struct tctx *t;
	size_t i;

	t = new_unmap();
	for (i = 0; i < nitems(resets); i++) {
		put_unmap(t, 0, 0, 20000);
		ring(t, 1);
		do_blk(BLK_DELETE, 0, 8192);
		check_blk(0, BLK_DELETE, 8192, 8192);
		(void)blk_count();
		start_device_reset(t, resets[i]);
		ATF_CHECK_EQ(1, t_rd(t, 0x34));
		blk_done(0, 0, 0);
		ATF_CHECK_EQ(0, blk_count());
		end_device_reset(t, resets[i]);
		ATF_CHECK_EQ(0x0f, t_utrd(t, 0)->overall_command_status);
		ATF_CHECK_EQ(UA_RESET, test_unit_ready(t, 0));
	}

	/* The same for a slot that is cleared.  The next UNMAP is complete. */
	t_wr(t, 0x64, 0xffffffff);
	put_unmap(t, 0, 0, 20000);
	ring(t, 1);
	do_blk(BLK_DELETE, 0, 8192);
	(void)blk_count();
	clear_slots(t, 1);
	check_unanswered(t, 0);
	blk_done(0, 0, 0);
	check_cleared(t, 0);
	ATF_CHECK_EQ(0, blk_count());
	ring(t, 1);
	do_blk(BLK_DELETE, 0, 8192);
	do_blk(BLK_DELETE, 8192, 8192);
	do_blk(BLK_DELETE, 16384, 3616);
	ATF_CHECK_EQ(0, ended(t, 0));
}

/* UFS 2.2 section 7.4.4: a reset starts an LU that was stopped. */
ATF_TC_WITHOUT_HEAD(reset_stopped_lu);
ATF_TC_BODY(reset_stopped_lu, tc)
{
	struct tctx *t;
	size_t i;

	t = new_ready("/a.img,lun.1.path=/b.img");
	for (i = 0; i < nitems(resets); i++) {
		ATF_REQUIRE_EQ(0, ssu(t, 0, 0));
		ATF_REQUIRE_EQ(0, ssu(t, 1, 0));
		ATF_REQUIRE_EQ(NOT_STARTED, read_1(t, 1));
		start_device_reset(t, resets[i]);
		end_device_reset(t, resets[i]);
		ATF_CHECK_EQ(UA_RESET, read_1(t, 0));
		ATF_CHECK_EQ(0, read_1(t, 0));
		ATF_CHECK_EQ(UA_RESET, read_1(t, 1));
		ATF_CHECK_EQ(0, read_1(t, 1));
	}
}

ATF_TP_ADD_TCS(tp)
{
	ATF_TP_ADD_TC(tp, pci_identity);
	ATF_TP_ADD_TC(tp, reg_reset_values);
	ATF_TP_ADD_TC(tp, reg_access_size);
	ATF_TP_ADD_TC(tp, reg_read_only);
	ATF_TP_ADD_TC(tp, pcireg_override);
	ATF_TP_ADD_TC(tp, hce_enable);
	ATF_TP_ADD_TC(tp, link_startup);
	ATF_TP_ADD_TC(tp, dme_get);
	ATF_TP_ADD_TC(tp, dme_peer_link);
	ATF_TP_ADD_TC(tp, dme_errors);
	ATF_TP_ADD_TC(tp, power_mode_change);
	ATF_TP_ADD_TC(tp, hibern8);
	ATF_TP_ADD_TC(tp, irq_msix);
	ATF_TP_ADD_TC(tp, irq_enable_late);
	ATF_TP_ADD_TC(tp, irq_lintr);
	ATF_TP_ADD_TC(tp, list_registers);
	ATF_TP_ADD_TC(tp, nop);
	ATF_TP_ADD_TC(tp, ocs_command_type);
	ATF_TP_ADD_TC(tp, ocs_response_size);
	ATF_TP_ADD_TC(tp, stopped_list);
	ATF_TP_ADD_TC(tp, bus_error);
	ATF_TP_ADD_TC(tp, request_addresses);
	ATF_TP_ADD_TC(tp, high_memory);
	ATF_TP_ADD_TC(tp, doorbell_order);
	ATF_TP_ADD_TC(tp, desc_device);
	ATF_TP_ADD_TC(tp, desc_sizes);
	ATF_TP_ADD_TC(tp, desc_geometry);
	ATF_TP_ADD_TC(tp, desc_unit);
	ATF_TP_ADD_TC(tp, desc_configuration);
	ATF_TP_ADD_TC(tp, desc_strings);
	ATF_TP_ADD_TC(tp, desc_truncated);
	ATF_TP_ADD_TC(tp, desc_write);
	ATF_TP_ADD_TC(tp, flag_device_init);
	ATF_TP_ADD_TC(tp, flags);
	ATF_TP_ADD_TC(tp, flag_purge);
	ATF_TP_ADD_TC(tp, attr_ref_clk);
	ATF_TP_ADD_TC(tp, attributes);
	ATF_TP_ADD_TC(tp, attr_timestamp);
	ATF_TP_ADD_TC(tp, query_index_selector);
	ATF_TP_ADD_TC(tp, query_errors);
	ATF_TP_ADD_TC(tp, query_reset);
	ATF_TP_ADD_TC(tp, reject_upiu);
	ATF_TP_ADD_TC(tp, slot_ownership);
	ATF_TP_ADD_TC(tp, task_outcomes);
	ATF_TP_ADD_TC(tp, request_copy);
	ATF_TP_ADD_TC(tp, bus_error_late);
	ATF_TP_ADD_TC(tp, reset_outstanding);
	ATF_TP_ADD_TC(tp, reset_during_access);
	ATF_TP_ADD_TC(tp, ia_count);
	ATF_TP_ADD_TC(tp, ia_timer);
	ATF_TP_ADD_TC(tp, ia_timer_rounding);
	ATF_TP_ADD_TC(tp, ia_timer_only);
	ATF_TP_ADD_TC(tp, ia_reset);
	ATF_TP_ADD_TC(tp, ia_exceptions);
	ATF_TP_ADD_TC(tp, ia_disabled);
	ATF_TP_ADD_TC(tp, ia_write);
	ATF_TP_ADD_TC(tp, ia_hce_reset);
	ATF_TP_ADD_TC(tp, ia_dropped);
	ATF_TP_ADD_TC(tp, ia_during_completion);
	ATF_TP_ADD_TC(tp, ia_no_timer);

	ATF_TP_ADD_TC(tp, prdt_4dw);
	ATF_TP_ADD_TC(tp, prdt_2dw);
	ATF_TP_ADD_TC(tp, prdt_split_300);
	ATF_TP_ADD_TC(tp, prdt_unaligned_start);
	ATF_TP_ADD_TC(tp, prdt_tiny);
	ATF_TP_ADD_TC(tp, prdt_mixed);
	ATF_TP_ADD_TC(tp, prdt_errors);
	ATF_TP_ADD_TC(tp, prdt_low_bits);
	ATF_TP_ADD_TC(tp, prdt_2dw_errors);
	ATF_TP_ADD_TC(tp, prdt_late_error);
	ATF_TP_ADD_TC(tp, prdt_table_end);
	ATF_TP_ADD_TC(tp, prdt_high_memory);
	ATF_TP_ADD_TC(tp, prdt_reset);
	ATF_TP_ADD_TC(tp, prdt_65535);

	ATF_TP_ADD_TC(tp, desc_read_only);
	ATF_TP_ADD_TC(tp, cfg_paths);
	ATF_TP_ADD_TC(tp, two_devices);
	ATF_TP_ADD_TC(tp, inquiry);
	ATF_TP_ADD_TC(tp, inquiry_long_serial);
	ATF_TP_ADD_TC(tp, read_capacity_10);
	ATF_TP_ADD_TC(tp, read_capacity_16);
	ATF_TP_ADD_TC(tp, report_luns);
	ATF_TP_ADD_TC(tp, allocation_length_max);
	ATF_TP_ADD_TC(tp, mode_sense_10);
	ATF_TP_ADD_TC(tp, mode_select_10);
	ATF_TP_ADD_TC(tp, request_sense);
	ATF_TP_ADD_TC(tp, unit_attention);
	ATF_TP_ADD_TC(tp, sense_codes);
	ATF_TP_ADD_TC(tp, absent_lun);
	ATF_TP_ADD_TC(tp, wlun_filter);
	ATF_TP_ADD_TC(tp, boot_wlun_read);
	ATF_TP_ADD_TC(tp, residual);
	ATF_TP_ADD_TC(tp, send_diagnostic);
	ATF_TP_ADD_TC(tp, write_buffer);
	ATF_TP_ADD_TC(tp, format_unit);
	ATF_TP_ADD_TC(tp, format_lu);
	ATF_TP_ADD_TC(tp, format_large);
	ATF_TP_ADD_TC(tp, format_device);
	ATF_TP_ADD_TC(tp, format_swp);
	ATF_TP_ADD_TC(tp, format_error);
	ATF_TP_ADD_TC(tp, format_queue);
	ATF_TP_ADD_TC(tp, format_ordered);
	ATF_TP_ADD_TC(tp, format_device_queue);
	ATF_TP_ADD_TC(tp, ssu_sleep);
	ATF_TP_ADD_TC(tp, ssu_powerdown);
	ATF_TP_ADD_TC(tp, ssu_cdb);
	ATF_TP_ADD_TC(tp, ssu_lu);
	ATF_TP_ADD_TC(tp, ssu_lu_queue);
	ATF_TP_ADD_TC(tp, ssu_flush);
	ATF_TP_ADD_TC(tp, ssu_flush_error);
	ATF_TP_ADD_TC(tp, ssu_outstanding);
	ATF_TP_ADD_TC(tp, ssu_format);
	ATF_TP_ADD_TC(tp, ssu_twice);
	ATF_TP_ADD_TC(tp, ssu_race);
	ATF_TP_ADD_TC(tp, scsi_bad_buffer);
	ATF_TP_ADD_TC(tp, inquiry_low_bits);
	ATF_TP_ADD_TC(tp, command_set_type);
	ATF_TP_ADD_TC(tp, desc_two_lus);

	ATF_TP_ADD_TC(tp, read_basic);
	ATF_TP_ADD_TC(tp, rw_cdbs);
	ATF_TP_ADD_TC(tp, inflight_limit);
	ATF_TP_ADD_TC(tp, contiguous_held);
	ATF_TP_ADD_TC(tp, contiguous_stream);
	ATF_TP_ADD_TC(tp, split_command);
	ATF_TP_ADD_TC(tp, rw_data);
	ATF_TP_ADD_TC(tp, rw_residual);
	ATF_TP_ADD_TC(tp, rw_low_bits);
	ATF_TP_ADD_TC(tp, fua_write);
	ATF_TP_ADD_TC(tp, write_cache);
	ATF_TP_ADD_TC(tp, write_cache_off);
	ATF_TP_ADD_TC(tp, mode_select_flush);
	ATF_TP_ADD_TC(tp, read_cache_off);
	ATF_TP_ADD_TC(tp, sync_cache);
	ATF_TP_ADD_TC(tp, attr_ordered);
	ATF_TP_ADD_TC(tp, attr_head);
	ATF_TP_ADD_TC(tp, queue_without_io);
	ATF_TP_ADD_TC(tp, verify_prefetch);
	ATF_TP_ADD_TC(tp, unmap);
	ATF_TP_ADD_TC(tp, unmap_split);
	ATF_TP_ADD_TC(tp, unmap_error);
	ATF_TP_ADD_TC(tp, unmap_queue);
	ATF_TP_ADD_TC(tp, io_error);
	ATF_TP_ADD_TC(tp, late_error);
	ATF_TP_ADD_TC(tp, blockif_refuses);
	ATF_TP_ADD_TC(tp, blockif_fast);
	ATF_TP_ADD_TC(tp, lba_range);
	ATF_TP_ADD_TC(tp, read_only);
	ATF_TP_ADD_TC(tp, doorbell_again);
	ATF_TP_ADD_TC(tp, prdt_short);
	ATF_TP_ADD_TC(tp, query_queue_busy);
	ATF_TP_ADD_TC(tp, queue_while_ending);
	ATF_TP_ADD_TC(tp, reset_during_read);

	ATF_TP_ADD_TC(tp, tm_registers);
	ATF_TP_ADD_TC(tp, abort_queued);
	ATF_TP_ADD_TC(tp, abort_running);
	ATF_TP_ADD_TC(tp, abort_unknown);
	ATF_TP_ADD_TC(tp, query_task);
	ATF_TP_ADD_TC(tp, abort_task_set);
	ATF_TP_ADD_TC(tp, clear_task_set);
	ATF_TP_ADD_TC(tp, lun_reset);
	ATF_TP_ADD_TC(tp, lun_reset_late_command);
	ATF_TP_ADD_TC(tp, lun_reset_wlun);
	ATF_TP_ADD_TC(tp, tm_errors);
	ATF_TP_ADD_TC(tp, tm_reject);
	ATF_TP_ADD_TC(tp, tm_interrupt);
	ATF_TP_ADD_TC(tp, tm_request_copy);
	ATF_TP_ADD_TC(tp, tm_order);
	ATF_TP_ADD_TC(tp, tm_targets);
	ATF_TP_ADD_TC(tp, tm_initiators);
	ATF_TP_ADD_TC(tp, abort_twice);
	ATF_TP_ADD_TC(tp, abort_later_commands);
	ATF_TP_ADD_TC(tp, abort_split);
	ATF_TP_ADD_TC(tp, abort_unmap);
	ATF_TP_ADD_TC(tp, abort_starts_others);
	ATF_TP_ADD_TC(tp, abort_while_ending);
	ATF_TP_ADD_TC(tp, tm_initiators_ending);
	ATF_TP_ADD_TC(tp, abort_while_aborting);
	ATF_TP_ADD_TC(tp, query_while_aborting);
	ATF_TP_ADD_TC(tp, end_while_aborting);
	ATF_TP_ADD_TC(tp, tm_hce_reset);
	ATF_TP_ADD_TC(tp, tm_bus_error);

	ATF_TP_ADD_TC(tp, utrlclr_after_abort);
	ATF_TP_ADD_TC(tp, utrlclr_queued);
	ATF_TP_ADD_TC(tp, utrlclr_running);
	ATF_TP_ADD_TC(tp, utrlclr_ignored);
	ATF_TP_ADD_TC(tp, utrlclr_aggregation);
	ATF_TP_ADD_TC(tp, utrlclr_split);
	ATF_TP_ADD_TC(tp, utrlclr_while_ending);
	ATF_TP_ADD_TC(tp, utrlclr_slot_reused);
	ATF_TP_ADD_TC(tp, utrlclr_not_queued);
	ATF_TP_ADD_TC(tp, utmrlclr);
	ATF_TP_ADD_TC(tp, utrlrsr_stop);
	ATF_TP_ADD_TC(tp, utrlrsr_stop_idle);
	ATF_TP_ADD_TC(tp, utmrlrsr_stop);
	ATF_TP_ADD_TC(tp, ready_full_lists);
	ATF_TP_ADD_TC(tp, hce_idle);
	ATF_TP_ADD_TC(tp, hce_busy);
	ATF_TP_ADD_TC(tp, hce_busy_lus);
	ATF_TP_ADD_TC(tp, hce_split);
	ATF_TP_ADD_TC(tp, hce_after_bus_error);
	ATF_TP_ADD_TC(tp, hce_interrupts);
	ATF_TP_ADD_TC(tp, hce_while_ending);
	ATF_TP_ADD_TC(tp, hce_during_query);
	ATF_TP_ADD_TC(tp, hce_late_command);
	ATF_TP_ADD_TC(tp, hce_twice);
	ATF_TP_ADD_TC(tp, reset_attributes);
	ATF_TP_ADD_TC(tp, tm_pending_reset);
	ATF_TP_ADD_TC(tp, hce_old_abort);
	ATF_TP_ADD_TC(tp, dme_reset);
	ATF_TP_ADD_TC(tp, endpoint_reset);
	ATF_TP_ADD_TC(tp, uic_reset_registers);
	ATF_TP_ADD_TC(tp, uic_reset_no_link);
	ATF_TP_ADD_TC(tp, uic_reset_lists);
	ATF_TP_ADD_TC(tp, uic_reset_threads);
	ATF_TP_ADD_TC(tp, hce_during_uic_reset);
	ATF_TP_ADD_TC(tp, hce_finished_late);
	ATF_TP_ADD_TC(tp, reset_power_mode);
	ATF_TP_ADD_TC(tp, reset_power_change);
	ATF_TP_ADD_TC(tp, utrlclr_power_change);
	ATF_TP_ADD_TC(tp, reset_format);
	ATF_TP_ADD_TC(tp, reset_unmap);
	ATF_TP_ADD_TC(tp, reset_stopped_lu);

	return (atf_no_error());
}
