// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Xbox wireless dongle transport on top of a mac80211 monitor interface.
 *
 * The kernel's mt76x2u driver runs the radio on Mediatek's firmware from
 * linux-firmware, so transmit power, calibration and regulatory limits stay
 * with that driver. This module connects controllers to the GIP bus by sending
 * and receiving frames through that driver's monitor interface, so the dongle
 * needs no firmware from Microsoft.
 *
 * Frame formats follow transport/mt76.c and transport/dongle.c. CCMP is done
 * here in software, because the hardware keys aren't reachable through a
 * monitor interface.
 *
 * Userspace puts the interface in monitor mode, with the dongle's own MAC
 * address. This module attaches when that interface comes up, and picks the
 * channel, which userspace then reads from the active_channel parameter and sets
 * on the interface. See install/mtnet/.
 *
 * This module polls the dongle's button and drives its LED, through vendor USB
 * requests alongside mt76x2u. Pressing the button starts pairing, as does writing
 * 1 to the pairing parameter. The LED blinks while pairing, stays on while a
 * client is connected, and is off otherwise.
 *
 * A powered-on controller wakes the host from system suspend, s2idle or S3
 * (wake parameter, on by default). After resume the dongle is re-probed and the
 * udev rule puts it back into monitor mode.
 *
 * Not handled: moving between channels, and more than one dongle.
 */

#include <linux/module.h>
#include <linux/version.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/ieee80211.h>
#include <linux/if_ether.h>
#include <linux/if_arp.h>
#include <linux/usb.h>
#include <linux/ktime.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/hex.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/scatterlist.h>
#include <linux/spinlock.h>
#include <linux/rtnetlink.h>
#include <linux/device.h>
#include <linux/suspend.h>
#include <crypto/aead.h>
#include <net/ieee80211_radiotap.h>
#include <net/cfg80211.h>

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#include <linux/unaligned.h>
#else
#include <asm/unaligned.h>
#endif

#include "../bus/bus.h"

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
#define xone_skb_unshare skb_unclone_full
#else
#define xone_skb_unshare skb_unshare
#endif

#define MTNET_MAX_CLIENTS 8
/* Beacons go out every 100 TU (102.4 ms) */
#define MTNET_BEACON_TU 100
#define MTNET_TXQ_MAX 64

/*
 * Controllers wake up every 8 ms (see mtnet_answer()). They can send more than one
 * frame before they go back to sleep, so a frame this soon isn't from a new wake-up.
 */
#define MTNET_WAKE_MIN_MS 3
/* They wait 2.2 ms for an answer. Sending an audio packet takes about 0.9 ms of that */
#define MTNET_ANSWER_MAX_US 1300
/* A controller that was sent nothing for this long was left out in its last wake-up */
#define MTNET_LEFT_OUT_MS 12
/* How long to keep a controller awake by sending it more */
#define MTNET_AWAKE_MAX_MS 4
/* An acknowledgment that hasn't arrived by now isn't coming */
#define MTNET_ACK_TIMEOUT_US 2000
/* In how many wake-ups to send a frame that isn't acknowledged, and how long for audio */
#define MTNET_REPEAT_MAX 100
#define MTNET_REPEAT_AUDIO_MS 30

/* Audio packets (8 ms each): how long each one waits, and how many to keep at most */
#define MTNET_AUDIO_DELAY_MS 8
#define MTNET_AUDIOQ_MAX 8
/* When there was none for this long, the audio has stopped */
#define MTNET_AUDIO_STOP_MS 100
/* HT rate for audio. At 6 Mb/s a packet takes 2 ms, longer than controllers stay awake */
#define MTNET_AUDIO_MCS 3
#define MTNET_CLIENT_TIMEOUT_MS 10000
#define MTNET_PAIRING_TIMEOUT_MS 60000
#define MTNET_BUTTON_MS 50

/* Vendor USB requests, as used by mt76 */
#define MTNET_VEND_MULTI_WRITE 0x06
#define MTNET_VEND_MULTI_READ 0x07
#define MTNET_VEND_TIMEOUT_MS 300

/* Bit is clear while the button is held. Found by observing the register. */
#define MTNET_REG_BUTTON 0x0064
#define MTNET_BUTTON_RELEASED BIT(30)

/*
 * The EFUSE says how many chains a dongle has: Microsoft's has one to transmit and
 * two to receive. mt76x2u sets this chip up for two of each. For one transmit chain,
 * these are the steps of the kernel's mt76x2_phy_set_antenna(), which exists only for
 * the PCI version of the chip, and of mt76x02_phy_set_rxpath().
 */
#define MTNET_EFUSE_NIC_CONF_0 0x34
#define MTNET_EFUSE_RX_CHAINS GENMASK(3, 0)
#define MTNET_EFUSE_TX_CHAINS GENMASK(7, 4)
#define MTNET_REG_TX_PIN_CFG 0x1328
#define MTNET_TX_PIN_TXANT GENMASK(3, 0)
#define MTNET_REG_BBP_CORE32 (0x2000 + (32 << 2))
#define MTNET_REG_BBP_CORE33 (0x2000 + (33 << 2))
#define MTNET_REG_BBP_IBI9 (0x2100 + (9 << 2))
#define MTNET_REG_BBP_AGC0 0x2300
#define MTNET_AGC0_RX_CHAINS (BIT(4) | BIT(3) | BIT(1) | BIT(0))
#define MTNET_AGC0_RX_CHAINS_2 BIT(3)
#define MTNET_AGC0_RX_CHAIN_1 BIT(0)
#define MTNET_REG_BBP_TXBE5 (0x2700 + (5 << 2))

/*
 * Microsoft's dongles have their own version of the chip (7632), and an amplifier for each
 * band between it and the antenna, for sending as well as receiving. A pin of the chip
 * turns each one on: pin 1 for 2.4 GHz, 3 for channels 36 to 48, and 19 for 149 to 165.
 * mt76x2u doesn't know about them, as nothing in the EFUSE says so. While they're off, what
 * gets through is weak and distorted, so controllers miss many frames. While one is on, the
 * chip has to put out less, or it overdrives the amplifier. All of this is as Microsoft's
 * firmware sets it up (see mtnet_init_radio() for the dongle that's different).
 */
#define MTNET_REG_ASIC_VERSION 0x0000
#define MTNET_ASIC_MICROSOFT 0x7632
#define MTNET_REG_PIN_FUNCTION_0 0x0120	/* pins 0 to 7, 4 bits each */
#define MTNET_REG_PIN_FUNCTION_16 0x0128	/* pins 16 to 23 */
#define MTNET_REG_PIN_INPUT 0x01b8	/* 1 = input, 0 = output */
#define MTNET_REG_PIN_OUTPUT 0x01bc
#define MTNET_PIN_2GHZ BIT(1)
#define MTNET_PIN_5GHZ_LOW BIT(3)
#define MTNET_PIN_5GHZ_HIGH BIT(19)
#define MTNET_PINS (MTNET_PIN_2GHZ | MTNET_PIN_5GHZ_LOW | MTNET_PIN_5GHZ_HIGH)
#define MTNET_REG_TX_ALC_CFG_4 0x13c0
#define MTNET_TX_ALC_2GHZ 0x1f1f
#define MTNET_TX_ALC_5GHZ 0x1c1c

/*
 * The hardware acknowledges frames sent to the address in MT_MAC_ADDR, and
 * recognizes acknowledgments to it. mac80211 doesn't program it for a monitor
 * interface, so it keeps whatever address it last had - such as a random one
 * NetworkManager set for a scan - and then every frame to or from a controller
 * goes unacknowledged. Bits 31:16 of the second words aren't address bits.
 */
#define MTNET_REG_MAC_ADDR_DW0 0x1008
#define MTNET_REG_MAC_ADDR_DW1 0x100c
#define MTNET_REG_MAC_BSSID_DW0 0x1010
#define MTNET_REG_MAC_BSSID_DW1 0x1014

/* How the chip sends HT frames and repeats frames */
#define MTNET_REG_MM20_PROT_CFG 0x136c
#define MTNET_PROT_CTRL GENMASK(17, 16)
#define MTNET_REG_TX_RETRY_CFG 0x134c
#define MTNET_TX_RETRY_SHORT GENMASK(7, 0)

/* Beacons, which the chip sends from slot 0 of its beacon memory */
#define MTNET_REG_BCN_BYPASS_MASK 0x108c
#define MTNET_REG_BEACON_TIME_CFG 0x1114
#define MTNET_BEACON_TIME_INTVAL GENMASK(15, 0)
#define MTNET_BEACON_TIME_EN (BIT(16) | GENMASK(18, 17) | BIT(19) | BIT(20))
#define MTNET_BEACON_BASE 0xc000
#define MTNET_BEACON_BODY_LEN (12 + 2 + 18)
#define MTNET_TXWI_LEN 20

/* The LED is active low on pin 2 of the MT_LED registers */
#define MTNET_LED_PIN 2
#define MTNET_REG_LED_CTRL 0x0770
#define MTNET_REG_LED_S0 (0x077c + 8 * MTNET_LED_PIN)
#define MTNET_REG_LED_S1 (0x0780 + 8 * MTNET_LED_PIN)
#define MTNET_LED_CTRL_REPLAY BIT(8 * MTNET_LED_PIN)
#define MTNET_LED_CTRL_KICK BIT(7 + 8 * MTNET_LED_PIN)
#define MTNET_LED_STATUS(on, off) (0xff << 8 | (on) << 16 | (off) << 24)
#define MTNET_BUFFER_LEN 2048
#define MTNET_RESERVED_STYPE 0x70
/* Internal event: the client's session no longer matches ours */
#define MTNET_STALE_SESSION 0xffff
#define MTNET_REASON_NOT_ASSOCIATED 7
#define MTNET_MAX_PLAIN_FRAMES 3
#define MTNET_SETUP_TIMEOUT_MS 8000
#define MTNET_PAIR_REQ 0x01
#define MTNET_PAIR_RESP 0x02
#define MTNET_ENABLE_ENCRYPTION 0x10
#define MTNET_QOS_HDR_LEN 26
#define MTNET_ACK_LEN 10
#define MTNET_CCMP_HDR_LEN 8
#define MTNET_CCMP_MIC_LEN 8
#define MTNET_KEY_LEN 16

static ushort channel;
module_param(channel, ushort, 0444);
MODULE_PARM_DESC(channel, "Wireless channel to use instead of the one picked by transmit power (0 = automatic). Valid: 1, 6, 11, 36, 40, 44, 48, 149, 153, 157, 161, 165");

static int active_channel;
module_param(active_channel, int, 0444);
MODULE_PARM_DESC(active_channel, "Channel in use, which userspace must set on the interface (read only)");

static bool pairing;
module_param(pairing, bool, 0644);
MODULE_PARM_DESC(pairing, "Announce pairing mode in the beacon, for up to 60 seconds");

/* GIP commands that count as the user doing something (see mtnet_note_input) */
#define MTNET_GIP_CMD_VIRTUAL_KEY 0x07
#define MTNET_GIP_CMD_INPUT 0x20
#define MTNET_GIP_CMD_AUDIO_SAMPLES 0x60
/* How long a powered-off controller gets to go quiet before the system sleeps */
#define MTNET_PWR_OFF_TIMEOUT_MS 5000
#define MTNET_PWR_OFF_QUIET_MS 1000
/* How long a suspend waits for the re-probe after the previous resume */
#define MTNET_REPROBE_WAIT_MS 10000

/* Both can be changed at any time; idle time doesn't build up while turned off */
static bool idle_poweroff = true;
module_param(idle_poweroff, bool, 0644);
MODULE_PARM_DESC(idle_poweroff, "Turn controllers off after idle_timeout minutes without input");

static unsigned int idle_timeout = 15;
module_param(idle_timeout, uint, 0644);
MODULE_PARM_DESC(idle_timeout, "Minutes without input before a controller is turned off (0 = never)");

/* Version 0, 9 bytes long, with the rate field: 6 Mb/s in 500 kb/s units */
static const u8 mtnet_radiotap[] = { 0, 0, 9, 0, 0x04, 0, 0, 0, 12 };
/* Version 0, 11 bytes long, with the MCS field: 20 MHz, long guard interval */
static const u8 mtnet_radiotap_audio[] = {
	0, 0, 11, 0, 0, 0, 0x08, 0, 0x07, 0, MTNET_AUDIO_MCS
};

struct mtnet_client {
	u8 address[ETH_ALEN];
	bool encryption_enabled;
	u64 tx_pn;
	u64 rx_pn;
	unsigned long last_rx;
	/* It has sent something since it associated */
	bool active;
	unsigned long last_stale;
	unsigned long added;
	u16 last_seq;
	unsigned int plain_frames;
	struct crypto_aead *aead;
	struct gip_adapter *adapter;
	/* GIP packets waiting for the controller to be awake (see mtnet_answer()) */
	struct sk_buff_head txq;
	struct sk_buff_head audioq;
	/* The frame that was sent last, until the controller acknowledges it */
	struct sk_buff *frame;
	u64 frame_ns;
	unsigned int frame_tries;
	/* When it last woke up, and when it was last sent something */
	u64 wake_ns;
	u64 sent_ns;
	/* Since when it's awake and waits for a frame, or 0 */
	u64 waiting_ns;
	/* When the last audio packet was sent, and how many were in this wake-up */
	u64 audio_ns;
	unsigned int audio_sent;
	/* Idle timeout: when the user last did something, and the last input report */
	unsigned long last_input;
	bool idle_off;
	u8 last_report[64];
	u8 last_report_len;
};

struct mtnet_event {
	struct work_struct work;
	u16 stype;
	u8 address[ETH_ALEN];
	u8 cmd;
};

enum mtnet_led {
	MTNET_LED_UNSET,
	MTNET_LED_OFF,
	MTNET_LED_ON,
	MTNET_LED_BLINK,
};

static struct {
	struct net_device *ndev;
	struct usb_device *udev;
	__le32 *regbuf;
	struct delayed_work button_work;
	enum mtnet_led led;
	bool button_down;
	struct packet_type ptype;
	/* Whether the chip sends beacons, the pairing flag in them, and the last error */
	bool beacon_on, beacon_pairing;
	int beacon_err;
	struct delayed_work timeout_work;
	struct work_struct poweroff_work;
	struct workqueue_struct *wq;
	spinlock_t lock;
	struct mtnet_client *clients[MTNET_MAX_CLIENTS];
	atomic_t seq;
	/* The frame on its way: when it was sent (0 once it's acknowledged), and to whom */
	u64 sent_ns;
	struct mtnet_client *sent_to;
	bool mgmt_acked;
	bool acks_seen;
	bool running;
	unsigned long pairing_since;
	unsigned long last_unknown;
	u8 tx_chains, rx_chains;
	/* Send on the second chain */
	bool second_chain;
	/* Microsoft's dongles: the pin of the amplifier, and the setting of the chip's output */
	u32 amplifier_pin, tx_alc, saved_tx_alc;
	bool amplifier_on;
	/* Something was changed for it, even if the rest failed */
	bool amplifier_touched;
	/* Wake on wireless */
	u8 cmd_ep;
	bool wow_armed;
	bool gate_installed;	/* the wake poster may point at our stub */
	u32 saved_rx_filter;
	/* Set while the re-probe after a resume hasn't brought the transport back */
	bool reprobing;
	/* To be re-probed once the whole system is awake, see mtnet_reprobe() */
	struct usb_interface *reprobe_intf;
	struct work_struct reprobe_work;
	/* The regulatory domain doesn't allow transmitting on the channel */
	bool tx_blocked;
	/* The dongle's interface: mt76x2u's callbacks are shared by all its devices */
	struct usb_interface *intf;
} mtnet;

/* What's to know about a queued packet, in its skb->cb. alloc_skb() clears that */
struct mtnet_tx_info {
	u64 queued_ns;
	bool audio;
	/* The answer to an encryption request, which already has its header */
	bool enable_encryption;
};

static struct mtnet_tx_info *mtnet_tx_info(struct sk_buff *skb)
{
	BUILD_BUG_ON(sizeof(struct mtnet_tx_info) > sizeof(skb->cb));
	return (struct mtnet_tx_info *)skb->cb;
}

static void mtnet_xmit(struct sk_buff *skb, bool audio)
{
	if (audio)
		memcpy(skb_push(skb, sizeof(mtnet_radiotap_audio)), mtnet_radiotap_audio,
		       sizeof(mtnet_radiotap_audio));
	else
		memcpy(skb_push(skb, sizeof(mtnet_radiotap)), mtnet_radiotap,
		       sizeof(mtnet_radiotap));
	skb->dev = mtnet.ndev;
	skb->protocol = htons(ETH_P_802_2);
	skb->pkt_type = PACKET_OUTGOING;
	skb_reset_mac_header(skb);
	skb_reset_network_header(skb);
	dev_queue_xmit(skb);
}

static __le16 mtnet_next_seq(void)
{
	return cpu_to_le16((atomic_inc_return(&mtnet.seq) & 0xfff) << 4);
}

static struct sk_buff *mtnet_alloc(unsigned int len)
{
	struct sk_buff *skb = alloc_skb(LL_MAX_HEADER + 64 + len + MTNET_CCMP_MIC_LEN, GFP_ATOMIC);

	if (skb)
		skb_reserve(skb, LL_MAX_HEADER + 64);
	return skb;
}

/*
 * mt76 doesn't report whether injected frames were acknowledged, but monitor interfaces
 * receive the acknowledgments too. Those don't say who sent them, so only one frame is on
 * its way at a time: until its acknowledgment arrives, or won't anymore.
 */
static bool mtnet_tx_busy(u64 now)
{
	return mtnet.acks_seen && mtnet.sent_ns &&
	       now - mtnet.sent_ns < MTNET_ACK_TIMEOUT_US * NSEC_PER_USEC;
}

/* Called with mtnet.lock held, right before the frame is sent. client: NULL for others */
static void mtnet_expect_ack(struct mtnet_client *client, u64 now)
{
	mtnet.sent_ns = now;
	mtnet.sent_to = client;
}

/* Management frame: 24-byte header, then the body */
static struct sk_buff *mtnet_mgmt_frame(u16 fc, const u8 *addr, const void *body, unsigned int len)
{
	struct ieee80211_hdr_3addr *hdr;
	struct sk_buff *skb = mtnet_alloc(sizeof(*hdr) + len);

	if (!skb)
		return NULL;
	hdr = skb_put_zero(skb, sizeof(*hdr));
	hdr->frame_control = cpu_to_le16(fc);
	ether_addr_copy(hdr->addr1, addr);
	ether_addr_copy(hdr->addr2, mtnet.ndev->dev_addr);
	ether_addr_copy(hdr->addr3, mtnet.ndev->dev_addr);
	hdr->seq_ctrl = mtnet_next_seq();
	if (len)
		skb_put_data(skb, body, len);
	return skb;
}

/* Returns true if the frame was acknowledged. Can sleep */
static bool mtnet_send_mgmt(u16 fc, const u8 *addr, const void *body, unsigned int len)
{
	struct sk_buff *skb = mtnet_mgmt_frame(fc, addr, body, len);
	int i;

	if (!skb)
		return false;
	spin_lock_bh(&mtnet.lock);
	while (mtnet_tx_busy(ktime_get_ns())) {
		spin_unlock_bh(&mtnet.lock);
		usleep_range(100, 200);
		spin_lock_bh(&mtnet.lock);
	}
	mtnet.mgmt_acked = false;
	mtnet_expect_ack(NULL, ktime_get_ns());
	spin_unlock_bh(&mtnet.lock);
	mtnet_xmit(skb, false);

	for (i = 0; i < 10 && !READ_ONCE(mtnet.mgmt_acked); i++)
		usleep_range(100, 200);
	return READ_ONCE(mtnet.mgmt_acked);
}

static void mtnet_send_null(const u8 *addr)
{
	struct ieee80211_qos_hdr *hdr;
	struct sk_buff *skb = mtnet_alloc(MTNET_QOS_HDR_LEN);

	if (!skb)
		return;
	hdr = skb_put_zero(skb, MTNET_QOS_HDR_LEN);
	hdr->frame_control = cpu_to_le16(IEEE80211_FTYPE_DATA | IEEE80211_STYPE_QOS_NULLFUNC |
					 IEEE80211_FCTL_FROMDS);
	ether_addr_copy(hdr->addr1, addr);
	ether_addr_copy(hdr->addr2, mtnet.ndev->dev_addr);
	ether_addr_copy(hdr->addr3, mtnet.ndev->dev_addr);
	hdr->seq_ctrl = mtnet_next_seq();
	mtnet_xmit(skb, false);
}

/* AAD and nonce as in IEEE 802.11 CCMP, for a QoS data frame with three addresses */
static int mtnet_ccmp(struct crypto_aead *aead, const u8 *hdr, u64 pn, u8 *data, unsigned int len,
		      bool encrypt)
{
	struct aead_request *req;
	struct scatterlist sg[2];
	u16 fc = get_unaligned_le16(hdr);
	unsigned int crypt_len = encrypt ? len + MTNET_CCMP_MIC_LEN : len;
	u8 *mem, *aad, *iv;
	int err, i;

	mem = kzalloc(sizeof(*req) + crypto_aead_reqsize(aead) + 24 + 16, GFP_ATOMIC);
	if (!mem)
		return -ENOMEM;
	req = (struct aead_request *)mem;
	aad = mem + sizeof(*req) + crypto_aead_reqsize(aead);
	iv = aad + 24;

	/* Clear the QoS subtype bits, retry, power management and more data. Set protected */
	fc &= ~(0x0070 | IEEE80211_FCTL_RETRY | IEEE80211_FCTL_PM | IEEE80211_FCTL_MOREDATA);
	fc |= IEEE80211_FCTL_PROTECTED;
	put_unaligned_le16(fc, aad);
	memcpy(aad + 2, hdr + 4, 18);
	aad[20] = hdr[22] & 0x0f;           /* sequence control: fragment number only */
	aad[21] = 0;
	aad[22] = hdr[24] & 0x0f;           /* QoS control: TID only */
	aad[23] = 0;

	/* CCM IV: length field size minus one, then the 13-byte nonce */
	iv[0] = 1;
	iv[1] = hdr[24] & 0x0f;
	memcpy(iv + 2, hdr + 10, ETH_ALEN);
	for (i = 0; i < 6; i++)
		iv[8 + i] = pn >> (8 * (5 - i));

	sg_init_table(sg, 2);
	sg_set_buf(&sg[0], aad, 24);
	sg_set_buf(&sg[1], data, encrypt ? crypt_len : len);

	aead_request_set_tfm(req, aead);
	aead_request_set_callback(req, 0, NULL, NULL);
	aead_request_set_ad(req, 24);
	aead_request_set_crypt(req, sg, sg, encrypt ? len : len, iv);
	err = encrypt ? crypto_aead_encrypt(req) : crypto_aead_decrypt(req);
	kfree_sensitive(mem);
	return err;
}

static struct mtnet_client *mtnet_find(const u8 *addr)
{
	int i;

	for (i = 0; i < MTNET_MAX_CLIENTS; i++)
		if (mtnet.clients[i] && ether_addr_equal(mtnet.clients[i]->address, addr))
			return mtnet.clients[i];
	return NULL;
}

static int mtnet_get_buffer(struct gip_adapter *adap, struct gip_adapter_buffer *buf)
{
	struct sk_buff *skb = mtnet_alloc(MTNET_BUFFER_LEN);

	if (!skb)
		return -ENOMEM;
	skb_reserve(skb, MTNET_QOS_HDR_LEN + MTNET_CCMP_HDR_LEN);
	buf->context = skb;
	buf->data = skb->data;
	buf->length = skb_tailroom(skb) - MTNET_CCMP_MIC_LEN;
	return 0;
}

static struct ieee80211_qos_hdr *mtnet_push_qos_hdr(struct sk_buff *skb,
						    struct mtnet_client *client, u16 fc)
{
	struct ieee80211_qos_hdr *hdr = skb_push(skb, MTNET_QOS_HDR_LEN);

	memset(hdr, 0, MTNET_QOS_HDR_LEN);
	hdr->frame_control = cpu_to_le16(fc);
	ether_addr_copy(hdr->addr1, client->address);
	ether_addr_copy(hdr->addr2, mtnet.ndev->dev_addr);
	ether_addr_copy(hdr->addr3, mtnet.ndev->dev_addr);
	hdr->seq_ctrl = mtnet_next_seq();
	return hdr;
}

/*
 * Only queues the packet: controllers sleep between the frames they send, so one
 * sent right away is mostly lost. mtnet_answer() sends it while they're awake.
 */
static int mtnet_submit_buffer(struct gip_adapter *adap, struct gip_adapter_buffer *buf)
{
	struct mtnet_client *client = dev_get_drvdata(&adap->dev);
	struct sk_buff *skb = buf->context;

	mtnet_tx_info(skb)->queued_ns = ktime_get_ns();
	if (buf->type == GIP_BUF_AUDIO) {
		mtnet_tx_info(skb)->audio = true;
		skb_put(skb, buf->length);
		skb_queue_tail(&client->audioq, skb);
		/* The controller went quiet: old audio is no use to it later */
		if (skb_queue_len(&client->audioq) > MTNET_AUDIOQ_MAX)
			dev_kfree_skb_any(skb_dequeue(&client->audioq));
		return 0;
	}
	if (skb_queue_len(&client->txq) >= MTNET_TXQ_MAX) {
		dev_kfree_skb_any(skb);
		return -ENOSPC;
	}
	skb_put(skb, buf->length);
	skb_queue_tail(&client->txq, skb);
	return 0;
}

/* Adds the headers to a queued packet, and encrypts it if needed. Frees it if that fails */
static struct sk_buff *mtnet_build_frame(struct mtnet_client *client, struct sk_buff *skb)
{
	u16 fc = IEEE80211_FTYPE_DATA | IEEE80211_STYPE_QOS_DATA | IEEE80211_FCTL_FROMDS;
	unsigned int len = skb->len;
	struct ieee80211_qos_hdr *hdr;

	if (mtnet_tx_info(skb)->enable_encryption)
		return skb;
	if (client->encryption_enabled) {
		u8 *ccmp = skb_push(skb, MTNET_CCMP_HDR_LEN);
		u64 pn = ++client->tx_pn;
		int err;

		ccmp[0] = pn;
		ccmp[1] = pn >> 8;
		ccmp[2] = 0;
		ccmp[3] = 0x20;     /* extended IV, key 0 */
		ccmp[4] = pn >> 16;
		ccmp[5] = pn >> 24;
		ccmp[6] = pn >> 32;
		ccmp[7] = pn >> 40;
		fc |= IEEE80211_FCTL_PROTECTED;

		hdr = mtnet_push_qos_hdr(skb, client, fc);

		err = mtnet_ccmp(client->aead, (u8 *)hdr, pn,
				 (u8 *)hdr + MTNET_QOS_HDR_LEN + MTNET_CCMP_HDR_LEN, len, true);
		if (err) {
			netdev_dbg(mtnet.ndev, "encryption failed: %d\n", err);
			dev_kfree_skb_any(skb);
			return NULL;
		}
		skb_put(skb, MTNET_CCMP_MIC_LEN);
	} else {
		mtnet_push_qos_hdr(skb, client, fc);
	}
	return skb;
}

/*
 * Audio is made every 8 ms, and controllers wake up slightly less often. Each packet
 * waits until it's 8 ms old, so there's still one to send when the next is made a bit
 * late. A second one goes out in the same wake-up when that's due as well, which is how
 * audio catches up after a wake-up that was missed. Without one that old, a newer one is
 * better than none, except at the start.
 */
static bool mtnet_audio_due(struct mtnet_client *client, u64 now)
{
	struct sk_buff *skb;
	unsigned long flags;
	u64 age = 0;

	/* mtnet_submit_buffer() can take packets out as well */
	spin_lock_irqsave(&client->audioq.lock, flags);
	skb = skb_peek(&client->audioq);
	if (skb)
		age = now - mtnet_tx_info(skb)->queued_ns;
	spin_unlock_irqrestore(&client->audioq.lock, flags);
	if (!skb)
		return false;
	if (age >= MTNET_AUDIO_DELAY_MS * NSEC_PER_MSEC)
		return client->audio_sent < 2;
	return !client->audio_sent &&
	       now - client->audio_ns < MTNET_AUDIO_STOP_MS * NSEC_PER_MSEC;
}

/* Audio goes first, because it's only useful in time */
static struct sk_buff *mtnet_next_packet(struct mtnet_client *client, u64 now)
{
	struct sk_buff *skb;

	if (mtnet_audio_due(client, now)) {
		skb = skb_dequeue(&client->audioq);
		if (skb) {
			client->audio_ns = now;
			client->audio_sent++;
			return skb;
		}
	}
	return skb_dequeue(&client->txq);
}

static void mtnet_free_frame(struct mtnet_client *client, bool delivered)
{
	/* The controller has the answer to its request, so it can decrypt what follows */
	if (delivered && mtnet_tx_info(client->frame)->enable_encryption && client->aead)
		client->encryption_enabled = true;
	dev_kfree_skb_any(client->frame);
	client->frame = NULL;
}

/* Sends a copy of the client's frame: only the flags change when it's sent again */
static void mtnet_send_frame(struct mtnet_client *client, u64 now)
{
	struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)client->frame->data;
	bool audio = mtnet_tx_info(client->frame)->audio;
	struct sk_buff *skb;

	/* The controller goes back to sleep after a frame without the More Data bit */
	if (now - client->wake_ns < MTNET_AWAKE_MAX_MS * NSEC_PER_MSEC &&
	    (mtnet_audio_due(client, now) || !skb_queue_empty(&client->txq)))
		hdr->frame_control |= cpu_to_le16(IEEE80211_FCTL_MOREDATA);
	else
		hdr->frame_control &= ~cpu_to_le16(IEEE80211_FCTL_MOREDATA);
	mtnet_expect_ack(client, now);
	client->frame_tries++;
	skb = skb_copy(client->frame, GFP_ATOMIC);
	/* From now on it's a repeat, which the controller recognizes by this and the number */
	hdr->frame_control |= cpu_to_le16(IEEE80211_FCTL_RETRY);
	if (!skb)
		return;
	memset(skb->cb, 0, sizeof(skb->cb));
	mtnet_xmit(skb, audio);
}

static void mtnet_send_next(struct mtnet_client *client, u64 now)
{
	struct sk_buff *skb = client->frame;

	client->waiting_ns = 0;
	client->sent_ns = now;
	if (skb && (mtnet_tx_info(skb)->audio ?
		    now - client->frame_ns > MTNET_REPEAT_AUDIO_MS * NSEC_PER_MSEC :
		    client->frame_tries >= MTNET_REPEAT_MAX)) {
		netdev_dbg(mtnet.ndev, "%pM didn't acknowledge a frame (%u bytes, audio %d)\n",
			   client->address, skb->len, mtnet_tx_info(skb)->audio);
		mtnet_free_frame(client, false);
	}
	while (!client->frame && (skb = mtnet_next_packet(client, now))) {
		client->frame = mtnet_build_frame(client, skb);
		client->frame_ns = now;
		client->frame_tries = 0;
	}
	if (client->frame) {
		mtnet_send_frame(client, now);
	} else {
		mtnet_expect_ack(client, now);
		mtnet_send_null(client->address);
	}
}

/* Sends a frame to the controller that went without one the longest */
static void mtnet_send_waiting(u64 now)
{
	struct mtnet_client *next = NULL;
	int i;

	for (i = 0; i < MTNET_MAX_CLIENTS; i++) {
		struct mtnet_client *client = mtnet.clients[i];

		/* If it's too late for this one, it would be asleep when the frame gets there */
		if (!client || !client->waiting_ns ||
		    now - client->waiting_ns > MTNET_ANSWER_MAX_US * NSEC_PER_USEC)
			continue;
		if (!next || client->sent_ns < next->sent_ns)
			next = client;
	}
	/* Don't let one that acknowledges nothing keep another from getting anything */
	if (next && (!mtnet_tx_busy(now) ||
		     now - next->sent_ns > MTNET_LEFT_OUT_MS * NSEC_PER_MSEC))
		mtnet_send_next(next, now);
}

/*
 * Controllers are in power save. Every 8 ms they wake up, send a frame, wait for one in
 * return, and go back to sleep once they've acknowledged it, unless it has the More Data
 * bit. A frame sent while they sleep is lost, and long runs of those make them give up on
 * the link.
 *
 * So this answers a frame from the controller with one frame, as Microsoft's firmware
 * does: the next packet, or a QoS Null if there's none. If there are more packets, the
 * next one goes out when the acknowledgment arrives (see mtnet_rx_ack()). A frame that
 * isn't acknowledged is sent again the next time, before any others, so that packets
 * arrive in order.
 *
 * Called with mtnet.lock held until the frame is handed to mac80211, so that packet
 * numbers go out in order.
 */
static void mtnet_answer(struct mtnet_client *client, bool always)
{
	u64 now = ktime_get_ns();

	/* It sent another frame in the same wake-up */
	if (!always && (now - client->wake_ns < MTNET_WAKE_MIN_MS * NSEC_PER_MSEC ||
			now - client->sent_ns < MTNET_WAKE_MIN_MS * NSEC_PER_MSEC))
		return;
	client->wake_ns = now;
	client->audio_sent = client->frame && mtnet_tx_info(client->frame)->audio;
	client->waiting_ns = now;
	mtnet_send_waiting(now);

	/* Without acknowledgments, send everything at once, and hope for the best */
	while (!mtnet.acks_seen && client->frame) {
		struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)client->frame->data;
		bool more = ieee80211_has_moredata(hdr->frame_control);

		mtnet_free_frame(client, true);
		if (more)
			mtnet_send_next(client, now);
	}
}

static void mtnet_rx_ack(void)
{
	struct mtnet_client *client;
	u64 now = ktime_get_ns();

	spin_lock_bh(&mtnet.lock);
	if (mtnet_tx_busy(now)) {
		client = mtnet.sent_to;
		if (client && client->frame) {
			struct ieee80211_hdr *hdr = (struct ieee80211_hdr *)client->frame->data;

			/* It stays awake if it was told that there's more */
			if (ieee80211_has_moredata(hdr->frame_control))
				client->waiting_ns = now;
			mtnet_free_frame(client, true);
		} else if (!client) {
			mtnet.mgmt_acked = true;
		}
		mtnet.sent_ns = 0;
		mtnet.sent_to = NULL;
		mtnet_send_waiting(now);
	}
	mtnet.acks_seen = true;
	spin_unlock_bh(&mtnet.lock);
}

static int mtnet_set_encryption_key(struct gip_adapter *adap, u8 *key, int len)
{
	struct mtnet_client *client = dev_get_drvdata(&adap->dev);
	struct crypto_aead *aead, *old;
	int err;

	if (len != MTNET_KEY_LEN)
		return -EINVAL;
	aead = crypto_alloc_aead("ccm(aes)", 0, CRYPTO_ALG_ASYNC);
	if (IS_ERR(aead))
		return PTR_ERR(aead);
	err = crypto_aead_setkey(aead, key, len);
	if (!err)
		err = crypto_aead_setauthsize(aead, MTNET_CCMP_MIC_LEN);
	if (err) {
		crypto_free_aead(aead);
		return err;
	}
	/* Transmit and receive both use the key and packet numbers under the lock */
	spin_lock_bh(&mtnet.lock);
	old = client->aead;
	client->aead = aead;
	/* Starts where the hardware key setup starts its IV: packet number 1 */
	client->tx_pn = 1;
	client->rx_pn = 0;
	spin_unlock_bh(&mtnet.lock);
	if (old)
		crypto_free_aead(old);
	netdev_dbg(mtnet.ndev, "encryption key set for %pM\n", client->address);
	return 0;
}

static struct gip_adapter_ops mtnet_adapter_ops = {
	.get_buffer = mtnet_get_buffer,
	.submit_buffer = mtnet_submit_buffer,
	.set_encryption_key = mtnet_set_encryption_key,
};

static void mtnet_remove_client(int index)
{
	struct mtnet_client *client;

	spin_lock_bh(&mtnet.lock);
	client = mtnet.clients[index];
	mtnet.clients[index] = NULL;
	if (mtnet.sent_to == client)
		mtnet.sent_to = NULL;
	spin_unlock_bh(&mtnet.lock);
	if (!client)
		return;
	netdev_dbg(mtnet.ndev, "client %pM removed\n", client->address);
	gip_destroy_adapter(client->adapter);
	skb_queue_purge(&client->txq);
	skb_queue_purge(&client->audioq);
	kfree_skb(client->frame);
	if (client->aead)
		crypto_free_aead(client->aead);
	kfree_sensitive(client);
}

/*
 * Tells a client to start over, so that both sides drop their session state. It's likely
 * asleep, so this goes on until it wakes up and acknowledges it.
 */
static void mtnet_send_disassoc(const u8 *addr)
{
	__le16 reason = cpu_to_le16(MTNET_REASON_NOT_ASSOCIATED);
	int i;

	for (i = 0; i < 20; i++)
		if (mtnet_send_mgmt(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_DISASSOC, addr,
				    &reason, sizeof(reason)))
			break;
}

static void mtnet_remove_address(const u8 *addr)
{
	int i;

	for (i = 0; i < MTNET_MAX_CLIENTS; i++) {
		bool match;

		spin_lock_bh(&mtnet.lock);
		match = mtnet.clients[i] && ether_addr_equal(mtnet.clients[i]->address, addr);
		spin_unlock_bh(&mtnet.lock);
		if (match)
			mtnet_remove_client(i);
	}
}

static void mtnet_associate(const u8 *addr, bool again)
{
	/* Capability 0, xone's status code and association ID, then 8 zero bytes */
	u8 body[14] = { 0x00, 0x00, 0x10, 0x01, 0x00, 0x0f };
	u16 stype = again ? IEEE80211_STYPE_REASSOC_RESP : IEEE80211_STYPE_ASSOC_RESP;
	struct mtnet_client *client;
	int i, slot = -1;
	bool restart;

	/* A repeat request means the last answer was missed, so always answer */
	mtnet_send_mgmt(IEEE80211_FTYPE_MGMT | stype, addr, body, sizeof(body));

	/*
	 * Controllers reassociate when they lost the link for a moment, and go on with the
	 * same key and packet numbers. When they associate, they start a new session. If it
	 * has sent nothing since the last time, it's a repeat request.
	 */
	spin_lock_bh(&mtnet.lock);
	client = mtnet_find(addr);
	if (client)
		client->last_rx = jiffies;
	restart = client && !again && client->active;
	spin_unlock_bh(&mtnet.lock);
	if (client && again)
		netdev_dbg(mtnet.ndev, "%pM is back, keeping its session\n", addr);
	if (restart) {
		netdev_dbg(mtnet.ndev, "%pM restarted, resetting its session\n", addr);
		mtnet_remove_address(addr);
	} else if (client) {
		return;
	}

	for (i = 0; i < MTNET_MAX_CLIENTS && slot < 0; i++)
		if (!mtnet.clients[i])
			slot = i;
	if (slot < 0)
		return;

	client = kzalloc(sizeof(*client), GFP_KERNEL);
	if (!client)
		return;
	ether_addr_copy(client->address, addr);
	skb_queue_head_init(&client->txq);
	skb_queue_head_init(&client->audioq);
	client->last_rx = jiffies;
	client->added = jiffies;
	client->last_input = jiffies;
	client->adapter = gip_create_adapter(&mtnet.ndev->dev, &mtnet_adapter_ops, 1);
	if (IS_ERR(client->adapter)) {
		netdev_err(mtnet.ndev, "could not create adapter: %ld\n", PTR_ERR(client->adapter));
		kfree(client);
		return;
	}
	dev_set_drvdata(&client->adapter->dev, client);

	spin_lock_bh(&mtnet.lock);
	mtnet.clients[slot] = client;
	spin_unlock_bh(&mtnet.lock);
	netdev_dbg(mtnet.ndev, "client %pM added\n", addr);
}

static void mtnet_handle_event(struct work_struct *work)
{
	struct mtnet_event *evt = container_of(work, struct mtnet_event, work);
	static const u8 pair_data[] = { MTNET_RESERVED_STYPE, MTNET_PAIR_RESP, 0x00, 0x45, 0x55,
					0x01, 0x0f, 0x8f, 0xff, 0x87, 0x1f };

	switch (evt->stype) {
	case IEEE80211_STYPE_DISASSOC:
		netdev_dbg(mtnet.ndev, "disconnect from %pM\n", evt->address);
		mtnet_remove_address(evt->address);
		break;
	case MTNET_STALE_SESSION:
		netdev_dbg(mtnet.ndev, "%pM has a different session, asking it to reconnect\n",
			   evt->address);
		mtnet_remove_address(evt->address);
		mtnet_send_disassoc(evt->address);
		break;
	case IEEE80211_STYPE_ASSOC_REQ:
		mtnet_associate(evt->address, false);
		break;
	case IEEE80211_STYPE_REASSOC_REQ:
		mtnet_associate(evt->address, true);
		break;
	case MTNET_RESERVED_STYPE:
		if (evt->cmd == MTNET_PAIR_REQ) {
			netdev_dbg(mtnet.ndev, "pair request from %pM\n", evt->address);
			mtnet_send_mgmt(IEEE80211_FTYPE_MGMT | MTNET_RESERVED_STYPE, evt->address,
					pair_data, sizeof(pair_data));
			WRITE_ONCE(pairing, false);
		} else {
			netdev_dbg(mtnet.ndev, "unhandled client command %#x from %pM\n",
				    evt->cmd, evt->address);
		}
		break;
	}
	kfree(evt);
}

static void mtnet_queue_event(u16 stype, const u8 *addr, u8 cmd)
{
	struct mtnet_event *evt = kzalloc(sizeof(*evt), GFP_ATOMIC);

	if (!evt)
		return;
	evt->stype = stype;
	evt->cmd = cmd;
	ether_addr_copy(evt->address, addr);
	INIT_WORK(&evt->work, mtnet_handle_event);
	queue_work(mtnet.wq, &evt->work);
}

/*
 * Answered right from the receive path, while the controller is awake: when it
 * misses the answer, it starts over and authentication doesn't finish
 */
static void mtnet_enable_encryption(const u8 *addr)
{
	static const u8 enc_data[] = { MTNET_RESERVED_STYPE, MTNET_ENABLE_ENCRYPTION, 0x00, 0x00 };
	struct sk_buff *skb = mtnet_mgmt_frame(IEEE80211_FTYPE_MGMT | MTNET_RESERVED_STYPE, addr,
					       enc_data, sizeof(enc_data));
	struct mtnet_client *client;

	netdev_dbg(mtnet.ndev, "encryption request from %pM\n", addr);
	if (!skb)
		return;
	mtnet_tx_info(skb)->enable_encryption = true;
	spin_lock_bh(&mtnet.lock);
	client = mtnet_find(addr);
	if (client) {
		skb_queue_head(&client->txq, skb);
		/* It waits for this, even if it just got another frame */
		mtnet_answer(client, true);
	}
	spin_unlock_bh(&mtnet.lock);
	if (!client)
		dev_kfree_skb_any(skb);
}

static void mtnet_stale_session(struct mtnet_client *client)
{
	if (client->last_stale && time_before(jiffies, client->last_stale + HZ))
		return;
	client->last_stale = jiffies;
	mtnet_queue_event(MTNET_STALE_SESSION, client->address, 0);
}

/* How far an axis must move from where it was at the last activity to count */
#define MTNET_IDLE_STICK_DEADZONE 3000	/* of -32768..32767 */
#define MTNET_IDLE_TRIGGER_DEADZONE 100	/* of 0..1023 */
/* Gamepad input: buttons, two triggers and four stick axes, 2 bytes each */
#define MTNET_GP_INPUT_LEN 14

static bool mtnet_axis_moved(const u8 *a, const u8 *b, unsigned int off, bool stick)
{
	int x = stick ? (s16)get_unaligned_le16(a + off) : get_unaligned_le16(a + off);
	int y = stick ? (s16)get_unaligned_le16(b + off) : get_unaligned_le16(b + off);

	return abs(x - y) > (stick ? MTNET_IDLE_STICK_DEADZONE : MTNET_IDLE_TRIGGER_DEADZONE);
}

/* True if a gamepad input report shows the user doing something since ref */
static bool mtnet_gamepad_active(const u8 *in, const u8 *ref, unsigned int len)
{
	/* Elite paddles (14 or 18) and the share button (18 or 26 from the end) */
	const int extras[] = { 14, 18, (int)len - 18, (int)len - 26 };
	unsigned int i;

	if (get_unaligned_le16(in) != get_unaligned_le16(ref))
		return true;
	for (i = 2; i < MTNET_GP_INPUT_LEN; i += 2)
		if (mtnet_axis_moved(in, ref, i, i >= 6))
			return true;
	for (i = 0; i < ARRAY_SIZE(extras); i++)
		if (extras[i] >= MTNET_GP_INPUT_LEN && extras[i] < len && in[extras[i]] != ref[extras[i]])
			return true;
	return false;
}

/*
 * Tracks user activity for the idle timeout. Called with mtnet.lock held, on a
 * decrypted GIP packet. Controllers keep sending input reports while untouched,
 * with timestamps that change every time and sticks that wander a little, so a
 * gamepad report counts only for a button, or a trigger or stick moved past a
 * deadzone from where it was at the last activity; the rest of the report is
 * ignored. Other input reports count when anything but the sequence number
 * changes. The Guide button (a virtual key) and headset audio count as they come.
 */
static void mtnet_note_input(struct mtnet_client *client, const u8 *p, unsigned int len)
{
	unsigned int hdr = 3, n;
	const u8 *body;
	bool active;

	if (len < 4)
		return;
	switch (p[0]) {
	case MTNET_GIP_CMD_INPUT:
		break;
	case MTNET_GIP_CMD_VIRTUAL_KEY:
	case MTNET_GIP_CMD_AUDIO_SAMPLES:
		goto active;
	default:
		return;
	}
	/* Header: command, options, sequence, then the length as a varint */
	while (hdr < len && (p[hdr] & 0x80))
		hdr++;
	if (++hdr > len)
		return;
	body = p + hdr;
	n = min_t(unsigned int, len - hdr, sizeof(client->last_report));
	/*
	 * The first report (or one with a new layout) only sets the reference:
	 * an untouched controller can send its first one long after connecting.
	 */
	if (n != client->last_report_len) {
		memcpy(client->last_report, body, n);
		client->last_report_len = n;
		return;
	}
	if (n >= MTNET_GP_INPUT_LEN)
		active = mtnet_gamepad_active(body, client->last_report, n);
	else
		active = memcmp(body, client->last_report, n);
	if (!active)
		return;
	/* The reference moves only with activity, so slow drift can't add up */
	memcpy(client->last_report, body, n);
	client->last_report_len = n;
active:
	client->last_input = jiffies;
	client->idle_off = false;
}

static void mtnet_rx_data(struct sk_buff *skb, u8 *f, unsigned int len)
{
	u16 fc = get_unaligned_le16(f);
	const u8 *addr2 = f + 10;
	struct mtnet_client *client;
	u8 *payload = f + MTNET_QOS_HDR_LEN;
	unsigned int plen;
	u16 seq;

	if (len < MTNET_QOS_HDR_LEN)
		return;
	plen = len - MTNET_QOS_HDR_LEN;

	spin_lock_bh(&mtnet.lock);
	client = mtnet_find(addr2);
	if (!client) {
		/* Encrypted data from a client we don't know: it thinks it's still connected */
		if ((fc & IEEE80211_FCTL_PROTECTED) &&
		    time_after(jiffies, mtnet.last_unknown + HZ)) {
			mtnet.last_unknown = jiffies;
			mtnet_queue_event(MTNET_STALE_SESSION, addr2, 0);
		}
		goto out;
	}
	client->last_rx = jiffies;
	client->active = true;

	/* QoS Null frames only keep the link alive */
	if ((fc & IEEE80211_FCTL_STYPE) != IEEE80211_STYPE_QOS_DATA)
		goto out;

	/* Monitor interfaces don't filter retransmissions, and GIP can't handle repeats */
	seq = get_unaligned_le16(f + 22);
	if ((fc & IEEE80211_FCTL_RETRY) && seq == client->last_seq)
		goto out;
	client->last_seq = seq;

	if (fc & IEEE80211_FCTL_PROTECTED) {
		u64 pn;

		if (!client->aead) {
			mtnet_stale_session(client);
			goto out;
		}
		client->plain_frames = 0;
		if (plen < MTNET_CCMP_HDR_LEN + MTNET_CCMP_MIC_LEN)
			goto out;
		pn = (u64)payload[0] | (u64)payload[1] << 8 | (u64)payload[4] << 16 |
		     (u64)payload[5] << 24 | (u64)payload[6] << 32 | (u64)payload[7] << 40;
		/* Also drops retransmissions of a frame already received */
		if (pn <= client->rx_pn)
			goto out;
		payload += MTNET_CCMP_HDR_LEN;
		plen -= MTNET_CCMP_HDR_LEN;
		if (mtnet_ccmp(client->aead, f, pn, payload, plen, false))
			goto out;
		client->rx_pn = pn;
		plen -= MTNET_CCMP_MIC_LEN;
	} else if (client->encryption_enabled && ++client->plain_frames >= MTNET_MAX_PLAIN_FRAMES) {
		/* It dropped its key. A few can still be in flight as encryption starts. */
		mtnet_stale_session(client);
		goto out;
	}
	mtnet_note_input(client, payload, plen);
	gip_process_buffer(client->adapter, payload, plen);
out:
	/* After GIP, whose answer can go out right away */
	if (client)
		mtnet_answer(client, false);
	spin_unlock_bh(&mtnet.lock);
}

static int mtnet_rx(struct sk_buff *skb, struct net_device *dev, struct packet_type *pt,
		    struct net_device *orig)
{
	unsigned int rt_len, len;
	u8 *f;
	u16 fc;

	if (!READ_ONCE(mtnet.running))
		goto drop;
	/* Frames are decrypted in place, so not in a buffer that a capture also gets */
	skb = skb_share_check(skb, GFP_ATOMIC);
	if (!skb)
		return NET_RX_DROP;
	skb = xone_skb_unshare(skb, GFP_ATOMIC);
	if (!skb)
		return NET_RX_DROP;
	/* Monitor frames arrive with the radiotap header at the MAC header */
	skb_push(skb, skb->data - skb_mac_header(skb));
	if (skb_linearize(skb) || skb->len < sizeof(struct ieee80211_radiotap_header))
		goto drop;
	rt_len = get_unaligned_le16(skb->data + 2);
	if (rt_len < sizeof(struct ieee80211_radiotap_header) || skb->len < rt_len + MTNET_ACK_LEN)
		goto drop;
	f = skb->data + rt_len;
	len = skb->len - rt_len;
	/* Frames with a bad checksum are also delivered to monitors, but flagged */
	if (skb->data[4] & BIT(IEEE80211_RADIOTAP_FLAGS)) {
		int off = 8;
		u32 present = get_unaligned_le32(skb->data + 4);

		while (present & BIT(IEEE80211_RADIOTAP_EXT)) {
			/* rt_len is within the skb, checked above */
			if (off + sizeof(present) > rt_len)
				goto drop;
			present = get_unaligned_le32(skb->data + off);
			off += 4;
		}
		if (skb->data[4] & BIT(IEEE80211_RADIOTAP_TSFT))
			off = ALIGN(off, 8) + 8;
		if (off < rt_len && (skb->data[off] & IEEE80211_RADIOTAP_F_BADFCS))
			goto drop;
		if (off < rt_len && (skb->data[off] & IEEE80211_RADIOTAP_F_FCS)) {
			if (len < MTNET_ACK_LEN + 4)
				goto drop;
			len -= 4;
		}
	}
	if (!ether_addr_equal(f + 4, dev->dev_addr))
		goto drop;

	fc = get_unaligned_le16(f);
	if (ieee80211_is_ack(cpu_to_le16(fc))) {
		mtnet_rx_ack();
		goto drop;
	}
	if (len < 24 || ether_addr_equal(f + 10, dev->dev_addr))
		goto drop;
	switch (fc & IEEE80211_FCTL_FTYPE) {
	case IEEE80211_FTYPE_DATA:
		mtnet_rx_data(skb, f, len);
		break;
	case IEEE80211_FTYPE_MGMT:
		switch (fc & IEEE80211_FCTL_STYPE) {
		case IEEE80211_STYPE_ASSOC_REQ:
		case IEEE80211_STYPE_REASSOC_REQ:
		case IEEE80211_STYPE_DISASSOC:
			if (is_valid_ether_addr(f + 10))
				mtnet_queue_event(fc & IEEE80211_FCTL_STYPE, f + 10, 0);
			break;
		case MTNET_RESERVED_STYPE:
			if (len < 26 || f[24] != MTNET_RESERVED_STYPE)
				break;
			if (f[25] == MTNET_ENABLE_ENCRYPTION)
				mtnet_enable_encryption(f + 10);
			else
				mtnet_queue_event(MTNET_RESERVED_STYPE, f + 10, f[25]);
			break;
		}
		break;
	}
drop:
	kfree_skb(skb);
	return NET_RX_SUCCESS;
}

static int mtnet_reg_read(u32 addr, u32 *val)
{
	int ret = usb_control_msg(mtnet.udev, usb_rcvctrlpipe(mtnet.udev, 0), MTNET_VEND_MULTI_READ,
				  USB_DIR_IN | USB_TYPE_VENDOR, addr >> 16, addr & 0xffff,
				  mtnet.regbuf, sizeof(*mtnet.regbuf), MTNET_VEND_TIMEOUT_MS);

	if (ret != sizeof(*mtnet.regbuf))
		return ret < 0 ? ret : -EIO;
	*val = le32_to_cpu(*mtnet.regbuf);
	return 0;
}

static int mtnet_reg_write(u32 addr, u32 val)
{
	int ret;

	*mtnet.regbuf = cpu_to_le32(val);
	ret = usb_control_msg(mtnet.udev, usb_sndctrlpipe(mtnet.udev, 0), MTNET_VEND_MULTI_WRITE,
			      USB_DIR_OUT | USB_TYPE_VENDOR, addr >> 16, addr & 0xffff,
			      mtnet.regbuf, sizeof(*mtnet.regbuf), MTNET_VEND_TIMEOUT_MS);
	if (ret != sizeof(*mtnet.regbuf))
		return ret < 0 ? ret : -EIO;
	return 0;
}

static int mtnet_reg_rmw(u32 addr, u32 mask, u32 val)
{
	u32 old;
	int err = mtnet_reg_read(addr, &old);

	if (err)
		return err;
	return mtnet_reg_write(addr, (old & ~mask) | val);
}

static void mtnet_set_chains(void)
{
	u32 val, rx = mtnet.rx_chains > 1 ? MTNET_AGC0_RX_CHAINS_2 : 0;
	bool second = mtnet.second_chain;

	if (mtnet.tx_chains > 1 || mtnet_reg_read(MTNET_REG_TX_PIN_CFG, &val) ||
	    (val & MTNET_TX_PIN_TXANT) == (second ? 0xc : 0x3))
		return;

	netdev_dbg(mtnet.ndev, "selecting one transmit chain\n");
	if (mtnet_reg_rmw(MTNET_REG_BBP_IBI9, BIT(11), 0) ||
	    mtnet_reg_rmw(MTNET_REG_BBP_TXBE5, GENMASK(1, 0), second ? 1 : 0) ||
	    mtnet_reg_rmw(MTNET_REG_BBP_CORE32, GENMASK(21, 20), (second ? 1 : 2) << 20) ||
	    mtnet_reg_rmw(MTNET_REG_BBP_CORE33, GENMASK(12, 9), (second ? 1 : 4) << 9) ||
	    mtnet_reg_rmw(MTNET_REG_BBP_AGC0, MTNET_AGC0_RX_CHAINS,
			  second ? MTNET_AGC0_RX_CHAIN_1 : rx))
		return;
	mtnet_reg_rmw(MTNET_REG_TX_PIN_CFG, MTNET_TX_PIN_TXANT, second ? 0xc : 0x3);
}

static void mtnet_set_amplifier(void)
{
	u32 val;

	if (!mtnet.tx_alc || mtnet_reg_read(MTNET_REG_TX_ALC_CFG_4, &val) ||
	    (val == mtnet.tx_alc && mtnet.amplifier_on))
		return;

	netdev_dbg(mtnet.ndev, "turning on the amplifier\n");
	/* If an earlier attempt failed halfway, it's our own setting already */
	if (val != mtnet.tx_alc || !mtnet.amplifier_touched)
		mtnet.saved_tx_alc = val;
	mtnet.amplifier_touched = true;
	mtnet.amplifier_on =
		!mtnet_reg_write(MTNET_REG_TX_ALC_CFG_4, mtnet.tx_alc) &&
		!mtnet_reg_rmw(MTNET_REG_PIN_OUTPUT, MTNET_PINS, mtnet.amplifier_pin) &&
		!mtnet_reg_rmw(MTNET_REG_PIN_INPUT, MTNET_PINS, 0) &&
		!mtnet_reg_rmw(MTNET_REG_PIN_FUNCTION_0, 0xf0f0, 0x1010) &&
		!mtnet_reg_rmw(MTNET_REG_PIN_FUNCTION_16, 0xf000, 0x1000);
}

/* mt76x2u expects it to be off */
static void mtnet_stop_amplifier(void)
{
	if (!mtnet.amplifier_touched)
		return;
	mtnet.amplifier_touched = false;
	mtnet.amplifier_on = false;
	mtnet_reg_rmw(MTNET_REG_PIN_OUTPUT, MTNET_PINS, 0);
	mtnet_reg_write(MTNET_REG_TX_ALC_CFG_4, mtnet.saved_tx_alc);
}

/* mt76x2u undoes these when it changes the channel, so this runs repeatedly */
static void mtnet_set_radio(void)
{
	struct mutex *lock = &mtnet.ndev->ieee80211_ptr->wiphy->mtx;

	/*
	 * Not while mt76x2u is changing the channel. Whoever holds the lock can also be
	 * waiting for this work to stop, so don't wait for it.
	 */
	if (!mutex_trylock(lock))
		return;
	mtnet_set_chains();
	mtnet_set_amplifier();
	mutex_unlock(lock);
}

/*
 * Controllers are only awake for a moment (see mtnet_answer()). An RTS before each HT
 * frame takes most of that. The chip resends a frame up to 15 times, which is over soon
 * if the controller is awake. If it isn't, the last of them reach it when it wakes up the
 * next time, and the answer it's waiting for then comes too late again. So like Microsoft's
 * firmware, only resend it once.
 */
static int mtnet_set_tx_config(void)
{
	int err = mtnet_reg_rmw(MTNET_REG_MM20_PROT_CFG, MTNET_PROT_CTRL, 0);

	return err ? err : mtnet_reg_rmw(MTNET_REG_TX_RETRY_CFG, MTNET_TX_RETRY_SHORT, 1);
}

static void mtnet_set_hw_address(void)
{
	const u8 *addr = mtnet.ndev->dev_addr;
	u32 dw0 = get_unaligned_le32(addr);
	u32 dw1 = get_unaligned_le16(addr + 4);
	u32 val;

	/* mt76x2u can rewrite these when it reconfigures, so this runs repeatedly */
	if (mtnet_reg_read(MTNET_REG_MAC_ADDR_DW0, &val) || val != dw0 ||
	    mtnet_reg_read(MTNET_REG_MAC_ADDR_DW1, &val) || (val & 0xffff) != dw1) {
		netdev_dbg(mtnet.ndev, "setting the hardware address to %pM\n", addr);
		if (mtnet_reg_write(MTNET_REG_MAC_ADDR_DW0, dw0) ||
		    mtnet_reg_rmw(MTNET_REG_MAC_ADDR_DW1, 0xffff, dw1))
			return;
	}
	if (mtnet_reg_read(MTNET_REG_MAC_BSSID_DW0, &val) || val != dw0 ||
	    mtnet_reg_read(MTNET_REG_MAC_BSSID_DW1, &val) || (val & 0xffff) != dw1) {
		if (mtnet_reg_write(MTNET_REG_MAC_BSSID_DW0, dw0))
			return;
		mtnet_reg_rmw(MTNET_REG_MAC_BSSID_DW1, 0xffff, dw1);
	}
}

/* 4 bytes at a time, through the same vendor request as registers */
static int mtnet_mem_write(u32 addr, const u8 *data, unsigned int len)
{
	unsigned int i;
	int err;

	for (i = 0; i < len; i += 4) {
		u32 val = 0;

		memcpy(&val, data + i, min(4U, len - i));
		err = mtnet_reg_write(addr + i, le32_to_cpu((__force __le32)val));
		if (err)
			return err;
	}
	return 0;
}

/*
 * Controllers set their clock by the timestamp in the beacons and wake up by it, so they
 * have to be on time, and the chip's own timer sends them. That also keeps the dongle
 * visible while the host sleeps. Layout is mt76x02's AP-mode beacon support: a TXWI and
 * the frame in beacon memory slot 0, the slot enabled in the bypass mask, then the TBTT
 * timer on.
 */
static int mtnet_start_beacon(void)
{
	static const u8 prefix[] = { 0xdd, 0x10, 0x00, 0x50, 0xf2, 0x11, 0x01, 0x10 };
	const u8 *mac = mtnet.ndev->dev_addr;
	u8 buf[MTNET_TXWI_LEN + 24 + MTNET_BEACON_BODY_LEN] = {};
	struct ieee80211_hdr_3addr *hdr = (void *)(buf + MTNET_TXWI_LEN);
	unsigned int flen = 24 + MTNET_BEACON_BODY_LEN;
	u8 *body = buf + MTNET_TXWI_LEN + 24, *ie = body + 14;
	bool pair = READ_ONCE(pairing);
	u32 val;
	int err;

	/* TXWI: insert the TSF (flags TS), OFDM 6 Mb/s, no ACK, hardware sequence */
	put_unaligned_le16(BIT(3), buf);
	put_unaligned_le16(1 << 13, buf + 2);
	buf[4] = BIT(1);
	buf[5] = 0xff;
	put_unaligned_le16(flen, buf + 6);

	hdr->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_BEACON);
	eth_broadcast_addr(hdr->addr1);
	ether_addr_copy(hdr->addr2, mac);
	ether_addr_copy(hdr->addr3, mac);

	/* The chip fills in the timestamp, body[0..7]. body[12..13] is an empty SSID element */
	put_unaligned_le16(MTNET_BEACON_TU, body + 8);
	put_unaligned_le16(0xc631, body + 10);
	memcpy(ie, prefix, sizeof(prefix));
	ie[8] = pair ? 1 : 0;
	ie[9] = 0xa5;
	ie[10] = 0x30;
	ie[11] = 0x99;
	ie[12] = active_channel;

	err = mtnet_reg_write(MTNET_REG_BCN_BYPASS_MASK, 0xffffffff);
	if (!err)
		err = mtnet_mem_write(MTNET_BEACON_BASE, buf, sizeof(buf));
	if (!err)
		err = mtnet_reg_write(MTNET_REG_MAC_BSSID_DW0, get_unaligned_le32(mac));
	if (!err)
		err = mtnet_reg_read(MTNET_REG_MAC_BSSID_DW1, &val);
	if (!err)
		err = mtnet_reg_write(MTNET_REG_MAC_BSSID_DW1,
				      (val & ~GENMASK(15, 0)) | get_unaligned_le16(mac + 4));
	if (!err)
		err = mtnet_reg_write(MTNET_REG_BCN_BYPASS_MASK, 0xffffff7f);
	if (!err)
		err = mtnet_reg_rmw(MTNET_REG_BEACON_TIME_CFG,
				    MTNET_BEACON_TIME_INTVAL | MTNET_BEACON_TIME_EN,
				    (MTNET_BEACON_TU << 4) | MTNET_BEACON_TIME_EN);
	mtnet.beacon_on = !err;
	mtnet.beacon_pairing = pair;
	return err;
}

static void mtnet_stop_beacon(void)
{
	mtnet_reg_rmw(MTNET_REG_BEACON_TIME_CFG, BIT(16) | BIT(19) | BIT(20), 0);
	mtnet_reg_write(MTNET_REG_BCN_BYPASS_MASK, 0xffffffff);
	mtnet.beacon_on = false;
}

/*
 * Called repeatedly, so if starting the beacon fails, it's tried again until it works. The
 * kernel drops frames that we send on a channel where the country doesn't allow it, but the
 * chip's beacons don't pass through there, so they have to be stopped here.
 */
static void mtnet_update_beacon(void)
{
	int err;

	if (mtnet.tx_blocked) {
		if (mtnet.beacon_on)
			mtnet_stop_beacon();
		return;
	}
	if (mtnet.beacon_on && READ_ONCE(pairing) == mtnet.beacon_pairing)
		return;
	err = mtnet_set_tx_config();
	if (!err)
		err = mtnet_start_beacon();
	if (err && !mtnet.beacon_err)
		netdev_warn(mtnet.ndev,
			    "can't start the beacon, so controllers won't find the dongle: %d\n",
			    err);
	else if (!err && mtnet.beacon_err)
		netdev_info(mtnet.ndev, "the beacon has started now\n");
	mtnet.beacon_err = err;
}

static void mtnet_set_led(enum mtnet_led led)
{
	u32 status;

	if (led == mtnet.led)
		return;
	switch (led) {
	case MTNET_LED_ON:
		status = MTNET_LED_STATUS(0x00, 0xff);
		break;
	case MTNET_LED_BLINK:
		status = MTNET_LED_STATUS(0x10, 0x10);
		break;
	default:
		status = MTNET_LED_STATUS(0xff, 0x00);
		break;
	}
	if (mtnet_reg_write(MTNET_REG_LED_S0, status) ||
	    mtnet_reg_write(MTNET_REG_LED_S1, status) ||
	    mtnet_reg_write(MTNET_REG_LED_CTRL, MTNET_LED_CTRL_REPLAY | MTNET_LED_CTRL_KICK))
		return;
	mtnet.led = led;
}

/* Polled, because this firmware sends no event for the button */
static void mtnet_button(struct work_struct *work)
{
	enum mtnet_led led = MTNET_LED_OFF;
	u32 val;
	int i;

	if (!mtnet_reg_read(MTNET_REG_BUTTON, &val)) {
		bool down = !(val & MTNET_BUTTON_RELEASED);

		if (down && !mtnet.button_down) {
			netdev_dbg(mtnet.ndev, "button pressed\n");
			mtnet.pairing_since = 0;
			WRITE_ONCE(pairing, true);
		}
		mtnet.button_down = down;
	}

	if (READ_ONCE(pairing)) {
		led = MTNET_LED_BLINK;
	} else {
		spin_lock_bh(&mtnet.lock);
		for (i = 0; i < MTNET_MAX_CLIENTS; i++)
			if (mtnet.clients[i])
				led = MTNET_LED_ON;
		spin_unlock_bh(&mtnet.lock);
	}
	mtnet_set_led(led);
	mtnet_update_beacon();
	mtnet_set_radio();
	mtnet_set_hw_address();

	queue_delayed_work(mtnet.wq, &mtnet.button_work, msecs_to_jiffies(MTNET_BUTTON_MS));
}

/*
 * mac80211 silently drops frames sent on a channel that doesn't allow
 * initiating radiation, such as every 5 GHz channel while no country is set.
 */
static bool mtnet_channel_allowed(int ch)
{
	struct wiphy *wiphy = mtnet.ndev->ieee80211_ptr->wiphy;
	enum nl80211_band band = ch > 14 ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ;
	struct cfg80211_chan_def chandef;
	struct ieee80211_channel *chan;

	chan = ieee80211_get_channel(wiphy, ieee80211_channel_to_frequency(ch, band));
	if (!chan)
		return false;
	cfg80211_chandef_create(&chandef, chan, NL80211_CHAN_HT20);
	return cfg80211_reg_can_beacon(wiphy, &chandef, NL80211_IFTYPE_MONITOR);
}

/*
 * Controllers can't connect on a channel that isn't allowed, with nothing to show
 * why, so log it. Checked repeatedly, as the country is often set only once Wi-Fi
 * connects.
 */
static void mtnet_check_channel(void)
{
	bool blocked = !mtnet_channel_allowed(active_channel);

	if (blocked == mtnet.tx_blocked)
		return;
	mtnet.tx_blocked = blocked;
	if (blocked)
		netdev_warn(mtnet.ndev,
			    "transmitting on channel %d isn't allowed, so controllers can't connect: set your country (iw reg set) or another channel\n",
			    active_channel);
	else
		netdev_info(mtnet.ndev, "transmitting on channel %d is allowed now\n",
			    active_channel);
}

#define MTNET_REG_EFUSE_CTRL 0x0024
#define MTNET_REG_EFUSE_DATA 0x0028
#define MTNET_EFUSE_CTRL_AOUT GENMASK(5, 0)
#define MTNET_EFUSE_CTRL_MODE GENMASK(7, 6)
#define MTNET_EFUSE_CTRL_AIN GENMASK(25, 16)
#define MTNET_EFUSE_CTRL_KICK BIT(30)
#define MTNET_EFUSE_BLOCK_LEN 16

/* Reads one 16-byte block, as mt76x02_efuse_read() does */
static int mtnet_efuse_read(u16 addr, u8 *data)
{
	int i, err;
	u32 val;

	err = mtnet_reg_rmw(MTNET_REG_EFUSE_CTRL, MTNET_EFUSE_CTRL_AIN | MTNET_EFUSE_CTRL_MODE,
			    FIELD_PREP(MTNET_EFUSE_CTRL_AIN, addr) | MTNET_EFUSE_CTRL_KICK);
	for (i = 0; !err; i++) {
		err = mtnet_reg_read(MTNET_REG_EFUSE_CTRL, &val);
		if (err || !(val & MTNET_EFUSE_CTRL_KICK))
			break;
		if (i == 20)
			return -ETIMEDOUT;
		usleep_range(500, 1000);
	}
	if (err)
		return err;
	/* The block was never written */
	if ((val & MTNET_EFUSE_CTRL_AOUT) == MTNET_EFUSE_CTRL_AOUT)
		return -ENODATA;
	for (i = 0; i < MTNET_EFUSE_BLOCK_LEN; i += 4) {
		err = mtnet_reg_read(MTNET_REG_EFUSE_DATA + i, &val);
		if (err)
			return err;
		put_unaligned_le32(val, data + i);
	}
	return 0;
}

static void mtnet_read_chains(void)
{
	u8 efuse[MTNET_EFUSE_BLOCK_LEN], conf;
	int err;

	/* As Microsoft's dongles */
	mtnet.tx_chains = 1;
	mtnet.rx_chains = 2;
	err = mtnet_efuse_read(round_down(MTNET_EFUSE_NIC_CONF_0, MTNET_EFUSE_BLOCK_LEN), efuse);
	if (err) {
		netdev_warn(mtnet.ndev, "can't read the number of radio chains: %d\n", err);
		return;
	}
	conf = efuse[MTNET_EFUSE_NIC_CONF_0 % MTNET_EFUSE_BLOCK_LEN];
	mtnet.tx_chains = FIELD_GET(MTNET_EFUSE_TX_CHAINS, conf);
	mtnet.rx_chains = FIELD_GET(MTNET_EFUSE_RX_CHAINS, conf);
	netdev_dbg(mtnet.ndev, "radio chains: transmit %u, receive %u\n", mtnet.tx_chains,
		   mtnet.rx_chains);
}

/* Used if the dongle's transmit power can't be read */
#define MTNET_DEFAULT_CHANNEL 153

/*
 * Picks the first channel with the highest transmit power in the EFUSE (chain 0),
 * preferring 5 GHz, from the same channels and in the same way as xone_dongle.
 * Channels that don't allow transmitting are only picked if none do. The channel
 * parameter replaces the pick if it's one of these channels and has a power set.
 */
static int mtnet_pick_channel(void)
{
	/* Where each channel's group has its power, and the channel's offset to it */
	static const struct {
		u8 channel, power, offset;
	} table[] = {
		{ 1, 0x58, 0x59 }, { 6, 0x58, 0x5a }, { 11, 0x58, 0x5b },
		{ 36, 0x69, 0x6a }, { 40, 0x69, 0x6a }, { 44, 0x69, 0x6b }, { 48, 0x69, 0x6b },
		{ 149, 0x7d, 0x7e }, { 153, 0x7d, 0x7e }, { 157, 0x7d, 0x7f },
		{ 161, 0x7d, 0x7f }, { 165, 0x7d, 0x7f },
	};
	int i, err, best = MTNET_DEFAULT_CHANNEL, best_power = 0;
	bool best_allowed = false, best_5ghz = false;
	bool supported = false, has_power = false;
	u8 efuse[3 * MTNET_EFUSE_BLOCK_LEN];

	for (i = 0; i < ARRAY_SIZE(table); i++)
		if (table[i].channel == channel)
			supported = true;

	for (i = 0; i < 3; i++) {
		err = mtnet_efuse_read(0x50 + i * MTNET_EFUSE_BLOCK_LEN,
				       efuse + i * MTNET_EFUSE_BLOCK_LEN);
		if (err) {
			netdev_warn(mtnet.ndev, "can't read the transmit power: %d\n", err);
			return supported ? channel : best;
		}
	}

	for (i = 0; i < ARRAY_SIZE(table); i++) {
		int ch = table[i].channel, power = efuse[table[i].power - 0x50];
		u8 offset = efuse[table[i].offset - 0x50];
		bool allowed = mtnet_channel_allowed(ch), is_5ghz = ch > 14;

		if (!power || power == 0xff)
			continue;
		/* In 0.5 dB steps: bit 7 enables the offset, bit 6 is set if it's positive */
		if (offset != 0xff && offset & BIT(7))
			power += offset & BIT(6) ? offset & GENMASK(5, 0) :
						   -(int)(offset & GENMASK(5, 0));
		netdev_dbg(mtnet.ndev, "channel %d: power %d%s\n", ch, power,
			   allowed ? "" : ", not allowed");
		if (ch == channel)
			has_power = true;
		if (allowed != best_allowed) {
			if (!allowed)
				continue;
		} else if (is_5ghz == best_5ghz && power <= best_power) {
			continue;
		}
		best = ch;
		best_power = power;
		best_allowed = allowed;
		best_5ghz = is_5ghz;
	}

	if (!channel)
		return best;
	if (!supported) {
		netdev_warn(mtnet.ndev, "channel %u is not supported, using %d\n", channel, best);
		return best;
	}
	if (!has_power) {
		netdev_warn(mtnet.ndev, "channel %u has no transmit power set, using %d\n",
			    channel, best);
		return best;
	}
	return channel;
}

/* Replaces the lost-client event Microsoft's firmware sends */
static void mtnet_timeout(struct work_struct *work)
{
	int i;

	mtnet_check_channel();

	/* Nothing else ends pairing mode if no controller asks to pair */
	if (!READ_ONCE(pairing))
		mtnet.pairing_since = 0;
	else if (!mtnet.pairing_since)
		mtnet.pairing_since = jiffies;
	else if (time_after(jiffies, mtnet.pairing_since +
			    msecs_to_jiffies(MTNET_PAIRING_TIMEOUT_MS)))
		WRITE_ONCE(pairing, false);

	for (i = 0; i < MTNET_MAX_CLIENTS; i++) {
		unsigned int idle_min = READ_ONCE(idle_poweroff) ? READ_ONCE(idle_timeout) : 0;
		u8 addr[ETH_ALEN];
		bool expired, stalled = false;

		spin_lock_bh(&mtnet.lock);
		expired = mtnet.clients[i] &&
			  time_after(jiffies, mtnet.clients[i]->last_rx +
					      msecs_to_jiffies(MTNET_CLIENT_TIMEOUT_MS));
		if (mtnet.clients[i] && !expired) {
			struct mtnet_client *c = mtnet.clients[i];
			struct gip_client *gc = c->adapter->clients[0];
			bool ready = gc && device_is_registered(&gc->dev);

			/* The setup didn't get anywhere, so start the client over */
			stalled = time_after(jiffies, c->added +
						      msecs_to_jiffies(MTNET_SETUP_TIMEOUT_MS)) && !ready;
			if (stalled)
				ether_addr_copy(addr, c->address);
			/*
			 * Idle timeout: once, until there's input again. While it's off,
			 * keep the idle time at zero, so turning it back on doesn't power
			 * off a controller that has been sitting idle meanwhile.
			 */
			if (!idle_min)
				c->last_input = jiffies;
			else if (ready && !c->idle_off &&
			    time_after(jiffies, c->last_input + (unsigned long)idle_min * 60 * HZ)) {
				c->idle_off = true;
				netdev_info(mtnet.ndev,
					    "turning off %pM after %u minutes without input\n",
					    c->address, idle_min);
				/* Under the lock: receiving can remove the GIP client */
				gip_power_off_adapter(c->adapter);
			}
		}
		spin_unlock_bh(&mtnet.lock);
		if (expired)
			mtnet_remove_client(i);
		if (stalled) {
			netdev_dbg(mtnet.ndev, "%pM stalled during setup, asking it to reconnect\n", addr);
			mtnet_remove_client(i);
			mtnet_send_disassoc(addr);
		}
	}
	queue_delayed_work(mtnet.wq, &mtnet.timeout_work, HZ);
}

static const struct usb_device_id mtnet_id_table[] = {
	{ USB_DEVICE(0x045e, 0x02e6) }, /* old dongle */
	{ USB_DEVICE(0x045e, 0x02fe) }, /* new dongle */
	{ USB_DEVICE(0x045e, 0x02f9) }, /* built-in dongle (ASUS, Lenovo) */
	{ USB_DEVICE(0x045e, 0x091e) }, /* built-in dongle (Surface Book 2) */
	{ },
};
/*
 * Loads this module alongside mt76x2u. It doesn't bind to the device itself. Not
 * needed when xone_dongle is the default; the setup script loads it otherwise.
 */
#ifdef XONE_MTNET_DEFAULT
MODULE_DEVICE_TABLE(usb, mtnet_id_table);
#endif

static bool mtnet_is_dongle(struct device *dev)
{
	return dev && dev->driver && !strcmp(dev->driver->name, "mt76x2u") &&
	       usb_match_id(to_usb_interface(dev), mtnet_id_table);
}

/*
 * Wake on wireless.
 *
 * While the host sleeps the dongle keeps its radio listening - its own beacon
 * timer keeps it visible to controllers, and the firmware's wake-on-traffic
 * feature raises USB remote wakeup when a controller powers on. This works from
 * s2idle and from S3, as long as the board keeps the USB port powered and lets
 * USB devices wake it. A controller started minutes into sleep still wakes the
 * host because of the "always trigger" feature (feature 7).
 *
 * The arm must run after mac80211 has stopped the radio (drv_stop) and before
 * the USB device suspends; the disarm + ROM-semaphore release must run inside
 * mt76x2u's own resume, before mac80211 brings the radio back up. Those exact
 * points are reached by wrapping mt76x2u's .suspend/.resume - see the big
 * "TEMPORARY MECHANISM" comment below (mtnet_wrap_resume) and NOTES.md.
 *
 * The firmware command layout (CMD_WOW_FEATURE 24, CMD_WOW_CONFIG 21) matches
 * MediaTek's GPL MT7612U driver; which parameters wake a controller were found
 * by testing. No Microsoft firmware is involved.
 */
#define MTNET_MCU_CMD_WOW_FEATURE 24
#define MTNET_MCU_CMD_WOW_CONFIG 21
#define MTNET_MCU_CPU_TX_PORT 2
#define MTNET_MCU_MSG_TYPE_CMD BIT(30)
#define MTNET_VWOW_ENABLE 1
#define MTNET_VWOW_TRAFFIC 3
#define MTNET_VWOW_WAKEUP 4
#define MTNET_VWOW_ALWAYS 7
/* As xone_dongle's XONE_MT_WOW_TO_HOST. 0 routes to the firmware: the radio goes silent */
#define MTNET_VWOW_TO_HOST 1
#define MTNET_VWOW_BY_USB 1
#define MTNET_VWOW_MASK_CFG 1
#define MTNET_VWOW_INFRA_CFG 3
#define MTNET_WOW_DETECT 128
#define MTNET_REG_RX_FILTR_CFG 0x1400
/* While suspended, drop everything but frames sent to the dongle itself */
#define MTNET_RX_FILTR_SUSPEND (GENMASK(16, 0) & ~BIT(3))
#define MTNET_REG_MAC_SYS_CTRL 0x1004
#define MTNET_MAC_SYS_ENABLE_TX BIT(2)
#define MTNET_MAC_SYS_ENABLE_RX BIT(3)
#define MTNET_REG_MCU_SEMAPHORE_03 0x07bc

static bool wake = true;
module_param(wake, bool, 0644);
MODULE_PARM_DESC(wake, "Wake the host when a controller powers on during sleep");

/*
 * BSSID placed in the firmware's wake-on-wireless infrastructure config. Its
 * exact role is still being characterised, so it is left tunable; the default
 * is the value validated end to end.
 */
static char wow_ap[18] = "7e:ed:8b:ac:95:d6";
module_param_string(wow_ap, wow_ap, sizeof(wow_ap), 0644);
MODULE_PARM_DESC(wow_ap, "BSSID for the firmware's wake-on-wireless config");

/* The first bulk OUT endpoint carries firmware commands, as mt76u numbers them */
static u8 mtnet_cmd_endpoint(struct usb_interface *intf)
{
	struct usb_host_interface *alt = intf->cur_altsetting;
	int i;

	for (i = 0; i < alt->desc.bNumEndpoints; i++)
		if (usb_endpoint_is_bulk_out(&alt->endpoint[i].desc))
			return usb_endpoint_num(&alt->endpoint[i].desc);
	return 0;
}

/*
 * Firmware commands go out on the first bulk OUT endpoint behind a TXINFO word,
 * as in mt76x02u_mcu_send_msg(). Sequence 0 means the firmware sends no reply.
 *
 * mt76's MCU mutex isn't reachable from here, so firmware commands (these, and
 * the RAM reads and writes below) may only be sent from the suspend and resume
 * wraps. The wiphy is a child of the USB interface: it suspends before it and
 * resumes after it, so mac80211 has stopped mt76x2u and its work is cancelled.
 * mt76x2u's own commands during resume are sent from the callback we wrap, in
 * the same thread, and it only reads the response endpoint while sending one.
 */
static int mtnet_mcu_send(u8 cmd, const void *data, unsigned int len)
{
	unsigned int plen = round_up(len, 4);
	u8 *buf = kzalloc(4 + plen + 4, GFP_KERNEL);
	int ret, actual;

	if (!buf)
		return -ENOMEM;
	put_unaligned_le32(plen | FIELD_PREP(GENMASK(29, 27), MTNET_MCU_CPU_TX_PORT) |
			   FIELD_PREP(GENMASK(26, 20), cmd) | MTNET_MCU_MSG_TYPE_CMD, buf);
	memcpy(buf + 4, data, len);
	ret = usb_bulk_msg(mtnet.udev, usb_sndbulkpipe(mtnet.udev, mtnet.cmd_ep), buf,
			   4 + plen + 4, &actual, MTNET_VEND_TIMEOUT_MS);
	kfree(buf);
	return ret;
}

static int mtnet_vwow_param(u32 param, u32 value)
{
	__le32 d[2] = { cpu_to_le32(param), cpu_to_le32(value) };

	return mtnet_mcu_send(MTNET_MCU_CMD_WOW_FEATURE, d, sizeof(d));
}

/*
 * The wake-on-wireless sequence derived from MediaTek's GPL MT7612U driver
 * (RT28xxAndesWOWEnable, CMD_WOW_FEATURE {u32 param, u32 value} and
 * CMD_WOW_CONFIG {u32 type, ...}). TO_HOST is the working traffic routing on
 * this firmware; 0 (to the firmware) silences the radio. Feature 7 ("always trigger")
 * keeps it listening through an idle period.
 */
static int mtnet_vwow_arm(void)
{
	__le32 mask[4] = { cpu_to_le32(MTNET_VWOW_MASK_CFG), cpu_to_le32(1),
			   cpu_to_le32(MTNET_WOW_DETECT), 0 };
	u8 infra[20] = {};
	u8 ap[ETH_ALEN];
	int err;

	if (!mac_pton(wow_ap, ap))
		return -EINVAL;
	put_unaligned_le32(MTNET_VWOW_INFRA_CFG, infra);
	ether_addr_copy(infra + 4, mtnet.ndev->dev_addr);
	ether_addr_copy(infra + 10, ap);
	put_unaligned_le32(1, infra + 16);

	/* Start from wake off, in case an earlier cycle left it half armed */
	err = mtnet_vwow_param(MTNET_VWOW_ENABLE, 0);
	if (!err)
		err = mtnet_vwow_param(MTNET_VWOW_TRAFFIC, MTNET_VWOW_TO_HOST);
	usleep_range(1000, 2000);
	if (!err)
		err = mtnet_vwow_param(MTNET_VWOW_ENABLE, 1);
	usleep_range(1000, 2000);
	if (!err)
		err = mtnet_mcu_send(MTNET_MCU_CMD_WOW_CONFIG, mask, sizeof(mask));
	usleep_range(1000, 2000);
	if (!err)
		err = mtnet_mcu_send(MTNET_MCU_CMD_WOW_CONFIG, infra, sizeof(infra));
	usleep_range(1000, 2000);
	if (!err)
		err = mtnet_vwow_param(MTNET_VWOW_WAKEUP, MTNET_VWOW_BY_USB);
	usleep_range(1000, 2000);
	if (!err)
		err = mtnet_vwow_param(MTNET_VWOW_ALWAYS, 1);
	usleep_range(1000, 2000);
	if (!err)
		err = mtnet_vwow_param(MTNET_VWOW_TRAFFIC, MTNET_VWOW_TO_HOST);
	return err;
}

/*
 * Enable remote wakeup on the dongle and on any external hubs between it and
 * the root hub (walking usb_device->parent): a suspended hub only passes a
 * downstream device's wake upstream when its own remote wakeup is enabled, so
 * without this a dongle plugged into a hub could never wake the system.
 *
 * The root hub is left alone. Its wakeup flag arms wake on connect, disconnect
 * and over-current for every port on the bus, which the dongle's own wake
 * doesn't need (on a root port it reaches the host through the controller's
 * PME), and turning it on lets other devices wake the system - a laptop webcam
 * that drops off its port as the system suspends woke it at once. The xHCI
 * controller and the PCI bridges above it are left to the platform too.
 */
static void mtnet_reassert_wakeup(void)
{
	struct usb_device *u;

	for (u = mtnet.udev; u && u->parent; u = u->parent)
		if (device_can_wakeup(&u->dev))
			device_set_wakeup_enable(&u->dev, true);
}

/*
 * FIRMWARE-SPECIFIC, REVERSE-ENGINEERED - NOT FOR CLEAN UPSTREAM SUBMISSION.
 *
 * The wake "detect" we use (bit 7) is a fixed ~10 s firmware timer: left to
 * itself it posts a wake roughly every 10 s and the host wakes spuriously. This
 * installs a small nds32 stub in the mt7662u firmware's ILM gap (0x8fbc0) and
 * repoints the firmware's wake-poster pointer (0x1002e0) at it. The stub posts
 * the wake only when receive-buffer slot 1 (0x115624) holds a real frame, so
 * the periodic timer no longer wakes the host on its own - only a controller's
 * frame does. The words and addresses below are specific to this MediaTek
 * firmware build (found by analysing it); they are the main thing "Option B"
 * must replace with something maintainable before this could go upstream. On
 * resume mt76x2u reloads the firmware, which wipes the stub, so there is no undo.
 */
#define MTNET_MCU_CMD_RANDOM_WRITE 12
struct mtnet_ram_word { u32 addr; u32 val; };
static const struct mtnet_ram_word mtnet_gate[] = {
	{ 0x8fbc0, 0x1401f046 }, { 0x8fbc4, 0x948ff758 }, { 0x8fbc8, 0x00805704 },
	{ 0x8fbcc, 0x01805250 }, { 0x8fbd0, 0x00805714 }, { 0x8fbd4, 0x1501f046 },
	{ 0x8fbd8, 0x2486f758 }, { 0x8fbdc, 0x00805704 }, { 0x8fbe0, 0x0800524e },
	{ 0x8fbe4, 0x0800f046 }, { 0x8fbe8, 0x1889f758 }, { 0x8fbec, 0x003c004a },
	{ 0x8fbf0, 0x00000044 }, { 0x8fbf4, 0x2078004a }, { 0x1002e0, 0x0008fbc0 },
	{ 0x114f94, 0x00000000 },
};

/* Original value of the firmware's wake-poster pointer at 0x1002e0 (ROM poster
 * 0x00008918); the gate repoints it to our stub, and resume must put it back
 * before mt76x2u reloads the firmware, or the MCU jumps into a half-wiped stub
 * during the reload and the dongle drops off the bus. */
#define MTNET_WAKE_POSTER_ADDR 0x1002e0
#define MTNET_WAKE_POSTER_ROM  0x00008918

static int mtnet_mcu_ram_write(const struct mtnet_ram_word *w, int n)
{
	static u8 seq;
	u8 *buf = kzalloc(64, GFP_KERNEL);
	int i, actual, err = 0;

	if (!buf)
		return -ENOMEM;
	for (i = 0; i < n && !err; i++) {
		seq = seq % 15 + 1;
		memset(buf, 0, 16);
		put_unaligned_le32(8 | FIELD_PREP(GENMASK(19, 16), seq) |
				   FIELD_PREP(GENMASK(29, 27), MTNET_MCU_CPU_TX_PORT) |
				   FIELD_PREP(GENMASK(26, 20), MTNET_MCU_CMD_RANDOM_WRITE) |
				   MTNET_MCU_MSG_TYPE_CMD, buf);
		put_unaligned_le32(w[i].addr, buf + 4);
		put_unaligned_le32(w[i].val, buf + 8);
		err = usb_bulk_msg(mtnet.udev, usb_sndbulkpipe(mtnet.udev, mtnet.cmd_ep),
				   buf, 16, &actual, MTNET_VEND_TIMEOUT_MS);
		if (!err)
			err = usb_bulk_msg(mtnet.udev, usb_rcvbulkpipe(mtnet.udev, 0x85),
					   buf, 64, &actual, 300);
	}
	kfree(buf);
	return err;
}

static int mtnet_install_gate(void)
{
	/* Also when it fails, as some of it may have been written */
	mtnet.gate_installed = true;
	return mtnet_mcu_ram_write(mtnet_gate, ARRAY_SIZE(mtnet_gate));
}

/*
 * Put the wake-poster pointer back to the ROM poster before mt76x2u reloads.
 * Resume carries on if this fails: when the dongle lost power there's no
 * firmware left to answer (or to jump into the stub), and mt76x2u has to load
 * it again. The re-probe after resume reloads it too, so stopping mt76x2u's
 * resume wouldn't avoid the reload.
 */
static void mtnet_restore_gate(void)
{
	static const struct mtnet_ram_word r[] = {
		{ MTNET_WAKE_POSTER_ADDR, MTNET_WAKE_POSTER_ROM },
	};

	int err;

	if (!mtnet.gate_installed)
		return;
	err = mtnet_mcu_ram_write(r, ARRAY_SIZE(r));
	if (err)
		err = mtnet_mcu_ram_write(r, ARRAY_SIZE(r));
	if (err)
		netdev_warn(mtnet.ndev, "couldn't restore the firmware's wake handler: %d\n", err);
	else
		mtnet.gate_installed = false;
}

/*
 * Debug (wake_debug): read one MCU RAM word with CMD_RANDOM_READ (10).
 * The reply carries {addr, value} after the first word.
 */
#define MTNET_MCU_CMD_RANDOM_READ 10
static u32 mtnet_peek(u32 addr)
{
	static u8 seq;
	u8 *buf = kzalloc(2048, GFP_KERNEL);
	u32 val = 0xffffffff;
	int actual;

	if (!buf)
		return val;
	seq = seq % 15 + 1;
	put_unaligned_le32(8 | FIELD_PREP(GENMASK(19, 16), seq) |
			   FIELD_PREP(GENMASK(29, 27), MTNET_MCU_CPU_TX_PORT) |
			   FIELD_PREP(GENMASK(26, 20), MTNET_MCU_CMD_RANDOM_READ) |
			   MTNET_MCU_MSG_TYPE_CMD, buf);
	put_unaligned_le32(addr, buf + 4);
	if (!usb_bulk_msg(mtnet.udev, usb_sndbulkpipe(mtnet.udev, mtnet.cmd_ep), buf, 16,
			  &actual, MTNET_VEND_TIMEOUT_MS) &&
	    !usb_bulk_msg(mtnet.udev, usb_rcvbulkpipe(mtnet.udev, 0x85), buf, 2048,
			  &actual, 300) &&
	    actual >= 12 && get_unaligned_le32(buf + 4) == addr)
		val = get_unaligned_le32(buf + 8);
	kfree(buf);
	return val;
}

/* RX buffer ring: 6 slots from 0x114fb8, stride 0x640; first data word at +0x2c */
#define MTNET_RX_RING_BASE 0x114fb8
#define MTNET_RX_RING_STRIDE 0x640
#define MTNET_RX_RING_SLOTS 6
#define MTNET_RX_SLOT_DATA 0x2c
#define MTNET_GATE_TICKS 0x114f94

static bool wake_debug;
module_param(wake_debug, bool, 0644);
MODULE_PARM_DESC(wake_debug, "Log the wake gate's tick count and receive slots when arming and on resume");

/* Read before mt76x2u reloads the firmware, which wipes these */
static void mtnet_log_gate_state(void)
{
	u32 s[MTNET_RX_RING_SLOTS];
	int i;

	if (!READ_ONCE(wake_debug))
		return;

	for (i = 0; i < MTNET_RX_RING_SLOTS; i++)
		s[i] = mtnet_peek(MTNET_RX_RING_BASE + i * MTNET_RX_RING_STRIDE + MTNET_RX_SLOT_DATA);
	pr_info("xone_mtnet: wake: gate ticks %#x, rx slots %08x %08x %08x %08x %08x %08x\n",
		mtnet_peek(MTNET_GATE_TICKS), s[0], s[1], s[2], s[3], s[4], s[5]);
}

static void mtnet_wow_disarm(void);

/* Runs after mac80211 has stopped the radio; turns the parts we need back on */
static int mtnet_wow_arm(void)
{
	int err;

	/*
	 * Install the spurious-wake filter stub before arming (see above).
	 * Without it the firmware's timer wakes the host every ~10 s, so don't
	 * arm if it can't be installed, and put the ROM poster back in case
	 * some of it was written.
	 */
	err = mtnet_install_gate();
	if (err) {
		mtnet_restore_gate();
		netdev_warn(mtnet.ndev, "wake on wireless not armed: gate install failed: %d\n", err);
		return err;
	}
	mtnet_log_gate_state();
	/* MAC transmit and receive on (drv_stop turned them off) */
	err = mtnet_reg_rmw(MTNET_REG_MAC_SYS_CTRL, 0,
			    MTNET_MAC_SYS_ENABLE_TX | MTNET_MAC_SYS_ENABLE_RX);
	/* Beacon, so controllers keep seeing the dongle while the host sleeps */
	if (!err)
		err = mtnet_start_beacon();
	/* Receive only frames addressed to the dongle while suspended */
	mtnet.saved_rx_filter = 0;
	if (!err)
		err = mtnet_reg_read(MTNET_REG_RX_FILTR_CFG, &mtnet.saved_rx_filter);
	if (!err)
		err = mtnet_reg_write(MTNET_REG_RX_FILTR_CFG, MTNET_RX_FILTR_SUSPEND);
	/* Arm the firmware's wake-on-traffic, with the always-trigger */
	if (!err)
		err = mtnet_vwow_arm();
	if (err) {
		/*
		 * Suspend unarmed rather than half configured: wake off,
		 * beacons, receive filter and MAC back as drv_stop left them,
		 * and the ROM poster back in place of the stub
		 */
		mtnet_wow_disarm();
		mtnet_reg_rmw(MTNET_REG_MAC_SYS_CTRL,
			      MTNET_MAC_SYS_ENABLE_TX | MTNET_MAC_SYS_ENABLE_RX, 0);
		mtnet_restore_gate();
		netdev_warn(mtnet.ndev, "wake on wireless not armed: %d\n", err);
		return err;
	}
	mtnet.wow_armed = true;
	netdev_info(mtnet.ndev, "wake on wireless armed\n");
	return 0;
}

/*
 * Resume disarm: put traffic routing back to the host (to-firmware silences
 * this build's radio), restore the receive filter, and stop the beacons.
 * Runs inside mt76x2u's resume wrap, before mac80211 reconfigures, so its
 * state machine sees a stopped radio (no drv_stop warning / disconnect).
 */
static void mtnet_wow_disarm(void)
{
	mtnet_vwow_param(MTNET_VWOW_ENABLE, 0);
	mtnet_vwow_param(MTNET_VWOW_TRAFFIC, MTNET_VWOW_TO_HOST);
	if (mtnet.saved_rx_filter)
		mtnet_reg_write(MTNET_REG_RX_FILTR_CFG, mtnet.saved_rx_filter);
	mtnet_stop_beacon();
}

static void mtnet_wow_finish(void)
{
	if (!mtnet.wow_armed)
		return;
	mtnet.wow_armed = false;
	mtnet_wow_disarm();
	netdev_info(mtnet.ndev, "wake on wireless disarmed\n");
}

/*
 * This dongle takes mt76x2u's rom_protect path, where
 * mt76x2u_mcu_load_rom_patch() leaves MT_MCU_SEMAPHORE_03 held on its
 * "already applied" return, so a later firmware reload fails with -110.
 * Writing 1 releases it, as mt76x2u does after a successful load.
 */
static void mtnet_release_rom_semaphore(void)
{
	mtnet_reg_write(MTNET_REG_MCU_SEMAPHORE_03, 1);
}

/*
 * The same before every sleep for a dongle that the transport doesn't run on, because
 * it couldn't be set up or is a second one. Otherwise mt76x2u fails to resume it the
 * second time, and crashes the kernel the third time.
 */
static int mtnet_release_other_semaphore(struct usb_device *udev, void *data)
{
	const __le32 val = cpu_to_le32(1);
	const struct usb_device_id *id;
	struct usb_interface *intf;

	for (id = mtnet_id_table; id->idVendor; id++)
		if (le16_to_cpu(udev->descriptor.idVendor) == id->idVendor &&
		    le16_to_cpu(udev->descriptor.idProduct) == id->idProduct)
			break;
	if (!id->idVendor)
		return 0;
	usb_lock_device(udev);
	intf = usb_ifnum_to_if(udev, 0);
	if (intf && intf != READ_ONCE(mtnet.intf) && mtnet_is_dongle(&intf->dev))
		usb_control_msg_send(udev, 0, MTNET_VEND_MULTI_WRITE,
				     USB_DIR_OUT | USB_TYPE_VENDOR, 0,
				     MTNET_REG_MCU_SEMAPHORE_03, &val, sizeof(val),
				     MTNET_VEND_TIMEOUT_MS, GFP_KERNEL);
	usb_unlock_device(udev);
	return 0;
}

/*
 * ==========================================================================
 * TEMPORARY MECHANISM - NOT FOR UPSTREAM SUBMISSION (tracked as "Option B").
 * --------------------------------------------------------------------------
 * The arm must run after mac80211/mt76x2u stop the radio, and the disarm +
 * ROM-semaphore release must run INSIDE mt76x2u's own resume - USB I/O is only
 * safe there (doing it from a separate PM device's callback deadlocks the
 * resume). The only way to reach those exact points from this out-of-tree
 * module is to wrap mt76x2u's own usb_driver .suspend/.resume pointers at
 * runtime. That is a shim, not acceptable upstream. The clean replacement is a
 * small device-gated hook exported by mt76x2u that xone registers for; it is
 * planned alongside the old-dongle (045e:02e6) work. Until then this shim is
 * how Nobara's out-of-tree xone gets controller-wake working. See NOTES.md.
 * ==========================================================================
 */
static int (*mtnet_orig_suspend)(struct usb_interface *intf, pm_message_t message);
static int (*mtnet_orig_resume)(struct usb_interface *intf);
static int (*mtnet_orig_reset_resume)(struct usb_interface *intf);

/*
 * The transport's own periodic USB activity - the button/LED poll (vendor
 * control requests) - runs on non-freezable work, so without this it keeps
 * talking to the dongle while the system suspends. Stop all of it before the
 * device suspends; the re-probe after resume starts the transport again from
 * scratch.
 */
static void mtnet_quiesce(void)
{
	cancel_delayed_work_sync(&mtnet.button_work);
	cancel_delayed_work_sync(&mtnet.timeout_work);
	/* Events that came in before the radio stopped. Nothing is received from then on */
	flush_workqueue(mtnet.wq);
}

/*
 * After a system resume the radio does not receive again until mt76x2u is
 * re-probed (seen on every resume; bouncing the interface is not enough), which
 * mtnet_reprobe() does. The resume's own firmware reload took mt76x2u's "ROM
 * patch already applied" path, which leaves the ROM-patch semaphore held, so
 * release it first or the re-probe fails with -110.
 */
static void mtnet_reprobe_after_resume(struct usb_interface *intf)
{
	if (!READ_ONCE(mtnet.running))
		return;
	mtnet_release_rom_semaphore();
	WRITE_ONCE(mtnet.reprobing, true);
	/* Hibernation can resume it more than once */
	if (!mtnet.reprobe_intf)
		mtnet.reprobe_intf = usb_get_intf(intf);
}

/*
 * Reset the dongle: mt76x2u has no pre_reset/post_reset, so the USB core
 * unbinds and rebinds it, and the udev rule puts the new interface back into
 * monitor mode. This only runs once the whole system is awake: mac80211 resumes
 * after the dongle, and if that goes away meanwhile, it warns that the hardware
 * became unavailable.
 *
 * usb_queue_reset_device() does the same, but the next suspend has to wait until
 * it's done. This can't run on mtnet.wq, because unbinding waits for that. For the
 * same reason, mtnet_stop() can't cancel it. It doesn't have to: if the dongle was
 * unplugged meanwhile, usb_lock_device_for_reset() fails, and the interface is valid
 * until usb_put_intf().
 */
static void mtnet_reprobe(struct work_struct *work)
{
	struct usb_interface *intf = mtnet.reprobe_intf;
	struct usb_device *udev;

	if (!intf)
		return;
	mtnet.reprobe_intf = NULL;
	udev = interface_to_usbdev(intf);
	dev_info(&intf->dev, "resumed, re-probing the dongle\n");
	if (!usb_lock_device_for_reset(udev, intf)) {
		usb_reset_device(udev);
		usb_unlock_device(udev);
	}
	usb_put_intf(intf);
}

/*
 * A suspend that starts while that re-probe is still resetting the dongle and
 * probing mt76x2u hangs the system on the next resume (seen on Intel and
 * Snapdragon hosts, e.g. when systemd retries a failed suspend at once). Wait
 * until that's over, however long it takes, and then a while for the transport
 * to come back. This runs before anything is frozen, so udev can still put the
 * new interface into monitor mode.
 */
static void mtnet_wait_for_reprobe(void)
{
	unsigned long deadline;

	flush_work(&mtnet.reprobe_work);
	deadline = jiffies + msecs_to_jiffies(MTNET_REPROBE_WAIT_MS);
	while (READ_ONCE(mtnet.reprobing) && time_before(jiffies, deadline))
		msleep(50);
	if (READ_ONCE(mtnet.reprobing)) {
		pr_info("xone_mtnet: the dongle didn't come back after the last resume\n");
		WRITE_ONCE(mtnet.reprobing, false);
	}
}

/* Under the lock, as the receive path can remove an adapter's GIP client */
static void mtnet_power_off_clients(struct work_struct *work)
{
	int i;

	spin_lock_bh(&mtnet.lock);
	for (i = 0; i < MTNET_MAX_CLIENTS; i++)
		if (mtnet.clients[i])
			gip_power_off_adapter(mtnet.clients[i]->adapter);
	spin_unlock_bh(&mtnet.lock);
}

static bool mtnet_has_clients(void)
{
	bool any = false;
	int i;

	spin_lock_bh(&mtnet.lock);
	for (i = 0; i < MTNET_MAX_CLIENTS; i++)
		if (mtnet.clients[i])
			any = true;
	spin_unlock_bh(&mtnet.lock);
	return any;
}

/* True while any client was heard from within the last MTNET_PWR_OFF_QUIET_MS */
static bool mtnet_clients_awake(void)
{
	bool awake = false;
	int i;

	spin_lock_bh(&mtnet.lock);
	for (i = 0; i < MTNET_MAX_CLIENTS; i++)
		if (mtnet.clients[i] &&
		    time_before(jiffies, mtnet.clients[i]->last_rx +
					 msecs_to_jiffies(MTNET_PWR_OFF_QUIET_MS)))
			awake = true;
	spin_unlock_bh(&mtnet.lock);
	return awake;
}

/*
 * Turn the controllers off before the system sleeps, as xone_dongle does in its
 * .suspend. It has to happen here, before anything is frozen: by the time
 * mt76x2u's .suspend runs, mac80211 has stopped the radio, so nothing can be
 * sent. A controller left on keeps transmitting to the sleeping dongle, which
 * wakes the system straight back up. Power-off is resent each second until the
 * controllers go quiet (or after MTNET_PWR_OFF_TIMEOUT_MS, in case one is
 * turned on again meanwhile).
 */
static int mtnet_pm_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	unsigned long deadline, next = 0;

	if (action == PM_POST_SUSPEND || action == PM_POST_HIBERNATION ||
	    action == PM_POST_RESTORE)
		schedule_work(&mtnet.reprobe_work);
	if (action != PM_SUSPEND_PREPARE && action != PM_HIBERNATION_PREPARE)
		return NOTIFY_DONE;
	mtnet_wait_for_reprobe();
	usb_for_each_dev(NULL, mtnet_release_other_semaphore);
	if (!READ_ONCE(mtnet.running) || !mtnet_has_clients())
		return NOTIFY_DONE;

	/* Every connected client, also one that's been quiet for a while */
	WRITE_ONCE(pairing, false);
	deadline = jiffies + msecs_to_jiffies(MTNET_PWR_OFF_TIMEOUT_MS);
	do {
		if (time_after_eq(jiffies, next)) {
			queue_work(mtnet.wq, &mtnet.poweroff_work);
			flush_work(&mtnet.poweroff_work);
			next = jiffies + HZ;
		}
		msleep(50);
	} while (READ_ONCE(mtnet.running) && mtnet_clients_awake() &&
		 time_before(jiffies, deadline));
	if (mtnet_clients_awake())
		pr_info("xone_mtnet: a controller is still on as the system sleeps\n");
	else
		pr_info("xone_mtnet: controllers turned off for system sleep\n");
	return NOTIFY_DONE;
}

static struct notifier_block mtnet_pm_nb = { .notifier_call = mtnet_pm_notify };

static int mtnet_suspend_wrap(struct usb_interface *intf, pm_message_t message)
{
	bool quiesced = false;
	int ret;

	if (intf == READ_ONCE(mtnet.intf) && READ_ONCE(mtnet.running)) {
		mtnet_quiesce();
		quiesced = true;
		/*
		 * mt76x2u's .suspend runs after mac80211's drv_stop: arm here. Not when
		 * hibernation turns the system off after saving it, as the dongle has
		 * been resumed in between, and doesn't receive until it's re-probed. And
		 * not where the beacons that it needs aren't allowed.
		 */
		if (READ_ONCE(wake) && !READ_ONCE(mtnet.reprobing) && !mtnet.tx_blocked) {
			mtnet_reassert_wakeup();
			mtnet_wow_arm();
		}
	}
	ret = mtnet_orig_suspend ? mtnet_orig_suspend(intf, message) : 0;
	/*
	 * Suspend was vetoed: nothing will call resume for this interface, so
	 * undo the arm and re-probe as a resume would, which starts the
	 * transport again
	 */
	if (ret && quiesced) {
		mtnet_restore_gate();
		mtnet_wow_finish();
		mtnet_reprobe_after_resume(intf);
	}
	return ret;
}

static int mtnet_resume_wrap(struct usb_interface *intf)
{
	int ret;

	if (intf != READ_ONCE(mtnet.intf))
		return mtnet_orig_resume ? mtnet_orig_resume(intf) : 0;
	mtnet_release_rom_semaphore();
	if (mtnet.wow_armed)
		mtnet_log_gate_state();
	mtnet_restore_gate();
	ret = mtnet_orig_resume ? mtnet_orig_resume(intf) : 0;
	mtnet_wow_finish();
	mtnet_reprobe_after_resume(intf);
	return ret;
}

static int mtnet_reset_resume_wrap(struct usb_interface *intf)
{
	int ret;

	if (intf != READ_ONCE(mtnet.intf))
		return mtnet_orig_reset_resume ? mtnet_orig_reset_resume(intf) : 0;
	mtnet_release_rom_semaphore();
	if (mtnet.wow_armed)
		mtnet_log_gate_state();
	mtnet_restore_gate();
	ret = mtnet_orig_reset_resume ? mtnet_orig_reset_resume(intf) : 0;
	mtnet_wow_finish();
	mtnet_reprobe_after_resume(intf);
	return ret;
}

/*
 * Unloading this module can't race with a wrapped callback. mt76x2u doesn't
 * support autosuspend, so they only run during system sleep, after userspace is
 * frozen and before it's thawed. The freezer waits for a delete_module() that
 * has already started to finish first.
 */
static void mtnet_wrap_resume(struct usb_interface *intf)
{
	struct usb_driver *drv;

	if (!intf->dev.driver)
		return;
	drv = to_usb_driver(intf->dev.driver);
	if (drv->resume == mtnet_resume_wrap)
		return;
	mtnet_orig_suspend = drv->suspend;
	mtnet_orig_resume = drv->resume;
	mtnet_orig_reset_resume = drv->reset_resume;
	if (mtnet_orig_suspend)
		drv->suspend = mtnet_suspend_wrap;
	if (mtnet_orig_resume)
		drv->resume = mtnet_resume_wrap;
	if (mtnet_orig_reset_resume)
		drv->reset_resume = mtnet_reset_resume_wrap;
}

static void mtnet_unwrap_resume(struct usb_interface *intf)
{
	struct usb_driver *drv;

	if (!intf->dev.driver)
		return;
	drv = to_usb_driver(intf->dev.driver);
	if (drv->resume != mtnet_resume_wrap)
		return;
	drv->suspend = mtnet_orig_suspend;
	drv->resume = mtnet_orig_resume;
	drv->reset_resume = mtnet_orig_reset_resume;
}

/*
 * What Microsoft's dongles need on the channel in use (see MTNET_REG_PIN_FUNCTION_0). The
 * built-in one of the Surface Book 2 (091e) only has the amplifier for channels 36 to 48. On
 * 149 to 165 it uses its second chain. The others use the first one everywhere, and don't
 * receive on the second one on 2.4 GHz.
 */
static void mtnet_init_radio(void)
{
	bool surface = le16_to_cpu(mtnet.udev->descriptor.idProduct) == 0x091e;
	u32 val;

	mtnet.second_chain = false;
	mtnet.amplifier_touched = false;
	mtnet.amplifier_on = false;
	mtnet.amplifier_pin = 0;
	mtnet.tx_alc = 0;
	if (mtnet_reg_read(MTNET_REG_ASIC_VERSION, &val) || val >> 16 != MTNET_ASIC_MICROSOFT)
		return;

	mtnet.tx_chains = 1;
	if (active_channel <= 14) {
		mtnet.tx_alc = MTNET_TX_ALC_2GHZ;
		if (!surface) {
			mtnet.amplifier_pin = MTNET_PIN_2GHZ;
			mtnet.rx_chains = 1;
		}
	} else if (active_channel < 149) {
		mtnet.tx_alc = MTNET_TX_ALC_5GHZ;
		mtnet.amplifier_pin = MTNET_PIN_5GHZ_LOW;
		if (surface)
			mtnet.rx_chains = 1;
	} else {
		mtnet.tx_alc = MTNET_TX_ALC_5GHZ;
		mtnet.second_chain = surface;
		if (!surface)
			mtnet.amplifier_pin = MTNET_PIN_5GHZ_HIGH;
	}
}

static void mtnet_start(struct net_device *dev)
{
	if (READ_ONCE(mtnet.running))
		return;
	dev_hold(dev);
	mtnet.ndev = dev;
	mtnet.udev = usb_get_dev(interface_to_usbdev(to_usb_interface(dev->dev.parent)));
	mtnet.cmd_ep = mtnet_cmd_endpoint(to_usb_interface(dev->dev.parent));
	mtnet.led = MTNET_LED_UNSET;
	mtnet.button_down = false;
	mtnet.beacon_on = false;
	mtnet.beacon_err = 0;
	mtnet.wow_armed = false;
	mtnet.gate_installed = false;
	mtnet.tx_blocked = false;
	mtnet.sent_ns = 0;
	mtnet.acks_seen = false;
	mtnet.ptype.dev = dev;
	/*
	 * If mt76x2u's probe took the "already applied" path, the semaphore is
	 * still held. A reboot keeps the dongle powered and doesn't stop the
	 * transport, so the next boot's probe couldn't get it and failed with
	 * -110 until the dongle was replugged.
	 */
	mtnet_release_rom_semaphore();
	mtnet_read_chains();
	active_channel = mtnet_pick_channel();
	mtnet_init_radio();
	WRITE_ONCE(mtnet.intf, to_usb_interface(dev->dev.parent));
	WRITE_ONCE(mtnet.running, true);
	WRITE_ONCE(mtnet.reprobing, false);
	mtnet_wrap_resume(to_usb_interface(dev->dev.parent));
	dev_add_pack(&mtnet.ptype);
	mtnet_check_channel();
	mtnet_update_beacon();
	queue_delayed_work(mtnet.wq, &mtnet.timeout_work, HZ);
	queue_delayed_work(mtnet.wq, &mtnet.button_work, 0);
	netdev_info(dev, "Xbox wireless transport on channel %d\n", active_channel);
}

/*
 * Before the interface goes down, while frames and acknowledgments still get through. Not
 * after a resume: the dongle doesn't receive anything until it's re-probed, and the
 * controllers were turned off before.
 */
static void mtnet_disconnect_clients(void)
{
	u8 addrs[MTNET_MAX_CLIENTS][ETH_ALEN];
	int i, count = 0;

	if (READ_ONCE(mtnet.reprobing))
		return;
	/* Event work queued on mtnet.wq can free clients meanwhile */
	spin_lock_bh(&mtnet.lock);
	for (i = 0; i < MTNET_MAX_CLIENTS; i++)
		if (mtnet.clients[i])
			ether_addr_copy(addrs[count++], mtnet.clients[i]->address);
	spin_unlock_bh(&mtnet.lock);
	for (i = 0; i < count; i++)
		mtnet_send_disassoc(addrs[i]);
}

static void mtnet_stop(void)
{
	int i;

	if (!READ_ONCE(mtnet.running))
		return;
	WRITE_ONCE(mtnet.running, false);
	dev_remove_pack(&mtnet.ptype);
	cancel_delayed_work_sync(&mtnet.timeout_work);
	cancel_delayed_work_sync(&mtnet.button_work);
	flush_workqueue(mtnet.wq);
	for (i = 0; i < MTNET_MAX_CLIENTS; i++)
		mtnet_remove_client(i);
	mtnet_stop_beacon();
	mtnet_stop_amplifier();
	mtnet_set_led(MTNET_LED_OFF);
	mtnet_unwrap_resume(to_usb_interface(mtnet.ndev->dev.parent));
	WRITE_ONCE(mtnet.intf, NULL);
	usb_put_dev(mtnet.udev);
	mtnet.udev = NULL;
	dev_put(mtnet.ndev);
	mtnet.ndev = NULL;
}

static int mtnet_notifier(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);

	if (event == NETDEV_UP && dev->type == ARPHRD_IEEE80211_RADIOTAP &&
	    mtnet_is_dongle(dev->dev.parent))
		mtnet_start(dev);
	else if (event == NETDEV_GOING_DOWN && dev == mtnet.ndev)
		mtnet_disconnect_clients();
	else if (event == NETDEV_DOWN && dev == mtnet.ndev)
		mtnet_stop();
	return NOTIFY_DONE;
}

static struct notifier_block mtnet_nb = { .notifier_call = mtnet_notifier };

static int __init mtnet_init(void)
{
	int err;

	mtnet.regbuf = kmalloc(sizeof(*mtnet.regbuf), GFP_KERNEL);
	if (!mtnet.regbuf)
		return -ENOMEM;
	mtnet.wq = alloc_ordered_workqueue("xone_mtnet", 0);
	if (!mtnet.wq) {
		kfree(mtnet.regbuf);
		return -ENOMEM;
	}
	spin_lock_init(&mtnet.lock);
	INIT_DELAYED_WORK(&mtnet.timeout_work, mtnet_timeout);
	INIT_DELAYED_WORK(&mtnet.button_work, mtnet_button);
	INIT_WORK(&mtnet.poweroff_work, mtnet_power_off_clients);
	INIT_WORK(&mtnet.reprobe_work, mtnet_reprobe);
	mtnet.ptype.type = htons(ETH_P_ALL);
	mtnet.ptype.func = mtnet_rx;
	mtnet.ptype.ignore_outgoing = true;
	register_pm_notifier(&mtnet_pm_nb);
	/* Also reports interfaces that are already up */
	err = register_netdevice_notifier(&mtnet_nb);
	if (err) {
		unregister_pm_notifier(&mtnet_pm_nb);
		destroy_workqueue(mtnet.wq);
		kfree(mtnet.regbuf);
	}
	return err;
}

static void __exit mtnet_exit(void)
{
	unregister_pm_notifier(&mtnet_pm_nb);
	/* If this is right after a resume, it may not even have been queued yet */
	schedule_work(&mtnet.reprobe_work);
	flush_work(&mtnet.reprobe_work);
	/* Reports every interface as going down, which stops the transport */
	unregister_netdevice_notifier(&mtnet_nb);
	destroy_workqueue(mtnet.wq);
	kfree(mtnet.regbuf);
}

module_init(mtnet_init);
module_exit(mtnet_exit);

MODULE_DESCRIPTION("xone transport for the Xbox wireless dongle on mt76x2u");
MODULE_VERSION("#VERSION#");
MODULE_LICENSE("GPL");
