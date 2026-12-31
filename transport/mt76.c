// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2021 Severin von Wnuck-Lipinski <severinvonw@outlook.de>
 */

#include <linux/slab.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/usb.h>
#include <linux/firmware.h>
#include <linux/ieee80211.h>
#include <linux/overflow.h>

#include "mt76.h"

/* bulk transfer timeout in ms */
#define XONE_MT_USB_TIMEOUT 1000

#define XONE_MT_POLL_RETRIES 50

/* give up after this time if reads fail, each one can take a second */
#define XONE_MT_POLL_ERR_TIMEOUT msecs_to_jiffies(2000)

#define XONE_MT_RF_PATCH 0x0130
#define XONE_MT_FW_LOAD_IVB 0x12
#define XONE_MT_FW_ILM_OFFSET 0x080000
#define XONE_MT_FW_DLM_OFFSET 0x110800
#define XONE_MT_FW_CHUNK_SIZE 0x3800

/* wireless channel bands */
#define XONE_MT_CH_2G_LOW 0x01
#define XONE_MT_CH_2G_MID 0x02
#define XONE_MT_CH_2G_HIGH 0x03
#define XONE_MT_CH_5G_LOW 0x01
#define XONE_MT_CH_5G_HIGH 0x02

#define XONE_MT_WCID_KEY_LEN 16

#define XONE_MT_MAX_RESP_MISSES 3

/* commands specific to the dongle's firmware */
enum xone_mt76_ms_command {
	XONE_MT_SET_MAC_ADDRESS = 0x00,
	XONE_MT_ADD_CLIENT = 0x01,
	XONE_MT_REMOVE_CLIENT = 0x02,
	XONE_MT_SET_IDLE_TIME = 0x05,
	XONE_MT_SET_CHAN_CANDIDATES = 0x07,
};

enum xone_mt76_wow_feature {
	XONE_MT_WOW_ENABLE = 0x01,
	XONE_MT_WOW_TRAFFIC = 0x03,
};

enum xone_mt76_wow_traffic {
	XONE_MT_WOW_TO_FIRMWARE = 0x00,
	XONE_MT_WOW_TO_HOST = 0x01,
};

struct xone_mt76_msg_load_cr {
	u8 mode;
	u8 temperature;
	u8 channel;
	u8 padding;
} __packed;

struct xone_mt76_msg_switch_channel {
	u8 channel;
	u8 padding1[3];
	__le16 tx_rx_setting;
	u8 padding2[10];
	u8 bandwidth;
	u8 tx_power;
	u8 scan;
	u8 unknown;
} __packed;

static char override_mac[ETH_ALEN] = { 0 };
module_param_array(override_mac, byte, NULL, 0444);
MODULE_PARM_DESC(override_mac, "Override MAC address (6 bytes), helps deconflict counterfeit adapters");

static ushort channel_param;
module_param_named(channel, channel_param, ushort, 0444);
MODULE_PARM_DESC(channel, "Wireless channel to use instead of automatic selection, also while pairing (0 = automatic). Valid: 1, 6, 11, 36, 40, 44, 48, 149, 153, 157, 161, 165");

static int xone_mt76_read_register(struct xone_mt76 *mt, u32 addr, u32 *val)
{
	u8 req = MT_VEND_MULTI_READ;
	int ret;

	if (addr & MT_VEND_TYPE_CFG) {
		req = MT_VEND_READ_CFG;
		addr &= ~MT_VEND_TYPE_CFG;
	}

	ret = usb_control_msg(mt->udev, usb_rcvctrlpipe(mt->udev, 0), req,
			      USB_DIR_IN | USB_TYPE_VENDOR, addr >> 16, addr,
			      mt->control_data, sizeof(*mt->control_data),
			      XONE_MT_USB_TIMEOUT);
	if (ret == sizeof(*mt->control_data)) {
		*val = le32_to_cpu(*mt->control_data);
		return 0;
	}

	if (ret >= 0)
		ret = -EREMOTEIO;

	dev_err(mt->dev, "%s: control message failed: %d\n", __func__, ret);
	return ret;
}

static int xone_mt76_write_register(struct xone_mt76 *mt, u32 addr, u32 val)
{
	u8 req = MT_VEND_MULTI_WRITE;
	int ret;

	if (addr & MT_VEND_TYPE_CFG) {
		req = MT_VEND_WRITE_CFG;
		addr &= ~MT_VEND_TYPE_CFG;
	}

	*mt->control_data = cpu_to_le32(val);

	ret = usb_control_msg(mt->udev, usb_sndctrlpipe(mt->udev, 0), req,
			      USB_DIR_OUT | USB_TYPE_VENDOR, addr >> 16, addr,
			      mt->control_data, sizeof(*mt->control_data),
			      XONE_MT_USB_TIMEOUT);
	if (ret == sizeof(*mt->control_data))
		return 0;

	if (ret >= 0)
		ret = -EREMOTEIO;

	dev_err(mt->dev, "%s: control message failed: %d\n", __func__, ret);
	return ret;
}

static int xone_mt76_load_ivb(struct xone_mt76 *mt)
{
	/* load interrupt vector block */
	return usb_control_msg(mt->udev, usb_sndctrlpipe(mt->udev, 0),
			       MT_VEND_DEV_MODE, USB_DIR_OUT | USB_TYPE_VENDOR,
			       XONE_MT_FW_LOAD_IVB, 0, NULL, 0,
			       XONE_MT_USB_TIMEOUT);
}

/* a failed read doesn't count as a match, but the next one may work */
static int xone_mt76_poll(struct xone_mt76 *mt, u32 offset, u32 mask, u32 val)
{
	unsigned long end = jiffies + XONE_MT_POLL_ERR_TIMEOUT;
	int i, err;
	u32 reg;

	for (i = 0; i < XONE_MT_POLL_RETRIES; i++) {
		err = xone_mt76_read_register(mt, offset, &reg);
		if (!err && (reg & mask) == val)
			return 0;

		if (err == -ENODEV || (err && time_after(jiffies, end)))
			return err;

		usleep_range(10000, 20000);
	}

	return err ? err : -ETIMEDOUT;
}

static int xone_mt76_read_efuse(struct xone_mt76 *mt, u16 addr,
				void *data, int len)
{
	u32 ctrl, offset, val;
	__le32 data_le;
	int i, err, remaining;

	err = xone_mt76_read_register(mt, MT_EFUSE_CTRL, &ctrl);
	if (err)
		return err;

	ctrl &= ~(MT_EFUSE_CTRL_AIN | MT_EFUSE_CTRL_MODE);
	ctrl |= MT_EFUSE_CTRL_KICK;
	ctrl |= FIELD_PREP(MT_EFUSE_CTRL_AIN, addr & ~0x0f);
	ctrl |= FIELD_PREP(MT_EFUSE_CTRL_MODE, MT_EE_READ);

	err = xone_mt76_write_register(mt, MT_EFUSE_CTRL, ctrl);
	if (err)
		return err;

	err = xone_mt76_poll(mt, MT_EFUSE_CTRL, MT_EFUSE_CTRL_KICK, 0);
	if (err)
		return err;

	for (i = 0; i < len; i += sizeof(u32)) {
		/* block data offset (multiple of 32 bits) */
		offset = (addr & GENMASK(3, 2)) + i;
		err = xone_mt76_read_register(mt, MT_EFUSE_DATA_BASE + offset,
					      &val);
		if (err)
			return err;

		remaining = min_t(int, len - i, sizeof(u32));

		/* the callers expect the bytes as they are in the EFUSE */
		data_le = cpu_to_le32(val);
		memcpy(data + i, &data_le, remaining);
	}

	return 0;
}

struct sk_buff *xone_mt76_alloc_message(int len, gfp_t gfp)
{
	struct sk_buff *skb;

	/* up to 4 bytes of padding */
	skb = alloc_skb(MT_CMD_HDR_LEN + len + sizeof(u32) + MT_CMD_HDR_LEN,
			gfp);
	if (!skb)
		return NULL;

	skb_reserve(skb, MT_CMD_HDR_LEN);

	return skb;
}

static void xone_mt76_prep_message(struct sk_buff *skb, u32 info)
{
	int len, pad;

	/* padding and trailer */
	len = round_up(skb->len, sizeof(u32));
	pad = len - skb->len + MT_CMD_HDR_LEN;

	put_unaligned_le32(info | FIELD_PREP(MT_MCU_MSG_LEN, len),
			   skb_push(skb, MT_CMD_HDR_LEN));
	memset(skb_put(skb, pad), 0, pad);
}

static void xone_mt76_prep_command_seq(struct sk_buff *skb,
				       enum mt76_mcu_cmd cmd, u8 seq)
{
	xone_mt76_prep_message(skb, MT_MCU_MSG_TYPE_CMD |
			       FIELD_PREP(MT_MCU_MSG_PORT, MT_CPU_TX_PORT) |
			       FIELD_PREP(MT_MCU_MSG_CMD_TYPE, cmd) |
			       FIELD_PREP(MT_MCU_MSG_CMD_SEQ, seq));
}

void xone_mt76_prep_command(struct sk_buff *skb, enum mt76_mcu_cmd cmd)
{
	xone_mt76_prep_command_seq(skb, cmd, 0);
}

int xone_mt76_init(struct xone_mt76 *mt)
{
	mt->control_data = devm_kzalloc(mt->dev, sizeof(*mt->control_data),
					GFP_KERNEL);
	if (!mt->control_data)
		return -ENOMEM;

	mutex_init(&mt->resp_lock);
	init_waitqueue_head(&mt->resp_wait);

	return 0;
}

/* called from the IN URB completion for a command response */
void xone_mt76_handle_response(struct xone_mt76 *mt, u8 seq,
			       enum xone_mt76_event evt)
{
	WRITE_ONCE(mt->resp, evt << 8 | seq);
	wake_up(&mt->resp_wait);
}

/*
 * The MCU queues commands without any flow control: the bulk transfer
 * completes as soon as the command is buffered, not once it has been run.
 * Some commands take a while (radio calibration takes about 40 ms), and
 * when too many commands pile up behind them, the MCU stops responding
 * until the dongle is power cycled.
 *
 * While wait_resp is set, a command is sent with a sequence number, which
 * makes the MCU send a response once it has run the command, and the next
 * command is only sent after that. The responses arrive through the IN
 * URBs, so this only works while they are submitted. Firmware chunks and
 * client commands (cmd 0) are sent without a sequence number.
 *
 * After a warm restart, the response to the first command is sometimes
 * missing, while the following commands get theirs. Only if several
 * responses in a row don't come, stop waiting for the rest of the sequence
 * and carry on as before.
 */
static int __xone_mt76_send_command(struct xone_mt76 *mt, struct sk_buff *skb,
				    enum mt76_mcu_cmd cmd, bool wait)
{
	bool locked = false;
	u8 seq = 0;
	u16 resp;
	int err;

	if (wait && cmd && READ_ONCE(mt->wait_resp)) {
		mutex_lock(&mt->resp_lock);
		locked = true;
	}

	/* another command may have stopped the waiting meanwhile */
	if (locked && READ_ONCE(mt->wait_resp)) {
		/* 4-bit sequence number, 0 means no response */
		seq = mt->last_seq % 15 + 1;
		mt->last_seq = seq;
		WRITE_ONCE(mt->resp, 0);
	}

	xone_mt76_prep_command_seq(skb, cmd, seq);

	err = usb_bulk_msg(mt->udev, usb_sndbulkpipe(mt->udev, XONE_MT_EP_OUT),
			   skb->data, skb->len, NULL, XONE_MT_USB_TIMEOUT);
	consume_skb(skb);

	if (seq && !err) {
		if (wait_event_timeout(mt->resp_wait,
				       ((resp = READ_ONCE(mt->resp)) & 0xff) == seq,
				       msecs_to_jiffies(XONE_MT_USB_TIMEOUT))) {
			mt->resp_misses = 0;
			/* it isn't known if this is fatal, so only report it */
			if (resp >> 8 != XONE_MT_EVT_CMD_DONE)
				dev_warn(mt->dev,
					 "%s: command %d failed: event %u\n",
					 __func__, cmd, resp >> 8);
		} else if (++mt->resp_misses < XONE_MT_MAX_RESP_MISSES) {
			dev_dbg(mt->dev, "%s: no response to command %d\n",
				__func__, cmd);
		} else {
			dev_info(mt->dev,
				 "%s: no response to %d commands in a row (last %d), not waiting\n",
				 __func__, mt->resp_misses, cmd);
			WRITE_ONCE(mt->wait_resp, false);
		}
	}

	if (locked)
		mutex_unlock(&mt->resp_lock);

	return err;
}

static int xone_mt76_send_command(struct xone_mt76 *mt, struct sk_buff *skb,
				  enum mt76_mcu_cmd cmd)
{
	return __xone_mt76_send_command(mt, skb, cmd, true);
}

static int xone_mt76_send_wlan(struct xone_mt76 *mt, struct sk_buff *skb)
{
	struct mt76_txwi txwi = {};
	int err;

	/* wait for acknowledgment */
	/* ignore wireless client identifier (WCID) */
	txwi.flags = cpu_to_le16(FIELD_PREP(MT_TXWI_FLAGS_MPDU_DENSITY,
					    IEEE80211_HT_MPDU_DENSITY_4));
	txwi.rate = cpu_to_le16(FIELD_PREP(MT_RXWI_RATE_PHY, MT_PHY_TYPE_OFDM));
	txwi.ack_ctl = MT_TXWI_ACK_CTL_REQ;
	txwi.wcid = 0xff;
	txwi.len_ctl = cpu_to_le16(skb->len);

	memcpy(skb_push(skb, sizeof(txwi)), &txwi, sizeof(txwi));

	/* enhanced distributed channel access (EDCA) */
	/* wireless information valid (WIV) */
	xone_mt76_prep_message(skb,
			       FIELD_PREP(MT_TXD_INFO_DPORT, MT_WLAN_PORT) |
			       FIELD_PREP(MT_TXD_INFO_QSEL, MT_QSEL_EDCA) |
			       MT_TXD_INFO_WIV |
			       MT_TXD_INFO_80211);

	err = usb_bulk_msg(mt->udev, usb_sndbulkpipe(mt->udev, XONE_MT_EP_OUT),
			   skb->data, skb->len, NULL, XONE_MT_USB_TIMEOUT);
	consume_skb(skb);

	return err;
}

static int xone_mt76_select_function(struct xone_mt76 *mt,
				     enum mt76_mcu_function func, u32 val)
{
	struct sk_buff *skb;

	skb = xone_mt76_alloc_message(sizeof(u32) * 2, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	put_unaligned_le32(func, skb_put(skb, sizeof(u32)));
	put_unaligned_le32(val, skb_put(skb, sizeof(u32)));

	/* selects where responses go, so don't wait for one (like mt76) */
	return __xone_mt76_send_command(mt, skb, MT_CMD_FUN_SET_OP,
					func != MT_Q_SELECT);
}

static int xone_mt76_load_cr(struct xone_mt76 *mt, enum mt76_mcu_cr_mode mode)
{
	struct sk_buff *skb;
	struct xone_mt76_msg_load_cr msg = {};

	skb = xone_mt76_alloc_message(sizeof(msg), GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	msg.mode = mode;
	skb_put_data(skb, &msg, sizeof(msg));

	return xone_mt76_send_command(mt, skb, MT_CMD_LOAD_CR);
}

static int xone_mt76_send_ms_command(struct xone_mt76 *mt,
				     enum xone_mt76_ms_command cmd,
				     void *data, int len)
{
	struct sk_buff *skb;

	skb = xone_mt76_alloc_message(sizeof(u32) + len, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	put_unaligned_le32(cmd, skb_put(skb, sizeof(u32)));
	skb_put_data(skb, data, len);

	/* send command to Microsoft's proprietary firmware */
	return xone_mt76_send_command(mt, skb, MT_CMD_INIT_GAIN_OP);
}

static int xone_mt76_write_burst(struct xone_mt76 *mt, u32 idx,
				 void *data, int len)
{
	struct sk_buff *skb;

	skb = xone_mt76_alloc_message(sizeof(idx) + len, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	/* register offset in memory */
	put_unaligned_le32(idx + MT_MCU_MEMMAP_WLAN, skb_put(skb, sizeof(idx)));
	skb_put_data(skb, data, len);

	return xone_mt76_send_command(mt, skb, MT_CMD_BURST_WRITE);
}

int xone_mt76_set_led_mode(struct xone_mt76 *mt, enum xone_mt76_led_mode mode)
{
	struct sk_buff *skb;

	skb = xone_mt76_alloc_message(sizeof(u32), GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	put_unaligned_le32(mode, skb_put(skb, sizeof(u32)));

	return xone_mt76_send_command(mt, skb, MT_CMD_LED_MODE_OP);
}

static int xone_mt76_set_power_mode(struct xone_mt76 *mt,
				    enum mt76_mcu_power_mode mode)
{
	struct sk_buff *skb;

	skb = xone_mt76_alloc_message(sizeof(u32), GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	put_unaligned_le32(mode, skb_put(skb, sizeof(u32)));

	return xone_mt76_send_command(mt, skb, MT_CMD_POWER_SAVING_OP);
}

static int xone_mt76_set_wow_enable(struct xone_mt76 *mt, bool enable)
{
	struct sk_buff *skb;

	skb = xone_mt76_alloc_message(sizeof(u32) + sizeof(u8) * 2, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	put_unaligned_le32(XONE_MT_WOW_ENABLE, skb_put(skb, sizeof(u32)));
	skb_put_u8(skb, enable);
	skb_put_u8(skb, mt->channel->index);

	return xone_mt76_send_command(mt, skb, MT_CMD_WOW_FEATURE);
}

static int xone_mt76_set_wow_traffic(struct xone_mt76 *mt,
				     enum xone_mt76_wow_traffic traffic)
{
	struct sk_buff *skb;

	skb = xone_mt76_alloc_message(sizeof(u32) + sizeof(u8), GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	put_unaligned_le32(XONE_MT_WOW_TRAFFIC, skb_put(skb, sizeof(u32)));
	skb_put_u8(skb, traffic);

	return xone_mt76_send_command(mt, skb, MT_CMD_WOW_FEATURE);
}

int xone_mt76_switch_channel(struct xone_mt76 *mt,
			     struct xone_mt76_channel *chan)
{
	struct sk_buff *skb;
	struct xone_mt76_msg_switch_channel msg = {};

	skb = xone_mt76_alloc_message(sizeof(msg), GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	/* select TX and RX stream 1 */
	/* enable or disable scanning (unknown purpose) */
	msg.channel = chan->index;
	msg.tx_rx_setting = cpu_to_le16(0x0101);
	msg.bandwidth = chan->bandwidth;
	msg.tx_power = chan->power;
	msg.scan = chan->scan;
	skb_put_data(skb, &msg, sizeof(msg));

	return xone_mt76_send_command(mt, skb, MT_CMD_SWITCH_CHANNEL_OP);
}

static int xone_mt76_calibrate(struct xone_mt76 *mt,
			       enum mt76_mcu_calibration calib, u32 val)
{
	struct sk_buff *skb;

	skb = xone_mt76_alloc_message(sizeof(u32) * 2, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	put_unaligned_le32(calib, skb_put(skb, sizeof(u32)));
	put_unaligned_le32(val, skb_put(skb, sizeof(u32)));

	return xone_mt76_send_command(mt, skb, MT_CMD_CALIBRATION_OP);
}

static int xone_mt76_send_firmware_part(struct xone_mt76 *mt, u32 offset,
					const u8 *data, u32 len)
{
	struct sk_buff *skb;
	u32 pos, data_len, chunk_len, complete;
	int err;

	for (pos = 0; pos < len; pos += XONE_MT_FW_CHUNK_SIZE) {
		data_len = min_t(u32, len - pos, XONE_MT_FW_CHUNK_SIZE);
		chunk_len = roundup(data_len, sizeof(u32));

		err = xone_mt76_write_register(mt, MT_FCE_DMA_ADDR |
						   MT_VEND_TYPE_CFG,
					       offset + pos);
		if (err)
			return err;

		err = xone_mt76_write_register(mt, MT_FCE_DMA_LEN |
						   MT_VEND_TYPE_CFG,
					       chunk_len << 16);
		if (err)
			return err;

		skb = xone_mt76_alloc_message(data_len, GFP_KERNEL);
		if (!skb)
			return -ENOMEM;

		skb_put_data(skb, data + pos, data_len);

		err = xone_mt76_send_command(mt, skb, 0);
		if (err)
			return err;

		complete = 0xc0000000 | (chunk_len << 16);
		err = xone_mt76_poll(mt, MT_FCE_DMA_LEN | MT_VEND_TYPE_CFG,
				     0xffffffff, complete);
		if (err)
			return err;
	}

	return 0;
}

static int xone_mt76_send_firmware(struct xone_mt76 *mt,
				   const struct firmware *fw)
{
	static const struct {
		u32 addr;
		u32 val;
	} setup[] = {
		{ MT_USB_U3DMA_CFG | MT_VEND_TYPE_CFG,
		  MT_USB_DMA_CFG_TX_BULK_EN | MT_USB_DMA_CFG_RX_BULK_EN },
		{ MT_FCE_PSE_CTRL, 0x01 },
		{ MT_TX_CPU_FROM_FCE_BASE_PTR, 0x00400230 },
		{ MT_TX_CPU_FROM_FCE_MAX_COUNT, 0x01 },
		{ MT_TX_CPU_FROM_FCE_CPU_DESC_IDX, 0x01 },
		{ MT_FCE_PDMA_GLOBAL_CONF, 0x44 },
		{ MT_FCE_SKIP_FS, 0x03 },
	};
	const struct mt76_fw_header *hdr;
	u32 ilm_len, dlm_len;
	int i, err;

	if (fw->size < sizeof(*hdr))
		return -EINVAL;

	hdr = (const struct mt76_fw_header *)fw->data;
	ilm_len = le32_to_cpu(hdr->ilm_len);
	dlm_len = le32_to_cpu(hdr->dlm_len);

	if (fw->size != size_add(size_add(sizeof(*hdr), ilm_len), dlm_len))
		return -EINVAL;

	dev_dbg(mt->dev, "%s: build=%.16s\n", __func__, hdr->build_time);

	/* configure DMA, enable FCE and packet DMA */
	for (i = 0; i < ARRAY_SIZE(setup); i++) {
		err = xone_mt76_write_register(mt, setup[i].addr, setup[i].val);
		if (err)
			return err;
	}

	/* send instruction local memory */
	err = xone_mt76_send_firmware_part(mt, XONE_MT_FW_ILM_OFFSET,
					   fw->data + sizeof(*hdr), ilm_len);
	if (err)
		return err;

	/* send data local memory */
	return xone_mt76_send_firmware_part(mt, XONE_MT_FW_DLM_OFFSET,
					    fw->data + sizeof(*hdr) + ilm_len,
					    dlm_len);
}

static int xone_mt76_reset_firmware(struct xone_mt76 *mt)
{
	u32 val;
	int i, err;

	err = usb_control_msg(mt->udev, usb_sndctrlpipe(mt->udev, 0),
			      MT_VEND_DEV_MODE, USB_DIR_OUT | USB_TYPE_VENDOR,
			      0x01, 0, NULL, 0, XONE_MT_USB_TIMEOUT);
	if (err)
		return err;

	usleep_range(5000, 10000);

	/*
	 * FCE_DMA_ADDR bit 0, which xone_mt76_load_firmware() polls to see
	 * the firmware start, can stay set for a while after the reset
	 * request. Don't load the new firmware until it clears. A failed
	 * read must not count as cleared.
	 */
	for (i = 0; i < XONE_MT_POLL_RETRIES; i++) {
		err = xone_mt76_read_register(mt, MT_FCE_DMA_ADDR |
						  MT_VEND_TYPE_CFG, &val);
		if (err)
			return err;

		if (!(val & BIT(0)))
			return 0;

		usleep_range(10000, 20000);
	}

	return -ETIMEDOUT;
}

/*
 * A multiple of the endpoints' max packet size: a larger transfer is just
 * read out in several parts.
 */
#define XONE_MT_DRAIN_LEN 0x1000
#define XONE_MT_DRAIN_TIMEOUT msecs_to_jiffies(250)

static int xone_mt76_drain_endpoint(struct xone_mt76 *mt, u8 ep, void *buf)
{
	unsigned long end = jiffies + XONE_MT_DRAIN_TIMEOUT;
	int len, err, total = 0;

	/* until nothing has come for 20 ms, but not forever */
	do {
		len = 0;
		err = usb_bulk_msg(mt->udev, usb_rcvbulkpipe(mt->udev, ep), buf,
				   XONE_MT_DRAIN_LEN, &len, 20);
		total += len;
	} while (!err && time_before(jiffies, end));

	return total;
}

/*
 * The radio may still be on from the previous session, receiving from its
 * controllers, and nothing has read the IN endpoints since. Resetting the
 * MCU in that state can stall the firmware upload, so stop the MAC and read
 * out what's left before the reset.
 *
 * mt76x2u_mac_stop() in mainline waits for the RX page counters to drain
 * instead, because its RX URBs are still submitted and keep reading the
 * endpoint. None are submitted yet here, so the endpoints are read directly.
 */
static int xone_mt76_quiesce(struct xone_mt76 *mt)
{
	void *buf;
	int len, err;

	err = xone_mt76_write_register(mt, MT_MAC_SYS_CTRL, 0);
	if (err)
		return err;

	msleep(20);

	buf = kmalloc(XONE_MT_DRAIN_LEN, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	len = xone_mt76_drain_endpoint(mt, XONE_MT_EP_IN_WLAN, buf);
	len += xone_mt76_drain_endpoint(mt, XONE_MT_EP_IN_CMD, buf);
	kfree(buf);

	if (len)
		dev_dbg(mt->dev, "%s: read out %d bytes\n", __func__, len);

	return 0;
}

/*
 * Wait for about @ms, keeping the USB link busy by sleeping only 10-20 ms
 * between register reads.
 *
 * After the chip has been re-enumerated without losing power (warm reboot,
 * hub port disable/enable), it can drop off the bus on the first access
 * after an idle gap of a few hundred milliseconds when USB 2.0 hardware
 * LPM is enabled. Gaps of 10-20 ms are fine. A plain msleep(500) in
 * xone_mt76_load_firmware() made the adapter disconnect and probe again,
 * in a loop.
 *
 * The value read and read errors are ignored: the callers only need the
 * time to pass. The deadline is checked before each read, so only the
 * last read can overrun it, by up to one USB timeout. Returns -ENODEV if
 * the device is gone.
 */
static int xone_mt76_wait_keepalive(struct xone_mt76 *mt, unsigned int ms)
{
	unsigned long end = jiffies + msecs_to_jiffies(ms);
	u32 val;

	for (;;) {
		if (READ_ONCE(mt->udev->state) == USB_STATE_NOTATTACHED)
			return -ENODEV;

		if (time_after_eq(jiffies, end))
			return 0;

		xone_mt76_read_register(mt, MT_FCE_DMA_ADDR |
					    MT_VEND_TYPE_CFG, &val);
		usleep_range(10000, 20000);
	}
}

int xone_mt76_load_firmware(struct xone_mt76 *mt, const struct firmware *fw)
{
	u32 val;
	int err;

	err = xone_mt76_read_register(mt, MT_FCE_DMA_ADDR | MT_VEND_TYPE_CFG,
				      &val);
	if (err)
		return err;

	if (val) {
		dev_dbg(mt->dev, "%s: resetting firmware...\n", __func__);
		err = xone_mt76_quiesce(mt);
		if (err)
			return err;

		err = xone_mt76_reset_firmware(mt);
		if (err)
			return err;
	}

	dev_dbg(mt->dev, "%s: loading firmware...\n", __func__);

	err = xone_mt76_send_firmware(mt, fw);
	if (err)
		return err;

	err = xone_mt76_write_register(mt, MT_FCE_DMA_ADDR | MT_VEND_TYPE_CFG,
				       0);
	if (err)
		return err;

	/*
	 * Apply an RF patch before starting the MCU via load_ivb. Without
	 * it the RF subsystem does not initialise correctly and the chip is
	 * silent: it accepts all subsequent MCU commands (init_radio appears
	 * to succeed) but never transmits beacons, so controllers cannot
	 * discover the dongle.
	 */
	err = xone_mt76_read_register(mt, XONE_MT_RF_PATCH | MT_VEND_TYPE_CFG,
				      &val);
	if (err)
		return err;

	err = xone_mt76_write_register(mt, XONE_MT_RF_PATCH | MT_VEND_TYPE_CFG,
				       val & ~BIT(19));
	if (err)
		return err;

	err = xone_mt76_load_ivb(mt);
	if (err)
		return err;

	/*
	 * After xone_mt76_load_ivb() the MT76 chip briefly disconnects from
	 * USB as part of its firmware startup sequence. Without a delay the
	 * poll below can read FCE_DMA_ADDR=0x01 in the narrow window before
	 * the kernel has marked the device as disconnected, producing a false
	 * success. xone_mt76_init_radio() then runs against a device the
	 * kernel considers gone and fails with -ENODEV.
	 *
	 * Wait long enough for the disconnect/reconnect cycle to complete so
	 * the poll reflects the true post-startup state of the device. Keep
	 * the link busy meanwhile: see xone_mt76_wait_keepalive().
	 */
	err = xone_mt76_wait_keepalive(mt, 500);
	if (err)
		return err;

	return xone_mt76_poll(mt, MT_FCE_DMA_ADDR | MT_VEND_TYPE_CFG,
			      0x01, 0x01);
}

static const struct xone_mt76_channel
xone_mt76_channels[XONE_MT_NUM_CHANNELS] = {
	{ 0x01, XONE_MT_CH_2G_LOW, MT_PHY_BW_20, 0, true, 0 },
	{ 0x06, XONE_MT_CH_2G_MID, MT_PHY_BW_20, 0, true, 0 },
	{ 0x0b, XONE_MT_CH_2G_HIGH, MT_PHY_BW_20, 0, true, 0 },
	{ 0x24, XONE_MT_CH_5G_LOW, MT_PHY_BW_40, MT_CH_5G_UNII_1, true, 0 },
	{ 0x28, XONE_MT_CH_5G_LOW, MT_PHY_BW_40, MT_CH_5G_UNII_1, false, 0 },
	{ 0x2c, XONE_MT_CH_5G_HIGH, MT_PHY_BW_40, MT_CH_5G_UNII_1, true, 0 },
	{ 0x30, XONE_MT_CH_5G_HIGH, MT_PHY_BW_40, MT_CH_5G_UNII_1, false, 0 },
	{ 0x95, XONE_MT_CH_5G_LOW, MT_PHY_BW_80, MT_CH_5G_UNII_3, true, 0 },
	{ 0x99, XONE_MT_CH_5G_LOW, MT_PHY_BW_80, MT_CH_5G_UNII_3, false, 0 },
	{ 0x9d, XONE_MT_CH_5G_HIGH, MT_PHY_BW_80, MT_CH_5G_UNII_3, true, 0 },
	{ 0xa1, XONE_MT_CH_5G_HIGH, MT_PHY_BW_80, MT_CH_5G_UNII_3, false, 0 },
	{ 0xa5, XONE_MT_CH_5G_HIGH, MT_PHY_BW_80, MT_CH_5G_UNII_3, false, 0 },
};

static int xone_mt76_set_channel_candidates(struct xone_mt76 *mt)
{
	struct sk_buff *skb;
	u8 best_chan = mt->channel->index;
	u8 chan;
	int i, err;

	skb = alloc_skb(sizeof(u32) * 2 + sizeof(u32) * XONE_MT_NUM_CHANNELS,
			GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	put_unaligned_le32(1, skb_put(skb, sizeof(u32)));
	put_unaligned_le32(best_chan, skb_put(skb, sizeof(u32)));
	put_unaligned_le32(XONE_MT_NUM_CHANNELS - 1, skb_put(skb, sizeof(u32)));

	for (i = 0; i < XONE_MT_NUM_CHANNELS; i++) {
		chan = mt->channels[i].index;
		if (chan != best_chan)
			put_unaligned_le32(chan, skb_put(skb, sizeof(u32)));
	}

	err = xone_mt76_send_ms_command(mt, XONE_MT_SET_CHAN_CANDIDATES,
					skb->data, skb->len);
	consume_skb(skb);

	return err;
}

static int xone_mt76_get_channel_power(struct xone_mt76 *mt,
				       struct xone_mt76_channel *chan)
{
	u16 addr;
	u8 idx, target, offset;
	u8 entry[8];
	int err;

	if (chan->bandwidth == MT_PHY_BW_20) {
		addr = MT_EE_TX_POWER_0_START_2G;
		idx = 4;
	} else {
		/* each group has its own power table */
		addr = MT_EE_TX_POWER_0_START_5G +
		       chan->group * MT_TX_POWER_GROUP_SIZE_5G;
		idx = 5;
	}

	err = xone_mt76_read_efuse(mt, addr, entry, sizeof(entry));
	if (err) {
		dev_err(mt->dev, "%s: read EFUSE failed: %d\n", __func__, err);
		return err;
	}

	target = entry[idx];
	offset = entry[idx + chan->band];

	/* increase or decrease power by offset (in 0.5 dB steps) */
	if (offset & BIT(7))
		chan->power = (offset & BIT(6)) ?
			      target + (offset & GENMASK(5, 0)) :
			      target - (offset & GENMASK(5, 0));
	else
		chan->power = target;

	return 0;
}

/* Return occupied airtime in permille, or -ENODATA for an invalid sample. */
static int xone_mt76_busy_score(u32 busy, u32 idle, s64 elapsed)
{
	u32 total, tolerance;

	/* All times are in microseconds. Bound the inputs before arithmetic. */
	if (elapsed < 100000 || elapsed > 500000)
		return -ENODATA;

	/* Allow for skew between the two USB register reads. */
	tolerance = elapsed / 4;
	if (busy > elapsed + tolerance || idle > elapsed + tolerance)
		return -ENODATA;

	total = busy + idle;
	if (total < elapsed - tolerance || total > elapsed + tolerance)
		return -ENODATA;

	return DIV_ROUND_CLOSEST(busy * 1000U, total);
}

/*
 * MT_CH_TIME_CFG enables read-to-clear counters. Discard airtime from
 * the previous channel, then listen for longer than a 100 TU beacon interval.
 */
static int xone_mt76_survey(struct xone_mt76 *mt)
{
	u32 busy, idle;
	ktime_t start;
	s64 elapsed;

	usleep_range(20000, 25000);
	if (xone_mt76_read_register(mt, MT_CH_BUSY, &busy) ||
	    xone_mt76_read_register(mt, MT_CH_IDLE, &idle))
		return -EIO;

	start = ktime_get();
	msleep(130);
	if (xone_mt76_read_register(mt, MT_CH_BUSY, &busy) ||
	    xone_mt76_read_register(mt, MT_CH_IDLE, &idle))
		return -EIO;

	elapsed = ktime_us_delta(ktime_get(), start);
	return xone_mt76_busy_score(busy, idle, elapsed);
}

static int xone_mt76_evaluate_channels(struct xone_mt76 *mt)
{
	struct xone_mt76_channel *chan, *best = NULL;
	bool is_5ghz, found_5ghz = false;
	bool survey = !channel_param;
	int score, best_score = 0, valid = 0;
	int i, err, pow = 0;

	mt->channel = NULL;
	mt->channel_fixed = false;

	memcpy(mt->channels, xone_mt76_channels, sizeof(xone_mt76_channels));

	for (i = 0; i < XONE_MT_NUM_CHANNELS; i++) {
		chan = &mt->channels[i];

		/* original driver increases power for channels 0x24 to 0x30 */
		err = xone_mt76_get_channel_power(mt, chan);
		if (err)
			return err;

		err = xone_mt76_switch_channel(mt, chan);
		if (err)
			return err;

		/*
		 * Pick the first channel with the highest power, but prefer
		 * 5 GHz even if a 2.4 GHz channel has more: some adapters
		 * differ by only 1 dB, and 2.4 GHz is usually more crowded.
		 * The 2.4 GHz channels come first in the table.
		 */
		is_5ghz = chan->bandwidth != MT_PHY_BW_20;
		if (chan->power > pow ||
		    (is_5ghz && !found_5ghz && chan->power)) {
			mt->channel = chan;
			pow = chan->power;
			found_5ghz = is_5ghz;
		}

		dev_dbg(mt->dev, "%s: channel=%u, power=%u\n", __func__,
			chan->index, chan->power);

		if (!survey || !chan->power)
			continue;

		score = xone_mt76_survey(mt);
		if (score == -EIO) {
			/* Avoid repeated USB timeouts on a failing adapter. */
			survey = false;
			continue;
		}
		if (score < 0)
			continue;

		valid++;
		if (!best || score < best_score ||
		    (score == best_score && chan->power > best->power)) {
			best = chan;
			best_score = score;
		}
	}

	if (survey && valid >= 2) {
		mt->channel = best;
		dev_dbg(mt->dev, "survey: channel %u, busy %d/1000, %d valid samples\n",
			best->index, best_score, valid);
	} else if (!mt->channel) {
		mt->channel = chan;
	}

	if (channel_param) {
		for (i = 0; i < XONE_MT_NUM_CHANNELS; i++) {
			if (mt->channels[i].index == channel_param)
				break;
		}

		if (i == XONE_MT_NUM_CHANNELS) {
			dev_warn(mt->dev, "channel %u is not supported, using %u\n",
				 channel_param, mt->channel->index);
		} else if (!mt->channels[i].power) {
			dev_warn(mt->dev, "channel %u has no transmit power set, using %u\n",
				 channel_param, mt->channel->index);
		} else {
			mt->channel = &mt->channels[i];
			mt->channel_fixed = true;
			dev_info(mt->dev, "using channel %u (module parameter)\n",
				 channel_param);
		}
	}

	return 0;
}

static int xone_mt76_init_channels(struct xone_mt76 *mt)
{
	int err;

	/* enable promiscuous mode */
	err = xone_mt76_write_register(mt, MT_RX_FILTR_CFG, 0x014f13);
	if (err)
		return err;

	err = xone_mt76_evaluate_channels(mt);
	if (err)
		return err;

	/* disable promiscuous mode */
	err = xone_mt76_write_register(mt, MT_RX_FILTR_CFG, 0x017f17);
	if (err)
		return err;

	dev_dbg(mt->dev, "%s: channel=%u\n", __func__, mt->channel->index);

	mt->channel->scan = true;

	err = xone_mt76_switch_channel(mt, mt->channel);
	if (err)
		return err;

	err = xone_mt76_set_power_mode(mt, MT_RADIO_OFF);
	if (err)
		return err;

	msleep(50);

	err = xone_mt76_set_power_mode(mt, MT_RADIO_ON);
	if (err)
		return err;

	mt->channel->scan = false;

	err = xone_mt76_switch_channel(mt, mt->channel);
	if (err)
		return err;

	return xone_mt76_set_channel_candidates(mt);
}

static int xone_mt76_set_idle_time(struct xone_mt76 *mt)
{
	__le32 time = cpu_to_le32(64);

	/* prevent wireless clients from disconnecting when idle */
	return xone_mt76_send_ms_command(mt, XONE_MT_SET_IDLE_TIME,
					 &time, sizeof(time));
}

/*
 * There are a number of knockoff adapters out there that share the same MAC address(es).
 * This will create problems if two of them are used within range of each other.
 * So far, the following MACs are known to be associated with knockoff adapters:
 */
static const u8 xone_counterfeit_macs[][ETH_ALEN] = {
	{0x62, 0x45, 0xb4, 0xe7, 0xa4, 0xef},
};

static int xone_mt76_mac_looks_counterfeit(const u8* addr)
{
	for (int i = 0; i < ARRAY_SIZE(xone_counterfeit_macs); i++) {
		if (ether_addr_equal(addr, xone_counterfeit_macs[i]))
			return true;
	}

	return false;
}

static int xone_mt76_init_address(struct xone_mt76 *mt)
{
	int err;

	err = xone_mt76_read_efuse(mt, MT_EE_MAC_ADDR,
				   mt->address, sizeof(mt->address));
	if (err)
		return err;

	dev_dbg(mt->dev, "%s: fuse_address=%pM\n", __func__, mt->address);

	if (xone_mt76_mac_looks_counterfeit(mt->address) && is_zero_ether_addr(override_mac))
		dev_warn(mt->dev, "%s: MAC address %pM looks suspicious. Counterfeit "
			 "adapter? That may be fine, but consider passing override_mac= to "
			 "deconflict with others nearby\n", __func__, mt->address);

	/* Override MAC address if present */
	if (!is_zero_ether_addr(override_mac)) {
		memcpy(mt->address, override_mac, ETH_ALEN);
		dev_dbg(mt->dev, "%s: overriding MAC address to %pM\n", __func__, mt->address);
	}

	/* some addresses start with 6c:5d:3a */
	/* clients only connect to 62:45:bx:xx:xx:xx */
	if (mt->address[0] != 0x62) {
		mt->address[0] = 0x62;
		mt->address[1] = 0x45;
		mt->address[2] = 0xbd;
		dev_dbg(mt->dev, "%s: address=%pM\n", __func__, mt->address);
	}

	err = xone_mt76_write_burst(mt, MT_MAC_ADDR_DW0,
				    mt->address, sizeof(mt->address));
	if (err)
		return err;

	err = xone_mt76_write_burst(mt, MT_MAC_BSSID_DW0,
				    mt->address, sizeof(mt->address));
	if (err)
		return err;

	return xone_mt76_send_ms_command(mt, XONE_MT_SET_MAC_ADDRESS,
					 mt->address, sizeof(mt->address));
}

static int xone_mt76_calibrate_crystal(struct xone_mt76 *mt)
{
	u8 trim[4];
	u16 val;
	s8 offset;
	u32 ctrl;
	int err;

	err = xone_mt76_read_efuse(mt, MT_EE_XTAL_TRIM_2, trim, sizeof(trim));
	if (err)
		return err;

	val = (trim[3] << 8) | trim[2];
	offset = val & GENMASK(6, 0);
	if ((val & 0xff) == 0xff)
		offset = 0;
	else if (val & BIT(7))
		offset = -offset;

	val >>= 8;
	if (!val || val == 0xff) {
		err = xone_mt76_read_efuse(mt, MT_EE_XTAL_TRIM_1, trim,
					   sizeof(trim));
		if (err)
			return err;

		val = (trim[3] << 8) | trim[2];
		val &= 0xff;
		if (!val || val == 0xff)
			val = 0x14;
	}

	val = (val & GENMASK(6, 0)) + offset;
	err = xone_mt76_read_register(mt, MT_XO_CTRL5 | MT_VEND_TYPE_CFG,
				      &ctrl);
	if (err)
		return err;

	err = xone_mt76_write_register(mt, MT_XO_CTRL5 | MT_VEND_TYPE_CFG,
				       (ctrl & ~MT_XO_CTRL5_C2_VAL) |
				       (val << 8));
	if (err)
		return err;

	err = xone_mt76_write_register(mt, MT_XO_CTRL6 | MT_VEND_TYPE_CFG,
				       MT_XO_CTRL6_C2_CTRL);
	if (err)
		return err;

	return xone_mt76_write_register(mt, MT_CMB_CTRL, 0x0091a7ff);
}

static int xone_mt76_calibrate_radio(struct xone_mt76 *mt)
{
	int err;

	/* configure automatic gain control (AGC) */
	err = xone_mt76_write_register(mt, MT_BBP(AGC, 8), 0x18365efa);
	if (err)
		return err;

	err = xone_mt76_write_register(mt, MT_BBP(AGC, 9), 0x18365efa);
	if (err)
		return err;

	/* reset required for reliable WLAN associations */
	err = xone_mt76_write_register(mt, MT_MAC_SYS_CTRL, 0);
	if (err)
		return err;

	err = xone_mt76_write_register(mt, MT_RF_BYPASS_0, 0);
	if (err)
		return err;

	err = xone_mt76_write_register(mt, MT_RF_SETTING_0, 0);
	if (err)
		return err;

	err = xone_mt76_calibrate(mt, MT_MCU_CAL_TEMP_SENSOR, 0);
	if (err)
		return err;

	err = xone_mt76_calibrate(mt, MT_MCU_CAL_RXDCOC, 1);
	if (err)
		return err;

	err = xone_mt76_calibrate(mt, MT_MCU_CAL_RC, 0);
	if (err)
		return err;

	return xone_mt76_write_register(mt, MT_MAC_SYS_CTRL,
					MT_MAC_SYS_CTRL_ENABLE_RX |
					MT_MAC_SYS_CTRL_ENABLE_TX);
}

static int xone_mt76_init_registers(struct xone_mt76 *mt)
{
	static const struct {
		u32 addr;
		u32 val;
	} regs[] = {
		{ MT_MAC_SYS_CTRL,
		  MT_MAC_SYS_CTRL_RESET_BBP | MT_MAC_SYS_CTRL_RESET_CSR },
		{ MT_USB_DMA_CFG, 0 },
		{ MT_MAC_SYS_CTRL, 0 },
		{ MT_PWR_PIN_CFG, 0 },
		{ MT_LDO_CTRL_1, 0x6b006464 },
		{ MT_WPDMA_GLO_CFG, 0x70 },
		{ MT_WMM_AIFSN, 0x2273 },
		{ MT_WMM_CWMIN, 0x2344 },
		{ MT_WMM_CWMAX, 0x34aa },
		{ MT_FCE_DMA_ADDR, 0x041200 },
		{ MT_TSO_CTRL, 0 },
		{ MT_PBF_SYS_CTRL, 0x080c00 },
		{ MT_PBF_TX_MAX_PCNT, 0x1fbf1f1f },
		{ MT_FCE_PSE_CTRL, 0x01 },
		{ MT_MAC_SYS_CTRL,
		  MT_MAC_SYS_CTRL_ENABLE_RX | MT_MAC_SYS_CTRL_ENABLE_TX },
		{ MT_AUTO_RSP_CFG, 0x13 },
		{ MT_MAX_LEN_CFG, 0x3e3fff },
		{ MT_AMPDU_MAX_LEN_20M1S, 0xfffc9855 },
		{ MT_AMPDU_MAX_LEN_20M2S, 0xff },
		{ MT_BKOFF_SLOT_CFG, 0x0109 },
		{ MT_PWR_PIN_CFG, 0 },
		{ MT_EDCA_CFG_AC(0), 0x064320 },
		{ MT_EDCA_CFG_AC(1), 0x0a4700 },
		{ MT_EDCA_CFG_AC(2), 0x043238 },
		{ MT_EDCA_CFG_AC(3), 0x03212f },
		{ MT_TX_PIN_CFG, 0x150f0f },
		{ MT_TX_SW_CFG0, 0x101001 },
		{ MT_TX_SW_CFG1, 0x010000 },
		{ MT_TXOP_CTRL_CFG, 0x10583f },
		{ MT_TX_TIMEOUT_CFG, 0x0a0f90 },
		{ MT_TX_RETRY_CFG, 0x47d01f0f },
		{ MT_CCK_PROT_CFG, 0x03f40003 },
		{ MT_OFDM_PROT_CFG, 0x03f40003 },
		{ MT_MM20_PROT_CFG, 0x01742004 },
		{ MT_GF20_PROT_CFG, 0x01742004 },
		{ MT_GF40_PROT_CFG, 0x03f42084 },
		{ MT_EXP_ACK_TIME, 0x2c00dc },
		{ MT_TX_ALC_CFG_2, 0x22160a00 },
		{ MT_TX_ALC_CFG_3, 0x22160a76 },
		{ MT_TX_ALC_CFG_0, 0x3f3f1818 },
		{ MT_TX_ALC_CFG_4, 0x0606 },
		{ MT_PIFS_TX_CFG, 0x060fff },
		{ MT_RX_FILTR_CFG, 0x017f17 },
		{ MT_LEGACY_BASIC_RATE, 0x017f },
		{ MT_HT_BASIC_RATE, 0x8003 },
		{ MT_PN_PAD_MODE, 0x02 },
		{ MT_TXOP_HLDR_ET, 0x02 },
		{ MT_TX_PROT_CFG6, 0xe3f42004 },
		{ MT_TX_PROT_CFG7, 0xe3f42084 },
		{ MT_TX_PROT_CFG8, 0xe3f42104 },
		{ MT_DACCLK_EN_DLY_CFG, 0 },
		{ MT_RF_PA_MODE_ADJ0, 0xee000000 },
		{ MT_RF_PA_MODE_ADJ1, 0xee000000 },
		{ MT_TX0_RF_GAIN_CORR, 0x0f3c3c3c },
		{ MT_TX1_RF_GAIN_CORR, 0x0f3c3c3c },
		{ MT_PBF_CFG, 0x1efebcf5 },
		{ MT_PAUSE_ENABLE_CONTROL1, 0x0a },
		{ MT_RF_BYPASS_0, 0x7f000000 },
		{ MT_RF_SETTING_0, 0x1a800000 },
		{ MT_XIFS_TIME_CFG, 0x33a40e0a },
		{ MT_FCE_L2_STUFF, 0x03ff0223 },
		{ MT_TX_RTS_CFG, 0 },
		{ MT_BEACON_TIME_CFG, 0x0640 },
		{ MT_EXT_CCA_CFG, 0xf0e4 },
		{ MT_CH_TIME_CFG, 0x015f },
	};
	int i, err;

	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		err = xone_mt76_write_register(mt, regs[i].addr, regs[i].val);
		if (err)
			return err;
	}

	return 0;
}

static u16 xone_mt76_get_chip_id(struct xone_mt76 *mt)
{
	u8 id[4];

	if (xone_mt76_read_efuse(mt, MT_EE_CHIP_ID, &id, sizeof(id)))
		return 0;

	return (id[1] << 8) | id[2];
}

/* WCID 0 is unused, clients use 1..16 */
#define XONE_MT_NUM_WCID 17

/*
 * The WCID attribute/IV/key tables and the shared key tables live in chip
 * SRAM that is never cleared by the firmware. After a power cycle they hold
 * random data, so a WCID handed to a new client can already have a pairwise
 * cipher configured. The hardware then tries to decrypt the controller's
 * plaintext GIP announce with a garbage key and drops it: the controller
 * associates, its light goes solid, and nothing else happens. Mainline
 * mt76x2u clears these tables in mt76x2u_init_hardware(); do the same.
 */
static int xone_mt76_clear_range(struct xone_mt76 *mt, u32 start, u32 len)
{
	u8 zero[32] = {};
	u32 n;
	int err;

	while (len) {
		n = min_t(u32, len, sizeof(zero));
		err = xone_mt76_write_burst(mt, start, zero, n);
		if (err)
			return err;

		start += n;
		len -= n;
	}

	return 0;
}

static int xone_mt76_clear_keys(struct xone_mt76 *mt)
{
	int i, err;

	for (i = 0; i < XONE_MT_NUM_WCID; i++) {
		err = xone_mt76_clear_range(mt, MT_WCID_ATTR(i), 4);
		if (err)
			return err;

		err = xone_mt76_clear_range(mt, MT_WCID_IV(i), 8);
		if (err)
			return err;

		err = xone_mt76_clear_range(mt, MT_WCID_KEY(i), 32);
		if (err)
			return err;
	}

	/* shared keys: 8 BSS x 4 key indices x 32 bytes per bank */
	err = xone_mt76_clear_range(mt, MT_SKEY_BASE_0, 8 * 4 * 32);
	if (err)
		return err;

	err = xone_mt76_clear_range(mt, MT_SKEY_BASE_1, 8 * 4 * 32);
	if (err)
		return err;

	/* shared key modes: 2 BSS per register, 8 BSS per bank */
	err = xone_mt76_clear_range(mt, MT_SKEY_MODE_BASE_0, 4 * 4);
	if (err)
		return err;

	return xone_mt76_clear_range(mt, MT_SKEY_MODE_BASE_1, 4 * 4);
}

static int __xone_mt76_init_radio(struct xone_mt76 *mt)
{
	int err;

	dev_dbg(mt->dev, "%s: id=0x%04x\n", __func__,
		xone_mt76_get_chip_id(mt));

	err = xone_mt76_select_function(mt, MT_Q_SELECT, 1);
	if (err)
		return err;

	err = xone_mt76_set_power_mode(mt, MT_RADIO_ON);
	if (err)
		return err;

	err = xone_mt76_load_cr(mt, MT_RF_BBP_CR);
	if (err)
		return err;

	err = xone_mt76_init_registers(mt);
	if (err)
		return err;

	err = xone_mt76_clear_keys(mt);
	if (err)
		return err;

	err = xone_mt76_calibrate_crystal(mt);
	if (err)
		return err;

	err = xone_mt76_init_address(mt);
	if (err)
		return err;

	err = xone_mt76_set_idle_time(mt);
	if (err)
		return err;

	err = xone_mt76_calibrate_radio(mt);
	if (err)
		return err;

	err = xone_mt76_init_channels(mt);
	if (err)
		return err;

	/* mandatory delay after channel change */
	msleep(1000);

	/*
	 * After S3 sleep the reset_resume path does a warm firmware MCU reset
	 * (reset_firmware) rather than a full USB re-enumeration. The MT76
	 * chip's hardware DMA routing registers are NOT reset by the MCU soft
	 * reset, so any WoW configuration applied by suspend_radio() may
	 * persist: specifically, set_wow_traffic(TO_HOST) reconfigures the
	 * hardware to forward received frames via the wake-on-wireless path
	 * rather than the normal firmware-processed path. With that routing
	 * still active, incoming QoS data frames (GIP ANNOUNCE from the
	 * controller) are silently dropped before they reach the host driver,
	 * so the GIP handshake never completes and the controller light stays
	 * solid but never dims.
	 *
	 * Explicitly restore normal traffic routing before setting up the
	 * beacon. On cold boot (no prior WoW state) these are harmless no-ops.
	 * mt->channel is valid here because init_channels() has already run.
	 */
	err = xone_mt76_set_wow_traffic(mt, XONE_MT_WOW_TO_FIRMWARE);
	if (err)
		return err;

	err = xone_mt76_set_wow_enable(mt, false);
	if (err)
		return err;

	return xone_mt76_set_pairing(mt, false);
}

int xone_mt76_init_radio(struct xone_mt76 *mt)
{
	int err;

	/*
	 * Initialization sends over a hundred commands in a row, including
	 * the calibrations, so wait for each one to be run (see
	 * xone_mt76_send_command()).
	 */
	mutex_lock(&mt->resp_lock);
	mt->resp_misses = 0;
	WRITE_ONCE(mt->wait_resp, true);
	mutex_unlock(&mt->resp_lock);
	err = __xone_mt76_init_radio(mt);
	WRITE_ONCE(mt->wait_resp, false);

	return err;
}

int xone_mt76_suspend_radio(struct xone_mt76 *mt, bool system)
{
	int err, mac_err;

	/*
	 * An autosuspend is undone if this fails. Errors don't stop a system
	 * suspend, and waking up needs the rest, so go on in that case and
	 * return an error at the end.
	 */
	mac_err = xone_mt76_write_register(mt, MT_MAC_SYS_CTRL, 0);
	if (mac_err && !system)
		return mac_err;

	/* enable wake-on-wireless */
	err = xone_mt76_set_wow_enable(mt, true);
	if (err)
		return err;

	err = xone_mt76_set_wow_traffic(mt, XONE_MT_WOW_TO_HOST);
	if (err)
		return err;

	//GK: Why that power mode was never used??? It seems to be the perfect fit for WOW
	err = xone_mt76_set_power_mode(mt, MT_RADIO_OFF_AUTO_WAKEUP);
	if (err)
		return err;

	if (mac_err)
		return mac_err;

	dev_dbg(mt->dev, "%s: suspended\n", __func__);

	return 0;
}

int xone_mt76_resume_radio(struct xone_mt76 *mt, bool recalibrate)
{
	int err;

	err = xone_mt76_set_wow_traffic(mt, XONE_MT_WOW_TO_FIRMWARE);
	if (err)
		return err;

	/* disable wake-on-wireless */
	err = xone_mt76_set_wow_enable(mt, false);
	if (err)
		return err;

	/*
	 * The RF front end does not survive a system suspend: the MCU leaves
	 * MT_RADIO_ON and the RXDCOC/RC/temperature calibrations applied by
	 * init_radio() are lost. The MAC layer does survive, so the dongle
	 * still beacons and a controller still associates - but an
	 * uncalibrated RF path cannot sustain the link, so it collapses a few
	 * seconds later and the controller reassociates every ~10s forever.
	 *
	 * Restore the radio power mode and redo the calibration, mirroring
	 * init_radio(). calibrate_radio() leaves MT_MAC_SYS_CTRL with RX and
	 * TX enabled; it is re-applied below after the channel switch.
	 *
	 * Resuming from an autosuspend works without this and without the delay
	 * after the channel switch. They would only make controllers and the
	 * pairing button wait.
	 */
	if (recalibrate) {
		err = xone_mt76_set_power_mode(mt, MT_RADIO_ON);
		if (err)
			return err;

		err = xone_mt76_calibrate_radio(mt);
		if (err)
			return err;
	}

	err = xone_mt76_switch_channel(mt, mt->channel);
	if (err)
		return err;

	/* like init_radio(), see above for autosuspend */
	if (recalibrate)
		msleep(1000);

	err = xone_mt76_set_pairing(mt, false);
	if (err)
		return err;

	err = xone_mt76_write_register(mt, MT_MAC_SYS_CTRL,
				       MT_MAC_SYS_CTRL_ENABLE_RX |
				       MT_MAC_SYS_CTRL_ENABLE_TX);
	if (err)
		return err;

	dev_dbg(mt->dev, "%s: resumed\n", __func__);

	return 0;
}

int xone_mt76_write_beacon(struct xone_mt76 *mt, bool pair)
{
	struct sk_buff *skb;
	struct mt76_txwi txwi = {};
	struct ieee80211_mgmt mgmt = {};
	u8 data[] = {
		/* information element with Microsoft's OUI (00:50:f2) */
		/* probably includes the selected channel pair */
		0x00, 0x00, 0xdd, 0x10, 0x00, 0x50, 0xf2, 0x11,
		0x01, 0x10, pair, 0xa5, 0x30, 0x99, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00,
	};
	int mgmt_len = sizeof(struct ieee80211_hdr_3addr) +
		       sizeof(mgmt.u.beacon);
	int err;
	u8 chan = 1;

	if (mt->channel)
		chan = mt->channel->index;
	data[14] = chan;

	skb = alloc_skb(sizeof(txwi) + mgmt_len + sizeof(data), GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	/* generate beacon timestamp */
	/* use hardware sequence control */
	txwi.flags = cpu_to_le16(MT_TXWI_FLAGS_TS);
	txwi.rate = cpu_to_le16(FIELD_PREP(MT_RXWI_RATE_PHY, MT_PHY_TYPE_OFDM));
	txwi.ack_ctl = MT_TXWI_ACK_CTL_NSEQ;
	txwi.len_ctl = cpu_to_le16(mgmt_len + sizeof(data));

	mgmt.frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
					 IEEE80211_STYPE_BEACON);
	eth_broadcast_addr(mgmt.da);
	memcpy(mgmt.sa, mt->address, ETH_ALEN);
	memcpy(mgmt.bssid, mt->address, ETH_ALEN);

	/* default beacon interval (100 ms) */
	/* original capability info */
	mgmt.u.beacon.beacon_int = cpu_to_le16(100);
	mgmt.u.beacon.capab_info = cpu_to_le16(0xc631);

	skb_put_data(skb, &txwi, sizeof(txwi));
	skb_put_data(skb, &mgmt, mgmt_len);
	skb_put_data(skb, data, sizeof(data));

	err = xone_mt76_write_burst(mt, MT_BEACON_BASE, skb->data, skb->len);
	consume_skb(skb);

	return err;
}

int xone_mt76_set_pairing(struct xone_mt76 *mt, bool enable)
{
	int err;

	err = xone_mt76_write_register(mt, MT_RX_FILTR_CFG,
				       enable ? 0x014f13 : 0x017f17);
	if (err)
		return err;

	err = xone_mt76_write_beacon(mt, enable);
	if (err)
		return err;

	/* enable timing synchronization function (TSF) timer */
	/* enable target beacon transmission time (TBTT) timer */
	/* set TSF timer to AP mode */
	/* activate beacon transmission */
	return xone_mt76_write_register(
		mt, MT_BEACON_TIME_CFG,
		MT_BEACON_TIME_CFG_BEACON_TX | MT_BEACON_TIME_CFG_TBTT_EN |
			MT_BEACON_TIME_CFG_SYNC_MODE |
			MT_BEACON_TIME_CFG_TIMER_EN |
			FIELD_PREP(MT_BEACON_TIME_CFG_INTVAL, 0x0640));
}

int xone_mt76_pair_client(struct xone_mt76 *mt, u8 *addr)
{
	struct sk_buff *skb;
	struct ieee80211_hdr_3addr hdr = {};
	u8 data[] = { 0x00, 0x45, 0x55, 0x01, 0x0f, 0x8f, 0xff, 0x87, 0x1f };

	skb = xone_mt76_alloc_message(sizeof(struct mt76_txwi) + sizeof(hdr) +
				      sizeof(u8) * 2 + sizeof(data),
				      GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	hdr.frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
					XONE_MT_WLAN_RESERVED);
	memcpy(hdr.addr1, addr, ETH_ALEN);
	memcpy(hdr.addr2, mt->address, ETH_ALEN);
	memcpy(hdr.addr3, mt->address, ETH_ALEN);

	skb_reserve(skb, sizeof(struct mt76_txwi));
	skb_put_data(skb, &hdr, sizeof(hdr));
	skb_put_u8(skb, XONE_MT_WLAN_RESERVED);
	skb_put_u8(skb, XONE_MT_CLIENT_PAIR_RESP);
	skb_put_data(skb, data, sizeof(data));

	return xone_mt76_send_wlan(mt, skb);
}

int xone_mt76_associate_client(struct xone_mt76 *mt, u8 wcid, u8 *addr)
{
	struct sk_buff *skb;
	struct ieee80211_mgmt mgmt = {};
	u8 data[] = { wcid - 1, 0x00, 0x00, 0x00, 0x40, 0x1f, 0x00, 0x00 };
	int mgmt_len = sizeof(struct ieee80211_hdr_3addr) +
		       sizeof(mgmt.u.assoc_resp);
	int err;

	skb = xone_mt76_alloc_message(sizeof(struct mt76_txwi) + mgmt_len + 8,
				      GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	mgmt.frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
					 IEEE80211_STYPE_ASSOC_RESP);
	memcpy(mgmt.da, addr, ETH_ALEN);
	memcpy(mgmt.sa, mt->address, ETH_ALEN);
	memcpy(mgmt.bssid, mt->address, ETH_ALEN);

	/* original status code and association ID */
	mgmt.u.assoc_resp.status_code = cpu_to_le16(0x0110);
	mgmt.u.assoc_resp.aid = cpu_to_le16(0x0f00);

	skb_reserve(skb, sizeof(struct mt76_txwi));
	skb_put_data(skb, &mgmt, mgmt_len);
	memset(skb_put(skb, 8), 0, 8);

	err = xone_mt76_write_burst(mt, MT_WCID_ADDR(wcid), addr, ETH_ALEN);
	if (err)
		goto err_free_skb;

	err = xone_mt76_send_ms_command(mt, XONE_MT_ADD_CLIENT,
					data, sizeof(data));
	if (err)
		goto err_free_skb;

	return xone_mt76_send_wlan(mt, skb);

err_free_skb:
	kfree_skb(skb);

	return err;
}

int xone_mt76_send_client_command(struct xone_mt76 *mt, u8 wcid, u8 *addr,
				  enum xone_mt76_client_command cmd,
				  u8 *data, int len)
{
	struct sk_buff *skb;
	struct mt76_txwi txwi = {};
	struct ieee80211_hdr_3addr hdr = {};
	u8 info[] = {
		0x00, 0x00, 0x00, wcid - 1, 0x00, 0x00, 0x00, 0x00,
	};

	skb = xone_mt76_alloc_message(sizeof(info) + sizeof(txwi) +
				      sizeof(hdr) + sizeof(u8) * 2 + len,
				      GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	/* wait for acknowledgment */
	txwi.flags = cpu_to_le16(FIELD_PREP(MT_TXWI_FLAGS_MPDU_DENSITY,
					    IEEE80211_HT_MPDU_DENSITY_4));
	txwi.rate = cpu_to_le16(FIELD_PREP(MT_RXWI_RATE_PHY, MT_PHY_TYPE_OFDM));
	txwi.ack_ctl = MT_TXWI_ACK_CTL_REQ;
	txwi.wcid = wcid - 1;
	txwi.len_ctl = cpu_to_le16(sizeof(hdr) + sizeof(u8) * 2 + len);

	hdr.frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
					XONE_MT_WLAN_RESERVED);
	memcpy(hdr.addr1, addr, ETH_ALEN);
	memcpy(hdr.addr2, mt->address, ETH_ALEN);
	memcpy(hdr.addr3, mt->address, ETH_ALEN);

	skb_put_data(skb, info, sizeof(info));
	skb_put_data(skb, &txwi, sizeof(txwi));
	skb_put_data(skb, &hdr, sizeof(hdr));
	skb_put_u8(skb, XONE_MT_WLAN_RESERVED);
	skb_put_u8(skb, cmd);

	if (data)
		skb_put_data(skb, data, len);

	return xone_mt76_send_command(mt, skb, 0);
}

int xone_mt76_set_client_key(struct xone_mt76 *mt, u8 wcid, u8 *key, int len)
{
	u8 iv[] = { 0x01, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00 };
	__le32 attr = cpu_to_le32(FIELD_PREP(MT_WCID_ATTR_PKEY_MODE,
					     MT_CIPHER_AES_CCMP) |
				  MT_WCID_ATTR_PAIRWISE);
	int err;

	if (len != XONE_MT_WCID_KEY_LEN)
		return -EINVAL;

	err = xone_mt76_write_burst(mt, MT_WCID_KEY(wcid), key, len);
	if (err)
		return err;

	err = xone_mt76_write_burst(mt, MT_WCID_IV(wcid), iv, sizeof(iv));
	if (err)
		return err;

	return xone_mt76_write_burst(mt, MT_WCID_ATTR(wcid),
				     &attr, sizeof(attr));
}

int xone_mt76_remove_client(struct xone_mt76 *mt, u8 wcid)
{
	u8 data[] = { wcid - 1, 0x00, 0x00, 0x00 };
	u8 addr[ETH_ALEN] = {};
	u8 iv[8] = {};
	u32 attr = 0;
	u8 key[XONE_MT_WCID_KEY_LEN] = {};
	int err;

	err = xone_mt76_send_ms_command(mt, XONE_MT_REMOVE_CLIENT,
					data, sizeof(data));
	if (err)
		return err;

	err = xone_mt76_write_burst(mt, MT_WCID_ADDR(wcid), addr, sizeof(addr));
	if (err)
		return err;

	err = xone_mt76_write_burst(mt, MT_WCID_IV(wcid), iv, sizeof(iv));
	if (err)
		return err;

	err = xone_mt76_write_burst(mt, MT_WCID_ATTR(wcid),
				    &attr, sizeof(attr));
	if (err)
		return err;

	return xone_mt76_write_burst(mt, MT_WCID_KEY(wcid), key, sizeof(key));
}
