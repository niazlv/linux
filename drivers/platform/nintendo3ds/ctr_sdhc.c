// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *  Nintendo 3DS Secure Digital Host Controller driver
 *
 *  Copyright (C) 2021 Santiago Herrera
 *
 *  Based on toshsd.c, copyright (C) 2014 Ondrej Zary and 2007 Richard Betts
 */

#define DRIVER_NAME "3ds-sdhc"
#define pr_fmt(fmt) DRIVER_NAME ": " fmt

#include <linux/io.h>
#include <linux/of.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/mmc/mmc.h>
#include <linux/mmc/host.h>
#include <linux/mmc/sdio.h>
#include <linux/interrupt.h>
#include <linux/pm_runtime.h>
#include <linux/scatterlist.h>
#include <linux/platform_device.h>
#include <linux/mod_devicetable.h>

#include "ctr_sdhc.h"

/* CFG11_WIFICNT: bit0 enables the wireless subsystem (powers the AR6014) */
#define CFG11_WIFICNT		0x180
#define CFG11_WIFICNT_ENABLE	BIT(0)

/*
 * Blocks up to this size are copied to/from the FIFO directly in the hard irq
 * handler instead of being handed to the irq thread.
 *
 * Every AR6014 register access is a 4-byte CMD53 and every HTC mailbox block
 * is 128 bytes, so with the default the wifi path never wakes the thread at
 * all -- which used to cost two context switches per bus operation and was the
 * single largest consumer of CPU time on this machine. SD storage keeps using
 * the thread (512-byte blocks are too long to copy with interrupts off).
 *
 * 0 disables the inline path entirely (everything goes to the thread, the
 * pre-existing behaviour).
 */
static int pio_inline_max;   /* 0 = baseline: everything through the irq thread */
module_param(pio_inline_max, int, 0644);
MODULE_PARM_DESC(pio_inline_max,
		 "copy blocks up to this many bytes in hard irq context (0 = always use the irq thread)");

/*
 * Use the controller's card-interrupt line (MMC_CAP_SDIO_IRQ) instead of
 * letting the mmc core poll the card's CCCR interrupt-pending bit every 10 ms.
 *
 * There was a genuine bug on this side: mmc_signal_sdio_irq() masks the card
 * irq and only the irq *thread* re-arms it, and it does that solely when
 * MMC_CAP_SDIO_IRQ is set -- so without the cap the first card interrupt
 * masked the line permanently. Fixing that was not enough, though: measured on
 * hardware, irq 26 still never fires (see sdio_irq_mode for the likely reason),
 * and sdio_poll_ms is what actually drives the interface today.
 *
 * The cap is still worth keeping: with it the core skips the CCCR read
 * whenever it knows an interrupt was signalled, so each wakeup costs one bus
 * transaction less than the polling it replaced.
 */
static bool sdio_hw_irq;     /* off = baseline: mmc core polls CCCR itself */
module_param(sdio_hw_irq, bool, 0444);
MODULE_PARM_DESC(sdio_hw_irq,
		 "use the controller card-irq line (0 = fall back to mmc core polling)");

/*
 * Safety net for that line, and in practice what actually drives it: measured
 * on hardware, irq 26 stays at zero however the mask is driven, so closing the
 * mask/unmask cycle was necessary but not sufficient and this timer is doing
 * the work. Keep it short -- polling turned out to be nearly free once the
 * per-operation scheduling overhead was gone (10 ms vs 200 ms measured 0.86 %
 * against 0.78 % of a core), so there is no reason to trade latency for it.
 */
static int sdio_poll_ms = 10;   /* only used when sdio_hw_irq is on */
module_param(sdio_poll_ms, int, 0644);
MODULE_PARM_DESC(sdio_poll_ms,
		 "card-irq safety re-check interval in ms (0 = off)");

/*
 * How the card-irq status and mask registers are driven.
 *
 * This register block is a TMIO derivative, so drivers/mmc/host/tmio_mmc_core.c
 * is the reference for what these two registers mean -- and it does two things
 * this driver never did, either of which would explain a card irq that never
 * arrives:
 *
 *  - it acknowledges by writing back "status & ~MASK_ALL", clearing only the
 *    defined bits and preserving the rest. Our ack writes ~BIT(0) == 0xFFFE,
 *    which *sets* EXPUB52 and EXWT rather than leaving them alone;
 *  - on Renesas-derived variants (TMIO_MMC_SDIO_STATUS_SETBITS) bits 1-2 must
 *    be written back as ones or the card interrupt is not reported at all.
 *
 * 0 = as before, 1 = TMIO-style ack/mask, 2 = TMIO-style plus the setbits.
 * Runtime-writable so all three can be compared without a rebuild; cycle the
 * interface after changing it.
 */
static int sdio_irq_mode;
module_param(sdio_irq_mode, int, 0644);
MODULE_PARM_DESC(sdio_irq_mode,
		 "card-irq register handling: 0 = legacy, 1 = tmio-style, 2 = tmio-style + setbits");

/* CARD_IRQ_STAT / CARD_IRQ_MASK bits, named as in tmio_mmc.h */
#define SDHC_SDIO_STAT_IOIRQ	0x0001
#define SDHC_SDIO_MASK_ALL	0xc007
#define SDHC_SDIO_SETBITS	0x0006

/* Clear the card-irq status the way sdio_irq_mode asks for. */
static u16 ctr_sdhc_sdio_ack(struct ctr_sdhc *host, u16 stat)
{
	u16 ack;

	if (!sdio_irq_mode)
		return (u16)~SDHC_SDIO_STAT_IOIRQ;

	ack = stat & ~SDHC_SDIO_MASK_ALL;
	if (sdio_irq_mode > 1)
		ack |= SDHC_SDIO_SETBITS;
	return ack;
}

/* Arm (or disarm) the card interrupt line. */
static void ctr_sdhc_sdio_arm(struct ctr_sdhc *host, bool enable)
{
	u16 stat = ioread16(host->regs + SDHC_CARD_IRQ_STAT);

	iowrite16(sdio_irq_mode ? ctr_sdhc_sdio_ack(host, stat) : 0,
		  host->regs + SDHC_CARD_IRQ_STAT);

	if (sdio_irq_mode)
		iowrite16(enable ? (SDHC_SDIO_MASK_ALL & ~SDHC_SDIO_STAT_IOIRQ)
				 : SDHC_SDIO_MASK_ALL,
			  host->regs + SDHC_CARD_IRQ_MASK);
	else
		iowrite16(enable ? (u16)~SDHC_SDIO_STAT_IOIRQ : (u16)~0,
			  host->regs + SDHC_CARD_IRQ_MASK);
}

#define SDHC_ERR_MASK                                                          \
	(SDHC_ERR_BAD_CMD | SDHC_ERR_CRC_FAIL | SDHC_ERR_STOP_BIT |            \
	 SDHC_ERR_DATATIMEOUT | SDHC_ERR_TX_OVERFLOW | SDHC_ERR_RX_UNDERRUN |  \
	 SDHC_ERR_CMD_TIMEOUT | SDHC_ERR_ILLEGAL_ACC)

#define SDHC_DEFAULT_IRQMASK                                                   \
	(SDHC_STAT_CMDRESPEND | SDHC_STAT_DATA_END | SDHC_STAT_RX_READY |      \
	 SDHC_STAT_TX_REQUEST | SDHC_STAT_CARDREMOVE | SDHC_STAT_CARDINSERT |  \
	 SDHC_ERR_MASK)

/*
 * Complete a request that errored out instead of leaving it for the 5 s
 * watchdog. Correct, but it changes when the controller gets reset, so it is
 * off while the association problem is being chased -- one variable at a time.
 */
static int fail_fast;
module_param(fail_fast, int, 0644);
MODULE_PARM_DESC(fail_fast, "complete failed requests immediately instead of waiting for the watchdog");

static void ctr_sdhc_respend_irq(struct ctr_sdhc *host);

static void ctr_sdhc_reset(struct ctr_sdhc *host)
{
	/* reset controller */
	iowrite16(0, host->regs + SDHC_SOFTRESET);
	iowrite16(1, host->regs + SDHC_SOFTRESET);

	/* clear registers */
	iowrite16(0, host->regs + SDHC_CARD_PORTSEL);
	iowrite16(0, host->regs + SDHC_CARD_CLKCTL);
	iowrite32(0, host->regs + SDHC_ERROR_STATUS);
	iowrite16(0, host->regs + SDHC_STOP_INTERNAL);

	iowrite16(0, host->regs + SDHC_DATA16_BLK_CNT);
	iowrite16(0, host->regs + SDHC_DATA16_BLK_LEN);

	iowrite16(0, host->regs + SDHC_DATA32_BLK_CNT);
	iowrite16(0, host->regs + SDHC_DATA32_BLK_LEN);

	/* use the 16bit FIFO at all times */
	iowrite16(0, host->regs + SDHC_DATA_CTL);
	iowrite16(0, host->regs + SDHC_DATA32_CTL);

	/* set interrupt masks */
	iowrite32(~SDHC_DEFAULT_IRQMASK, host->regs + SDHC_IRQ_MASK);
	iowrite32(0, host->regs + SDHC_IRQ_STAT);

	/*
	 * The soft reset above also drops the card-interrupt configuration.
	 * Put it back the way the mmc core left it, or an error recovery in
	 * the middle of wifi traffic would silently switch the card irq off
	 * and leave only the safety re-check to notice.
	 */
	/*
	 * Only when we drive the card irq ourselves. Baseline never touched
	 * these registers outside enable_sdio_irq(), and doing so at probe
	 * time is not a change worth making while chasing something else.
	 */
	if (sdio_hw_irq)
		ctr_sdhc_sdio_arm(host, host->sdio_irq_on);

	iowrite16(SDHC_CARD_OPTION_1BIT | SDHC_CARD_OPTION_NOC2,
		  host->regs + SDHC_CARD_OPTION);
}

/*
 * Program clock and bus width. Split out of __ctr_sdhc_set_ios() because the
 * error-recovery paths run from the irq handler and the watchdog timer, both
 * with host->lock held and interrupts off -- spinning out the settle delays
 * there would block the machine for 25 ms every time a command failed. Pass
 * settle=false from those.
 */
static void ctr_sdhc_apply_ios(struct ctr_sdhc *host, struct mmc_ios *ios,
			       bool settle)
{
	if (ios->clock) {
		u16 clk_ctl;
		int clk_div = -1;
		unsigned clk_fit = clk_get_rate(host->sdclk) / 2;

		while ((ios->clock < clk_fit) && (clk_div < 7)) {
			clk_div++;
			clk_fit >>= 1;
		}

		clk_ctl = BIT(clk_div + 2) >> 2;
		clk_ctl |= SDHC_CARD_CLKCTL_PIN_ENABLE;
		iowrite16(clk_ctl, host->regs + SDHC_CARD_CLKCTL);
		if (settle)
			mdelay(5);
	} else {
		iowrite16(0, host->regs + SDHC_CARD_CLKCTL);
	}

	switch (ios->bus_width) {
	default:
		dev_err(host->dev, "invalid bus width %d\n", ios->bus_width);
		break;

	case MMC_BUS_WIDTH_1:
		iowrite16(SDHC_CARD_OPTION_RETRIES(14) |
				  SDHC_CARD_OPTION_TIMEOUT(14) |
				  SDHC_CARD_OPTION_NOC2 | SDHC_CARD_OPTION_1BIT,
			  host->regs + SDHC_CARD_OPTION);
		break;
	case MMC_BUS_WIDTH_4:
		iowrite16(SDHC_CARD_OPTION_RETRIES(14) |
				  SDHC_CARD_OPTION_TIMEOUT(14) |
				  SDHC_CARD_OPTION_NOC2 | SDHC_CARD_OPTION_4BIT,
			  host->regs + SDHC_CARD_OPTION);
		break;
	}
}

static void __ctr_sdhc_set_ios(struct mmc_host *mmc, struct mmc_ios *ios)
{
	struct ctr_sdhc *host = mmc_priv(mmc);

	switch (ios->power_mode) {
	case MMC_POWER_OFF:
		mdelay(1);
		iowrite16(0, host->regs + SDHC_CARD_CLKCTL);
		return;
	case MMC_POWER_UP:
		break;
	case MMC_POWER_ON:
		mdelay(20);
		break;
	}

	ctr_sdhc_apply_ios(host, ios, true);
}

static void ctr_sdhc_finish_request(struct ctr_sdhc *host)
{
	struct mmc_request *mrq = host->mrq;

	del_timer(&host->timeout_timer);

	host->mrq = NULL;
	host->cmd = NULL;
	host->data = NULL;

	mmc_request_done(host->mmc, mrq);
}

/*
 * Last-resort watchdog. Even with the edge-loss workarounds in the irq
 * paths, a transfer the card silently abandons would hang the requesting
 * thread forever (the controller's own DATATIMEOUT does not always fire).
 * Fail the request instead so the upper layer can retry or recover.
 */
static void ctr_sdhc_timeout(struct timer_list *t)
{
	struct ctr_sdhc *host = from_timer(host, t, timeout_timer);
	unsigned long flags;

	spin_lock_irqsave(&host->lock, flags);
	if (host->mrq) {
		dev_err(host->dev, "request timeout, stat=%08x\n",
			ioread32(host->regs + SDHC_IRQ_STAT));

		/* Note: sg_miter needs no cleanup here -- the FIFO thread only
		 * keeps it active while holding host->lock, which we hold now. */
		if (host->data)
			host->data->error = -ETIMEDOUT;
		if (host->cmd)
			host->cmd->error = -ETIMEDOUT;
		else if (host->mrq->cmd)
			host->mrq->cmd->error = -ETIMEDOUT;

		ctr_sdhc_reset(host);
		if (fail_fast)
			ctr_sdhc_apply_ios(host, &host->mmc->ios, false);
		else
			__ctr_sdhc_set_ios(host->mmc, &host->mmc->ios);
		ctr_sdhc_finish_request(host);
	}
	spin_unlock_irqrestore(&host->lock, flags);
}

static void ctr_sdhc_data_end_irq(struct ctr_sdhc *host)
{
	struct mmc_data *data = host->data;

	host->data = NULL;

	if (!data) {
		dev_warn(host->dev, "Spurious data end IRQ\n");
		return;
	}

	if (data->error == 0)
		data->bytes_xfered = data->blocks * data->blksz;
	else
		data->bytes_xfered = 0;

	dev_dbg(host->dev, "Completed data request xfr=%d\n",
		data->bytes_xfered);

	ctr_sdhc_finish_request(host);
}

/*
 * Move data between the FIFO and the sg list until the controller runs out of
 * things to say. Must be called with host->lock held and host->data set; runs
 * either in the irq thread or, for short blocks, straight from the hard irq
 * handler (see pio_inline_max).
 */
static void ctr_sdhc_pio(struct ctr_sdhc *host)
{
	struct mmc_data *data = host->data;
	struct sg_mapping_iter *sg_miter = &host->sg_miter;
	u8 *buf;
	u32 int_reg;
	int count;

	int remaining;

	for (;;) {
		/*
		 * Drain (read) or fill (write) a whole block per FIFO-ready
		 * IRQ. A block may span several sg segments when the buffer
		 * crosses a page boundary (e.g. the WMI recv netbuf, split
		 * 4 + 124), so loop across segments until the block is done.
		 * Reading only the first segment leaves the rest of the block
		 * stuck in the FIFO and the transfer never signals DATA_END ->
		 * mmc_wait_for_req_done hangs forever.
		 */
		remaining = data->blksz;
		while (remaining > 0 && sg_miter_next(sg_miter)) {
			buf = sg_miter->addr;
			count = min_t(int, sg_miter->length, remaining);

			/*
			 * The FIFO port is 16-bit: an odd count here would
			 * copy count&~1 bytes but account for count, silently
			 * dropping a byte and shifting the rest of the whole
			 * transfer. Never seen with even sg splits (4+124),
			 * but if it ever happens it corrupts SDIO payloads --
			 * scream, then keep word alignment by rounding down.
			 */
			if (WARN_ONCE(count & 1,
				      "odd PIO chunk %d (seg %u, rem %d)\n",
				      count, (unsigned int)sg_miter->length,
				      remaining))
				count &= ~1;
			if (!count)
				break;

			if (data->flags & MMC_DATA_READ)
				ioread16_rep(host->regs + SDHC_DATA16_FIFO_PORT,
					     buf, count >> 1);
			else
				iowrite16_rep(host->regs + SDHC_DATA16_FIFO_PORT,
					      buf, count >> 1);

			sg_miter->consumed = count;
			remaining -= count;
		}

		/*
		 * sg ran dry mid-block: the FIFO still holds 'remaining'
		 * bytes this loop will never drain. The transfer is already
		 * lost -- make it loud instead of a silent hang/corruption.
		 */
		WARN_ONCE(remaining > 0 && remaining < data->blksz,
			  "sg exhausted mid-block, %d bytes stranded\n",
			  remaining);

		/*
		 * Edge-loss catch: DATA_END (or the next block's RX_READY/
		 * TX_REQUEST) may have latched while we were moving data with
		 * the irq line still high, producing no new edge. Pick those
		 * events up here instead of waiting for an interrupt that
		 * will never come.
		 */
		int_reg = ioread32(host->regs + SDHC_IRQ_STAT);
		if (!(int_reg & (SDHC_STAT_DATA_END | SDHC_STAT_CMDRESPEND |
				 SDHC_STAT_RX_READY | SDHC_STAT_TX_REQUEST)))
			break;

		iowrite32(~(int_reg & SDHC_DEFAULT_IRQMASK),
			  host->regs + SDHC_IRQ_STAT);

		if (int_reg & SDHC_STAT_CMDRESPEND)
			ctr_sdhc_respend_irq(host);

		if (int_reg & SDHC_STAT_DATA_END) {
			sg_miter_stop(sg_miter);
			ctr_sdhc_data_end_irq(host);
			return;
		}

		/* RX_READY/TX_REQUEST for the next block: go around again */
		data = host->data;
		if (!data)
			break;
	}
	sg_miter_stop(sg_miter);
}

static irqreturn_t ctr_sdhc_thread_irq(int irq, void *dev_id)
{
	struct ctr_sdhc *host = dev_id;
	unsigned long flags;
	irqreturn_t ret = IRQ_HANDLED;

	spin_lock_irqsave(&host->lock, flags);

	if (host->data) {
		ctr_sdhc_pio(host);
	} else {
		dev_warn(host->dev, "Spurious Data IRQ\n");
		if (host->cmd) {
			host->cmd->error = -EIO;
			host->cmd = NULL;
			ctr_sdhc_finish_request(host);
		}
		ret = IRQ_NONE;
	}

	spin_unlock_irqrestore(&host->lock, flags);
	return ret;
}

static void ctr_sdhc_respend_irq(struct ctr_sdhc *host)
{
	struct mmc_command *cmd = host->cmd;
	u32 response[4], *respbuf, i, reg;

	if (!host->cmd) {
		dev_err(host->dev, "Spurious CMD irq\n");
		return;
	}

	respbuf = (u32*)cmd->resp;
	host->cmd = NULL;

	for (i = 0, reg = SDHC_CMD_RESPONSE; i < 4; i++, reg += 4)
		response[i] = ioread32(host->regs + reg);

	if (cmd->flags & MMC_RSP_PRESENT && cmd->flags & MMC_RSP_136) {
		respbuf[0] = (response[3] << 8) | (response[2] >> 24);
		respbuf[1] = (response[2] << 8) | (response[1] >> 24);
		respbuf[2] = (response[1] << 8) | (response[0] >> 24);
		respbuf[3] = response[0] << 8;
	} else if (cmd->flags & MMC_RSP_PRESENT) {
		respbuf[0] = response[0];
	}

	dev_dbg(host->dev, "Command IRQ complete %d %d %x\n", cmd->opcode,
		cmd->error, cmd->flags);

	/* If there is data to handle we will
	 * finish the request in the data end irq handler.*/
	if (host->data)
		return;

	ctr_sdhc_finish_request(host);
}

static irqreturn_t ctr_sdhc_irq(int irq, void *dev_id)
{
	struct ctr_sdhc *host = dev_id;
	u32 int_reg, int_data;
	int error, loops = 0, ret = IRQ_NONE;

	spin_lock(&host->lock);

	/*
	 * The GIC line is edge-triggered: a status bit that latches while the
	 * line is already high (e.g. RX_READY landing between the status read
	 * and the ack write of a CMDRESPEND) generates no new edge and is lost
	 * forever -- observed as a read whose RX_READY never "arrives" and a
	 * request that hangs. Keep re-reading the status until no actionable
	 * bit remains before leaving the handler.
	 */
	while (loops++ < 16) {
		error = 0;
		int_reg = ioread32(host->regs + SDHC_IRQ_STAT);
		int_data = ioread16(host->regs + SDHC_DATA32_CTL);

		dev_dbg(host->dev, "IRQ status: %x\n", int_reg);

		if (!(int_reg & SDHC_DEFAULT_IRQMASK))
			break;

		ret = IRQ_HANDLED;

		/*
		 * Ack only what this pass will actually handle. When we are
		 * about to wake the FIFO thread, CMDRESPEND/DATA_END stay
		 * unacked (line stays high) so the thread's tail loop can
		 * still see and process them -- acking them here would
		 * swallow the event and hang the request.
		 */
		{
			u32 ack = int_reg & SDHC_DEFAULT_IRQMASK;

			if (int_reg & (SDHC_STAT_RX_READY | SDHC_STAT_TX_REQUEST))
				ack &= ~(SDHC_STAT_CMDRESPEND | SDHC_STAT_DATA_END);
			iowrite32(~ack, host->regs + SDHC_IRQ_STAT);
		}

		if (int_reg & (SDHC_STAT_CARDREMOVE | SDHC_STAT_CARDINSERT)) {
			if (int_reg & SDHC_STAT_CARDPRESENT)
				ctr_sdhc_reset(host);
			mmc_detect_change(host->mmc, 1);
		}

		if (int_reg & SDHC_ERR_CMD_TIMEOUT) {
			error = -ETIMEDOUT;
		} else if (int_reg & SDHC_ERR_CRC_FAIL) {
			error = -EILSEQ;
		} else if (int_reg & SDHC_ERR_MASK) {
			dev_err(host->dev, "buffer error: %08X\n",
				int_reg & SDHC_ERR_MASK);
			dev_err(host->dev, "detail error status %08X\n",
				ioread32(host->regs + SDHC_ERROR_STATUS));
			error = -EIO;
		}

		if (error) {
			if (host->cmd)
				host->cmd->error = error;

			if (!fail_fast) {
				/*
				 * Baseline: recovery is the watchdog's job, and
				 * a timed-out command still falls through below
				 * so a CMDRESPEND latched alongside the error
				 * completes the request. Breaking out here
				 * instead left it pending until the watchdog --
				 * which is exactly how this path got wedged.
				 */
				if (error != -ETIMEDOUT) {
					ctr_sdhc_reset(host);
					__ctr_sdhc_set_ios(host->mmc,
							   &host->mmc->ios);
					break;
				}
			} else {
				/*
				 * Put the controller back in a known state
				 * before releasing the request -- what the
				 * watchdog used to do on this path, and what
				 * the next command needs after an aborted one.
				 */
				ctr_sdhc_reset(host);
				ctr_sdhc_apply_ios(host, &host->mmc->ios,
						   false);

				/*
				 * A request that errored out is finished, and
				 * nothing downstream would ever say so: a
				 * failed command raises no CMDRESPEND and a
				 * killed transfer no DATA_END. It used to sit
				 * here until the 5 s watchdog swept it up,
				 * stalling the mmc queue behind every failed
				 * probe -- and card detection issues several
				 * of those by design.
				 */
				if (host->mrq) {
					if (host->data) {
						sg_miter_stop(&host->sg_miter);
						host->data->bytes_xfered = 0;
						host->data = NULL;
					}
					host->cmd = NULL;
					ctr_sdhc_finish_request(host);
				}
				break;
			}
		}

		if (int_reg & (SDHC_STAT_RX_READY | SDHC_STAT_TX_REQUEST)) {
			/*
			 * Short blocks are cheaper to copy right here than to
			 * hand over to the irq thread -- see pio_inline_max.
			 */
			if (host->data && pio_inline_max > 0 &&
			    host->data->blksz <= (unsigned int)pio_inline_max)
				ctr_sdhc_pio(host);
			else
				ret = IRQ_WAKE_THREAD;
			break;
		}

		if (int_reg & SDHC_STAT_CMDRESPEND)
			ctr_sdhc_respend_irq(host);

		if (int_reg & SDHC_STAT_DATA_END)
			ctr_sdhc_data_end_irq(host);
	}

	spin_unlock(&host->lock);
	return ret;
}

static irqreturn_t ctr_sdhc_sdio_irq(int irq, void *data)
{
	struct ctr_sdhc *host = data;
	u16 stat = ioread16(host->regs + SDHC_CARD_IRQ_STAT);

	if (!(stat & SDHC_SDIO_STAT_IOIRQ))
		return IRQ_NONE;

	iowrite16(ctr_sdhc_sdio_ack(host, stat), host->regs + SDHC_CARD_IRQ_STAT);
	host->sdio_irq_count++;

	/* masks the line; the mmc irq thread re-arms it once it is done */
	mmc_signal_sdio_irq(host->mmc);
	return IRQ_HANDLED;
}

static void ctr_sdhc_sdio_poll(struct timer_list *t)
{
	struct ctr_sdhc *host = from_timer(host, t, sdio_timer);

	if (!sdio_irq_claimed(host->mmc) || sdio_poll_ms <= 0)
		return;

	/*
	 * Only kick when the line is currently armed: if it is masked the irq
	 * thread is already mid-flight and will re-arm on its way out.
	 */
	if (host->sdio_irq_on)
		mmc_signal_sdio_irq(host->mmc);

	mod_timer(&host->sdio_timer, jiffies + msecs_to_jiffies(sdio_poll_ms));
}

static void ctr_sdhc_start_cmd(struct ctr_sdhc *host, struct mmc_command *cmd)
{
	struct mmc_data *data = host->data;
	int c = cmd->opcode;

	dev_dbg(host->dev, "Command opcode: %d\n", cmd->opcode);

	if (cmd->opcode == MMC_STOP_TRANSMISSION) {
		iowrite16(SDHC_STOP_INTERNAL_ISSUE,
			  host->regs + SDHC_STOP_INTERNAL);

		cmd->resp[0] = cmd->opcode;
		cmd->resp[1] = 0;
		cmd->resp[2] = 0;
		cmd->resp[3] = 0;

		ctr_sdhc_finish_request(host);
		return;
	}

	switch (mmc_resp_type(cmd)) {
	case MMC_RSP_NONE:
		c |= SDHC_CMDRSP_NONE;
		break;
	case MMC_RSP_R1:
		c |= SDHC_CMDRSP_R1;
		break;
	case MMC_RSP_R1B:
		c |= SDHC_CMDRSP_R1B;
		break;
	case MMC_RSP_R2:
		c |= SDHC_CMDRSP_R2;
		break;
	case MMC_RSP_R3:
		c |= SDHC_CMDRSP_R3;
		break;

	default:
		dev_err(host->dev, "Unknown response type %d\n",
			mmc_resp_type(cmd));
		break;
	}

	host->cmd = cmd;

	if (cmd->opcode == SD_IO_RW_EXTENDED)
		c |= SDHC_CMD_SECURE;

	if (cmd->opcode == SD_IO_RW_DIRECT)
		c |= SDHC_CMD_SECURE;

	if (cmd->opcode == MMC_APP_CMD)
		c |= SDHC_CMDTYPE_APP;

	if (cmd->opcode == MMC_GO_IDLE_STATE)
		c |= SDHC_CMDRSP_NONE;

	if (data) {
		c |= SDHC_CMD_DATA_XFER;

		if (data->blocks > 0) {
			iowrite16(SDHC_STOP_INTERNAL_ENABLE,
				  host->regs + SDHC_STOP_INTERNAL);
			c |= SDHC_CMD_DATA_MULTI;
		} else {
			iowrite16(0, host->regs + SDHC_STOP_INTERNAL);
		}

		if (data->flags & MMC_DATA_READ)
			c |= SDHC_CMD_DATA_READ;
	}

	iowrite32(cmd->arg, host->regs + SDHC_CMD_PARAM);
	iowrite16(c, host->regs + SDHC_CMD);
}

static void ctr_sdhc_start_data(struct ctr_sdhc *host, struct mmc_data *data)
{
	unsigned int flags = SG_MITER_ATOMIC;

	dev_dbg(host->dev,
		"setup data transfer: blocksize %08x "
		"nr_blocks %d, offset: %08x\n",
		data->blksz, data->blocks, data->sg->offset);

	host->data = data;

	if (data->flags & MMC_DATA_READ)
		flags |= SG_MITER_TO_SG;
	else
		flags |= SG_MITER_FROM_SG;

	sg_miter_start(&host->sg_miter, data->sg, data->sg_len, flags);

	iowrite16(data->blksz, host->regs + SDHC_DATA16_BLK_LEN);
	iowrite16(data->blocks, host->regs + SDHC_DATA16_BLK_CNT);
}

/* Process requests from the MMC layer */
static void ctr_sdhc_request(struct mmc_host *mmc, struct mmc_request *mrq)
{
	struct ctr_sdhc *host = mmc_priv(mmc);
	unsigned long flags;

	if (!(ioread16(host->regs + SDHC_IRQ_STAT) & SDHC_STAT_CARDPRESENT)) {
		mrq->cmd->error = -ENOMEDIUM;
		mmc_request_done(mmc, mrq);
		return;
	}

	spin_lock_irqsave(&host->lock, flags);

	WARN_ON(host->mrq != NULL);

	host->mrq = mrq;

	mod_timer(&host->timeout_timer, jiffies + 5 * HZ);

	if (mrq->data)
		ctr_sdhc_start_data(host, mrq->data);

	ctr_sdhc_start_cmd(host, mrq->cmd);

	spin_unlock_irqrestore(&host->lock, flags);
}

static void ctr_sdhc_set_ios(struct mmc_host *mmc, struct mmc_ios *ios)
{
	struct ctr_sdhc *host = mmc_priv(mmc);
	unsigned long flags;

	spin_lock_irqsave(&host->lock, flags);
	__ctr_sdhc_set_ios(mmc, ios);
	spin_unlock_irqrestore(&host->lock, flags);
}

static int ctr_sdhc_get_ro(struct mmc_host *mmc)
{
	struct ctr_sdhc *host = mmc_priv(mmc);
	return !(ioread16(host->regs + SDHC_IRQ_STAT) & SDHC_STAT_WRITEPROT);
}

static int ctr_sdhc_get_cd(struct mmc_host *mmc)
{
	struct ctr_sdhc *host = mmc_priv(mmc);
	return !!(ioread16(host->regs + SDHC_IRQ_STAT) & SDHC_STAT_CARDPRESENT);
}

static void ctr_sdhc_enable_sdio_irq(struct mmc_host *mmc, int enable)
{
	struct ctr_sdhc *host = mmc_priv(mmc);
	/*
	 * Match the finished (sdhc-driver branch) approach: acknowledge any
	 * pending card interrupt and set the mask only. Writing CARD_IRQ_CTL
	 * (as the old code did) puts the controller in a state that stalls the
	 * next data transfer -> a WMI command write hangs right after the
	 * SDIO IRQ is enabled.
	 */
	ctr_sdhc_sdio_arm(host, enable);

	if (!enable) {
		host->sdio_irq_on = false;
		return;
	}

	host->sdio_irq_on = true;
	if (sdio_poll_ms > 0)
		mod_timer(&host->sdio_timer,
			  jiffies + msecs_to_jiffies(sdio_poll_ms));

	/*
	 * Unmasking a line the card still holds asserted produces no new edge
	 * at the GIC, so the very interrupt we just re-armed for would never be
	 * delivered. Catch that here and hand it straight back to the core.
	 */
	if (ioread16(host->regs + SDHC_CARD_IRQ_STAT) & SDHC_SDIO_STAT_IOIRQ)
		mmc_signal_sdio_irq(mmc);
}

static const struct mmc_host_ops ctr_sdhc_ops = {
	.request = ctr_sdhc_request,
	.set_ios = ctr_sdhc_set_ios,
	.get_ro = ctr_sdhc_get_ro,
	.get_cd = ctr_sdhc_get_cd,
	.enable_sdio_irq = ctr_sdhc_enable_sdio_irq,
};

#ifdef CONFIG_PM_SLEEP
static int ctr_sdhc_pm_suspend(struct device *dev)
{
	struct ctr_sdhc *host = dev_get_drvdata(dev);

	del_timer_sync(&host->sdio_timer);
	iowrite32(~0, host->regs + SDHC_IRQ_MASK);
	iowrite16(0, host->regs + SDHC_CARD_CLKCTL);
	return 0;
}

static int ctr_sdhc_pm_resume(struct device *dev)
{
	struct ctr_sdhc *host = dev_get_drvdata(dev);
	ctr_sdhc_reset(host);
	return 0;
}
#endif /* CONFIG_PM_SLEEP */

/* Power up the AR6014 wireless module: CFG11_WIFICNT bit0 + wifi-enable GPIO */
static int ctr_sdhc_wifi_power_up(struct device *dev)
{
	struct regmap *cfg;
	struct gpio_desc *wifi_en;

	wifi_en = devm_gpiod_get_optional(dev, "wifi-enable", GPIOD_OUT_HIGH);
	if (IS_ERR(wifi_en)) {
		if (PTR_ERR(wifi_en) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		dev_warn(dev, "wifi-enable gpio unavailable: %ld\n",
			 PTR_ERR(wifi_en));
	}

	cfg = syscon_regmap_lookup_by_phandle(dev->of_node,
					      "nintendo,cfg11-syscon");
	if (!IS_ERR(cfg))
		regmap_update_bits(cfg, CFG11_WIFICNT, CFG11_WIFICNT_ENABLE,
				   CFG11_WIFICNT_ENABLE);
	else
		dev_warn(dev, "no cfg11 syscon, skipping WIFICNT enable\n");

	msleep(30);
	return 0;
}

static int ctr_sdhc_probe(struct platform_device *pdev)
{
	int ret;
	struct clk *sdclk;
	struct device *dev;
	struct mmc_host *mmc;
	unsigned long clkrate;
	struct ctr_sdhc *host;

	dev = &pdev->dev;

	ret = ctr_sdhc_wifi_power_up(dev);
	if (ret)
		return ret;

	sdclk = devm_clk_get(dev, NULL);
	if (IS_ERR(sdclk))
		return PTR_ERR(sdclk);

	ret = clk_prepare_enable(sdclk);
	if (ret)
		return ret;
	clkrate = clk_get_rate(sdclk);

	mmc = mmc_alloc_host(sizeof(struct ctr_sdhc), dev);
	if (!mmc)
		return -ENOMEM;

	host = mmc_priv(mmc);
	host->mmc = mmc;
	host->sdclk = sdclk;

	host->dev = dev;
	platform_set_drvdata(pdev, host);

	host->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(host->regs)) {
		ret = -ENOMEM;
		goto free_mmc;
	}

	mmc->ops = &ctr_sdhc_ops;
	/*
	 * MMC_CAP_SDIO_IRQ closes the card-irq mask/unmask cycle (see
	 * sdio_hw_irq): without it the core never re-arms the line after the
	 * first interrupt, and it falls back to a 10 ms CCCR poll whose cost
	 * dominated CPU time whenever the wifi interface was up. The
	 * sdio_poll_ms timer keeps a lost edge from turning into a stall.
	 */
	mmc->caps = MMC_CAP_4_BIT_DATA;
	if (sdio_hw_irq)
		mmc->caps |= MMC_CAP_SDIO_IRQ;
	mmc->ocr_avail = MMC_VDD_32_33;
	mmc->max_blk_size = 0x200;
	mmc->max_blk_count = 0xFFFF;

	mmc->f_min = clkrate / 512;
	mmc->f_max = clkrate / 2;

	spin_lock_init(&host->lock);
	timer_setup(&host->timeout_timer, ctr_sdhc_timeout, 0);
	timer_setup(&host->sdio_timer, ctr_sdhc_sdio_poll, 0);

	ctr_sdhc_reset(host);

	ret = devm_request_threaded_irq(dev, platform_get_irq(pdev, 0),
					ctr_sdhc_irq, ctr_sdhc_thread_irq,
					IRQF_SHARED, DRIVER_NAME, host);
	if (ret)
		goto free_mmc;

	ret = devm_request_irq(dev, platform_get_irq(pdev, 1),
			       ctr_sdhc_sdio_irq, 0, DRIVER_NAME, host);
	if (ret)
		goto free_mmc;

	mmc_add_host(mmc);
	pm_suspend_ignore_children(&pdev->dev, 1);
	return 0;

free_mmc:
	mmc_free_host(mmc);
	return ret;
}

static const struct dev_pm_ops ctr_sdhc_pm_ops = { SET_SYSTEM_SLEEP_PM_OPS(
	ctr_sdhc_pm_suspend, ctr_sdhc_pm_resume) };

static const struct of_device_id ctr_sdhc_of_match[] = {
	{ .compatible = "nintendo," DRIVER_NAME },
	{},
};
MODULE_DEVICE_TABLE(of, ctr_sdhc_of_match);

static struct platform_driver ctr_sdhc_driver = {
	.probe = ctr_sdhc_probe,

	.driver = { .name = DRIVER_NAME,
		    .owner = THIS_MODULE,
		    .of_match_table = of_match_ptr(ctr_sdhc_of_match),
		    .pm = &ctr_sdhc_pm_ops },
};

module_platform_driver(ctr_sdhc_driver);

MODULE_DESCRIPTION("Nintendo 3DS SDHC driver");
MODULE_AUTHOR("Santiago Herrera");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:" DRIVER_NAME);
