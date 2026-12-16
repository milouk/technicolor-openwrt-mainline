/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Si3226x (Si32260/Si32261) register and RAM addresses used by the
 * TG789vac v2 FXS driver.
 *
 * Every address below is one the stock Technicolor/Broadcom endpointdd.ko
 * (ProSLIC API compiled in) writes or reads on this board; the address
 * itself is taken from the stock code (docs/README.md#voice-slic-pcm-dahdi, section 2).
 * Names come from the GPL DAHDI xpp init_card_6_30 script (Xorcom) where
 * that script names the same address; addresses it does not name are
 * kept numeric with a "stock:" note telling which stock function uses
 * them.  No address is taken from the NDA ProSLIC headers.
 */
#ifndef SI3226X_REGS_H
#define SI3226X_REGS_H

/* ---- SPI framing (stock ctrl_3226x_*Wrapper / .text+0x3a470..0x3a8b0) ----
 * Every byte is its own SPI transfer (CS released between bytes):
 *   write: [CTRL|0x20, reg, data]        broadcast: CTRL = 0x80|0x20
 *   read:  [CTRL|0x60, reg, 0x00] -> data clocked out in the 3rd byte
 * CTRL low 5 bits = channel number bit-reversed (ch0 -> 0x00, ch1 -> 0x10).
 */
#define SI_CTRL_BCAST		0x80
#define SI_CTRL_READ		0x40
#define SI_CTRL_REG		0x20

/* ---- direct registers ---- */
#define SI_REG_ID		0	/* [2:0] rev (Rev C == 3), [5:3] part */
#define SI_REG_RESET		1
#define SI_REG_RAMSTAT		4	/* bit0: indirect RAM access busy */
#define SI_REG_RAM_ADDR_HI	5
#define SI_REG_RAM_DATA_B0	6
#define SI_REG_RAM_DATA_B1	7
#define SI_REG_RAM_DATA_B2	8
#define SI_REG_RAM_DATA_B3	9
#define SI_REG_RAM_ADDR_LO	10	/* writing it starts the access */
#define SI_REG_PCMMODE		11	/* bit4 PCM_EN */
#define SI_REG_LOOPBACK		43	/* bit0 digital, bit4 analog (ProSLIC SetLoopbackMode) */
#define SI_REG_PCMTXLO		12
#define SI_REG_PCMTXHI		13
#define SI_REG_PCMRXLO		14
#define SI_REG_PCMRXHI		15
#define SI_REG_IRQEN1		22
#define SI_REG_CAL0		26
#define SI_REG_CAL1		27
#define SI_REG_CAL2		28
#define SI_REG_CAL3		29	/* bit7 CAL_EN / busy */
#define SI_REG_LINEFEED		30	/* [2:0] commanded, [6:4] actual */
#define SI_REG_POLREV		31
#define SI_REG_LCRRTP		34	/* bit1 LCR (loop closed), bit0 RTP */
#define SI_REG_RINGCON		38
#define SI_REG_RINGTALO		39
#define SI_REG_RINGTAHI		40
#define SI_REG_RINGTILO		41
#define SI_REG_RINGTIHI		42
#define SI_REG_DIGCON		44
#define SI_REG_RA		45	/* stock ZsynthSetup: impedance preset ra */
#define SI_REG_ZCAL_EN		46
#define SI_REG_ENHANCE		47
#define SI_REG_USERSTAT		66
#define SI_REG_AUTO		80
#define SI_REG_JMPEN		81
#define SI_REG_JMP0LO		82	/* 82..97: JMP0LO/HI .. JMP7LO/HI */
#define SI_REG_PDN		98	/* stock init: 0x62 = 0x80 */
#define SI_REG_USERMODE		126	/* unlock: 2, 8, 0xe, 0 */

/* LINEFEED states (stock slicSiLabsModeControl mapping) */
#define SI_LF_OPEN		0
#define SI_LF_FWD_ACTIVE	1
#define SI_LF_FWD_OHT		2
#define SI_LF_TIP_OPEN		3
#define SI_LF_RINGING		4
#define SI_LF_REV_ACTIVE	5
#define SI_LF_REV_OHT		6

/* ---- RAM (29-bit words) ---- */
#define SI_RAM_MADC_VTIPC	1	/* monitor ADC: tip voltage */
#define SI_RAM_MADC_VRINGC	2	/* ring voltage */
#define SI_RAM_MADC_VBAT	3	/* stock PowerUpConverter: battery read */
#define SI_RAM_MADC_VLONG	4	/* longitudinal voltage */
#define SI_RAM_MADC_VDC		6	/* converter input voltage */
#define SI_RAM_MADC_ILONG	7	/* longitudinal current */
#define SI_RAM_MADC_ILOOP	10	/* loop current */
#define SI_RAM_PATCH_ID		448
#define SI_RAM_ACTRL_370	0x370	/* stock init: = gencfg.ac_adc_gain */
#define SI_RAM_VBATH_EXPECT	767	/* 0x2ff */
#define SI_RAM_VBATR_EXPECT	768	/* 0x300 */
#define SI_RAM_PRAM_ADDR	1358
#define SI_RAM_PRAM_DATA	1359
#define SI_RAM_PD_DCDC		1538	/* 0x602, bit20 set == converter down */
#define SI_RAM_DCDC_OITHRESH	1548	/* 0x60c */
#define SI_RAM_DCDC_STATUS	1551	/* 0x60f, cleared before start */
#define SI_RAM_DCDC_CPUMP	1555	/* 0x613 */
#define SI_RAM_DCDC_SWDRV_POL	1553	/* 0x611 */
#define SI_RAM_JMP8		1597	/* 0x63d: patch entries 8..15 */

#define SI_RAM_MASK		0x1fffffff

/* PD_DCDC values used by stock (Si3226x_PowerUp/DownConverter) */
#define SI_PD_DCDC_DOWN_BIT	0x00100000
#define SI_PD_DCDC_RESET	0x00700000	/* clear OV/UV latch, start */
#define SI_PD_DCDC_START	0x00600000
#define SI_PD_DCDC_RUN		0x00400000
#define SI_PD_DCDC_SHUTDOWN	0x00300000	/* stock error path */
#define SI_PD_DCDC_PWRDN	0x00900000	/* stock PowerDownConverter */

#endif /* SI3226X_REGS_H */
