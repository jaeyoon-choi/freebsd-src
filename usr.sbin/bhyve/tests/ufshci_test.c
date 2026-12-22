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

#include <atf-c.h>

#include "ufshci_test_env.h"

ATF_TC_WITHOUT_HEAD(pci_identity);
ATF_TC_BODY(pci_identity, tc)
{
	struct pci_devinst *pi;
	struct tctx *t;

	t = t_new("");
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

	t = t_new("");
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

	t = t_new("");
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

	t = t_new("");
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

	t = t_new("pcireg.vendor=0x144d,pcireg.device=0xc00c");
	ATF_REQUIRE(t != NULL);

	ATF_CHECK_EQ(0x144d, pci_get_cfgdata16(t->pi, PCIR_VENDOR));
	ATF_CHECK_EQ(0xc00c, pci_get_cfgdata16(t->pi, PCIR_DEVICE));
}

/* UFSHCI 5.3.4, 5.3.5 and 7.1.1 */
ATF_TC_WITHOUT_HEAD(hce_enable);
ATF_TC_BODY(hce_enable, tc)
{
	struct tctx *t;

	t = t_new("");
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

	t = t_new("");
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

	t = t_new("");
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

	t = t_new("");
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

	t = t_new("");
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

	t = t_new("");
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

	t = t_new("");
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

	t = t_new("");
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

	t = t_new("");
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

	t = t_new("");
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

	return (atf_no_error());
}
