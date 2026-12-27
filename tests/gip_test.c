// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Tests for the GIP protocol code, without any hardware: a virtual adapter
 * records the packets that are sent, and the tests play the device.
 *
 * Loading this module runs all tests, and fails if one of them did. The
 * details are in the kernel log. See the README for how to run it.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/prandom.h>
#include <linux/slab.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#include <linux/unaligned.h>
#else
#include <asm/unaligned.h>
#endif

#include "../bus/bus.h"

#define CMD_ACKNOWLEDGE 0x01
#define CMD_ANNOUNCE 0x02
#define CMD_STATUS 0x03
#define CMD_IDENTIFY 0x04
#define CMD_RUMBLE 0x09
#define CMD_INPUT 0x20

#define OPT_ACKNOWLEDGE BIT(4)
#define OPT_INTERNAL BIT(5)
#define OPT_CHUNK_START BIT(6)
#define OPT_CHUNK BIT(7)

#define CHUNK_LEN 58
#define ACK_LEN 9
#define ANNOUNCE_LEN 28

/* longer than the time after which the driver repeats something */
#define REPEAT_MS 150
/* for things that have to happen, but can take longer on a busy machine */
#define WAIT_MS 5000
/*
 * If a test is interrupted for longer than this, the driver may have repeated
 * something that the test didn't expect yet.
 */
#define LATE_MS 50
#define MAX_TRIES 5
#define ACK_REPEATS 5

#define PKT_LEN 64
#define MAX_PKTS 64
#define MAX_DATA 512

struct test_pkt {
	u8 command;
	u8 options;
	u8 sequence;
	u32 offset;
	u32 length;
	u8 data[PKT_LEN];
};

struct test {
	struct gip_adapter *adap;
	struct gip_client *client;

	/* packets sent by the driver, protected by the adapter's send_lock */
	u8 buf[PKT_LEN];
	struct test_pkt pkts[MAX_PKTS];
	int sent;
	/* packets that the test has already looked at */
	int seen;
	/* sequence number of the packets that the test sends */
	u8 sequence;

	/* what the driver got */
	struct completion probed;
	u8 received[MAX_DATA];
	u32 received_len;
	int received_count;

	unsigned long last_step;
	bool late;
	bool failed;
};

static struct test *test;

/* each one can log a line */
static int random_packets = 2000;
module_param(random_packets, int, 0444);
MODULE_PARM_DESC(random_packets, "Number of random packets to test");

#define check(cond) ({ \
	bool ok_ = (cond); \
	if (!ok_) { \
		pr_err("%s:%d: failed: %s\n", __func__, __LINE__, #cond); \
		test->failed = true; \
	} \
	ok_; \
})

#define check_equal(a, b) ({ \
	long a_ = (a), b_ = (b); \
	if (a_ != b_) { \
		pr_err("%s:%d: %s is %ld instead of %ld\n", \
		       __func__, __LINE__, #a, a_, b_); \
		test->failed = true; \
	} \
	a_ == b_; \
})

/* returns the length of the number, or 0 if it doesn't end in time */
static int test_get_varint(const u8 *data, int len, u32 *val)
{
	int i;

	*val = 0;
	for (i = 0; i < min(len, 4); i++) {
		*val |= (data[i] & 0x7f) << (i * 7);
		if (!(data[i] & 0x80))
			return i + 1;
	}

	return 0;
}

static int test_put_varint(u8 *data, u32 val)
{
	int i = 0;

	do {
		data[i] = val & 0x7f;
		val >>= 7;
		if (val)
			data[i] |= 0x80;
		i++;
	} while (val);

	return i;
}

static int test_get_buffer(struct gip_adapter *adap,
			   struct gip_adapter_buffer *buf)
{
	buf->data = test->buf;
	buf->length = sizeof(test->buf);

	return 0;
}

static bool test_decode(const u8 *data, int len, struct test_pkt *pkt)
{
	int pos = 3, num;

	if (len < pos)
		return false;

	pkt->command = data[0];
	pkt->options = data[1];
	pkt->sequence = data[2];
	pkt->offset = 0;

	num = test_get_varint(data + pos, len - pos, &pkt->length);
	if (!num)
		return false;

	pos += num;
	if (pkt->options & OPT_CHUNK) {
		num = test_get_varint(data + pos, len - pos, &pkt->offset);
		if (!num)
			return false;

		pos += num;
	}

	if (pkt->length != len - pos)
		return false;

	memcpy(pkt->data, data + pos, pkt->length);

	return true;
}

static int test_submit_buffer(struct gip_adapter *adap,
			      struct gip_adapter_buffer *buf)
{
	if (test->sent == MAX_PKTS)
		return 0;

	if (!check(buf->length <= PKT_LEN) ||
	    !check(test_decode(buf->data, buf->length,
			       &test->pkts[test->sent])))
		return 0;

	/* read without the lock */
	smp_store_release(&test->sent, test->sent + 1);

	return 0;
}

static struct gip_adapter_ops test_adapter_ops = {
	.get_buffer = test_get_buffer,
	.submit_buffer = test_submit_buffer,
};

static int test_input(struct gip_client *client, void *data, u32 len)
{
	test->received_count++;
	test->received_len = len;
	memcpy(test->received, data, min_t(u32, len, MAX_DATA));

	return 0;
}

static int test_probe(struct gip_client *client)
{
	complete(&test->probed);
	return 0;
}

static struct gip_driver test_driver = {
	.name = "xone-gip-test",
	.class = "Xone.Test",
	.ops.input = test_input,
	.probe = test_probe,
};

/* between two steps that have to follow each other immediately */
static void test_step(void)
{
	if (time_after(jiffies, test->last_step + msecs_to_jiffies(LATE_MS)))
		test->late = true;

	test->last_step = jiffies;
}

static void test_sleep(unsigned int msecs)
{
	msleep(msecs);
	test->last_step = jiffies;
}

/* transports call this in atomic context */
static int test_process(void *data, int len)
{
	unsigned long flags;
	int err;

	test_step();
	local_irq_save(flags);
	err = gip_process_buffer(test->adap, data, len);
	local_irq_restore(flags);

	return err;
}

/* the exact size, so that KASAN notices if more is read */
static u8 *test_encode(u8 command, u8 options, u32 offset, const void *data,
		       u32 *len)
{
	u8 hdr[16] = { command, options, test->sequence };
	int hdr_len = 3;
	u8 *buf;

	hdr_len += test_put_varint(hdr + hdr_len, *len);
	if (options & OPT_CHUNK)
		hdr_len += test_put_varint(hdr + hdr_len, offset);

	buf = kmalloc(hdr_len + *len, GFP_KERNEL);
	if (!check(buf))
		return NULL;

	memcpy(buf, hdr, hdr_len);
	if (*len)
		memcpy(buf + hdr_len, data, *len);
	*len += hdr_len;

	return buf;
}

static int test_send(u8 command, u8 options, u32 offset, const void *data,
		     u32 len)
{
	u8 *buf = test_encode(command, options, offset, data, &len);
	int err;

	if (!buf)
		return -ENOMEM;

	err = test_process(buf, len);
	kfree(buf);

	return err;
}

/* sends one chunk of a transfer, the last one is the empty chunk */
static int test_send_chunk(u8 command, u8 options, const u8 *data, u32 total,
			   int num)
{
	u32 offset = min_t(u32, num * CHUNK_LEN, total);
	u32 len = min_t(u32, total - offset, CHUNK_LEN);

	options |= OPT_CHUNK;
	if (!num)
		return test_send(command, options | OPT_CHUNK_START, total,
				 data, len);

	return test_send(command, options, offset, data + offset, len);
}

/* the next packet that the driver has sent */
static struct test_pkt *test_next(void)
{
	test_step();
	if (test->seen == smp_load_acquire(&test->sent))
		return NULL;

	return &test->pkts[test->seen++];
}

/* the same, for one that is sent later */
static struct test_pkt *test_wait_next(void)
{
	unsigned long end = jiffies + msecs_to_jiffies(WAIT_MS);
	struct test_pkt *pkt;

	while (!(pkt = test_next()) && time_before(jiffies, end))
		test_sleep(5);

	return pkt;
}

static bool test_nothing_sent(void)
{
	test_step();

	return test->seen == smp_load_acquire(&test->sent);
}

#define check_ack_pkt(next_, command_, received_, remaining_) do { \
	struct test_pkt *pkt_ = next_; \
	if (check(pkt_)) { \
		check_equal(pkt_->command, CMD_ACKNOWLEDGE); \
		check_equal(pkt_->length, ACK_LEN); \
		check_equal(pkt_->sequence, 1); \
		check_equal(pkt_->data[1], command_); \
		check_equal(get_unaligned_le16(pkt_->data + 3), received_); \
		check_equal(get_unaligned_le16(pkt_->data + 7), remaining_); \
	} \
} while (0)

#define check_ack(command_, received_, remaining_) \
	check_ack_pkt(test_next(), command_, received_, remaining_)

/* an acknowledgment that is repeated after a while */
#define check_repeated_ack(command_, received_, remaining_) \
	check_ack_pkt(test_wait_next(), command_, received_, remaining_)

#define check_received(data_, len_) do { \
	check_equal(test->received_count, 1); \
	check_equal(test->received_len, len_); \
	check(!memcmp(test->received, data_, len_)); \
} while (0)

/* four chunks, the last one is shorter */
#define TOTAL (3 * CHUNK_LEN + 20)
#define LAST 3
#define COMPLETION 4

static const u8 *test_pattern(void)
{
	static u8 data[MAX_DATA];
	int i;

	for (i = 0; i < sizeof(data); i++)
		data[i] = i * 7 + (i >> 8) + 1;

	return data;
}

static int test_input_chunk(int num)
{
	return test_send_chunk(CMD_INPUT, num < COMPLETION ? OPT_ACKNOWLEDGE : 0,
			       test_pattern(), TOTAL, num);
}

static void test_announce(void)
{
	static const u8 data[ANNOUNCE_LEN] = {
		[8] = 0x5e, [9] = 0x04, [10] = 0x12, [11] = 0x0b,
	};

	check_equal(test_send(CMD_ANNOUNCE, OPT_INTERNAL, 0, data,
			      sizeof(data)), 0);
}

static int test_make_identify(u8 *data)
{
	static const char class[] = "Xone.Test";
	int off = 32, i;

	memset(data, 0, 128);
	/* all offsets start after the unknown header */
	put_unaligned_le16(off - 16, data + 18); /* firmware versions */
	data[off] = 1;
	off += 5;
	for (i = 0; i < 2; i++) { /* capabilities */
		put_unaligned_le16(off - 16, data + 22 + i * 2);
		data[off] = 1;
		off += 2;
	}
	put_unaligned_le16(off - 16, data + 26); /* classes */
	data[off] = 1;
	put_unaligned_le16(strlen(class), data + off + 1);
	memcpy(data + off + 3, class, strlen(class));
	off += 3 + strlen(class);
	put_unaligned_le16(off - 16, data + 28); /* interfaces */
	data[off] = 1;
	off += 17;

	return off;
}

/* a device that has been identified, with a driver bound to it */
static bool test_connect(void)
{
	u8 data[128];
	int len = test_make_identify(data);
	int i;

	test_announce();
	for (i = 0; i <= DIV_ROUND_UP(len, CHUNK_LEN); i++)
		check_equal(test_send_chunk(CMD_IDENTIFY, OPT_INTERNAL, data,
					    len, i), 0);

	if (!check(wait_for_completion_timeout(&test->probed,
					       msecs_to_jiffies(WAIT_MS))))
		return false;

	/* the driver gets packets once probe has returned */
	flush_workqueue(test->adap->clients_wq);
	test->client = test->adap->clients[0];
	if (!check(test->client) || !check(test->client->drv))
		return false;

	test->seen = test->sent;
	test->last_step = jiffies;

	return true;
}

static void test_repeated_announce(void)
{
	struct test_pkt *pkt;

	test_announce();
	pkt = test_next();
	if (check(pkt))
		check_equal(pkt->command, CMD_IDENTIFY);

	test_announce();
	check(test_nothing_sent());

	test_sleep(REPEAT_MS);
	test_announce();
	pkt = test_next();
	if (check(pkt))
		check_equal(pkt->command, CMD_IDENTIFY);
}

static void test_chunks(void)
{
	int i;

	if (!test_connect())
		return;

	for (i = 0; i <= LAST; i++) {
		u32 received = min(TOTAL, (i + 1) * CHUNK_LEN);

		check_equal(test_input_chunk(i), 0);
		check_ack(CMD_INPUT, received, TOTAL - received);
	}
	check_equal(test->received_count, 0);
	check_equal(test_input_chunk(COMPLETION), 0);
	check_received(test_pattern(), TOTAL);

	/* the transfer is over */
	test_sleep(REPEAT_MS);
	check(test_nothing_sent());
}

/* only the last chunk is acknowledged if the device doesn't ask for it */
static void test_chunks_without_ack_flag(void)
{
	int i;

	if (!test_connect())
		return;

	for (i = 0; i < LAST; i++)
		check_equal(test_send_chunk(CMD_INPUT, 0, test_pattern(), TOTAL,
					    i), 0);
	check(test_nothing_sent());

	check_equal(test_send_chunk(CMD_INPUT, 0, test_pattern(), TOTAL, LAST),
		    0);
	check_ack(CMD_INPUT, TOTAL, 0);
	check_equal(test_input_chunk(COMPLETION), 0);
	check_received(test_pattern(), TOTAL);
}

/* the device sends all chunks without waiting, and one doesn't arrive */
static void test_missing_chunk(void)
{
	if (!test_connect())
		return;

	test_input_chunk(0);
	check_ack(CMD_INPUT, CHUNK_LEN, TOTAL - CHUNK_LEN);

	/* chunk 1 is lost, only the part before it is acknowledged, once */
	test_input_chunk(2);
	check_ack(CMD_INPUT, CHUNK_LEN, TOTAL - CHUNK_LEN);
	test_input_chunk(3);
	check(test_nothing_sent());
	check_equal(test_input_chunk(COMPLETION), 0);
	check(test_nothing_sent());
	check_equal(test->received_count, 0);

	test_input_chunk(1);
	check_ack(CMD_INPUT, TOTAL, 0);
	check_equal(test_input_chunk(COMPLETION), 0);
	check_received(test_pattern(), TOTAL);
}

/* the device waits for each acknowledgment, and a chunk doesn't arrive */
static void test_lost_chunk(int lost)
{
	u32 received = lost * CHUNK_LEN;
	int i;

	if (!test_connect())
		return;

	for (i = 0; i < lost; i++)
		test_input_chunk(i);
	test->seen = test->sent;

	check_repeated_ack(CMD_INPUT, received, TOTAL - received);

	for (i = lost; i <= COMPLETION; i++)
		check_equal(test_input_chunk(i), 0);
	check_received(test_pattern(), TOTAL);
}

static void test_lost_middle_chunk(void)
{
	test_lost_chunk(1);
}

static void test_lost_last_chunk(void)
{
	test_lost_chunk(LAST);
}

/* the last acknowledgment doesn't arrive */
static void test_lost_final_ack(void)
{
	int i;

	if (!test_connect())
		return;

	for (i = 0; i <= LAST; i++)
		test_input_chunk(i);
	test->seen = test->sent;

	check_repeated_ack(CMD_INPUT, TOTAL, 0);
	check_equal(test_input_chunk(COMPLETION), 0);
	check_received(test_pattern(), TOTAL);
}

static void test_ack_repeats_stop(void)
{
	int i;

	if (!test_connect())
		return;

	test_input_chunk(0);
	check_ack(CMD_INPUT, CHUNK_LEN, TOTAL - CHUNK_LEN);

	for (i = 0; i < ACK_REPEATS && !test->failed; i++)
		check_repeated_ack(CMD_INPUT, CHUNK_LEN, TOTAL - CHUNK_LEN);
	test_sleep(2 * REPEAT_MS);
	check(test_nothing_sent());

	/* it can still go on */
	for (i = 1; i <= COMPLETION; i++)
		check_equal(test_input_chunk(i), 0);
	check_received(test_pattern(), TOTAL);
}

/* some devices send a wrong offset in the empty chunk */
static void test_completion_offset(void)
{
	int i;

	if (!test_connect())
		return;

	for (i = 0; i <= LAST; i++)
		test_input_chunk(i);
	check_equal(test_send(CMD_INPUT, OPT_CHUNK, 5, NULL, 0), 0);
	check_received(test_pattern(), TOTAL);
}

static void test_new_transfer_replaces_old(void)
{
	const u32 total = CHUNK_LEN + 1;
	int i;

	if (!test_connect())
		return;

	test_input_chunk(0);
	test_input_chunk(1);
	test->seen = test->sent;

	for (i = 0; i <= 1; i++)
		check_equal(test_send_chunk(CMD_INPUT, OPT_ACKNOWLEDGE,
					    test_pattern() + 9, total, i), 0);
	check_ack(CMD_INPUT, CHUNK_LEN, 1);
	check_ack(CMD_INPUT, total, 0);
	check_equal(test_send_chunk(CMD_INPUT, 0, test_pattern() + 9, total, 2),
		    0);
	check_received(test_pattern() + 9, total);

	test_sleep(REPEAT_MS);
	check(test_nothing_sent());
}

static void test_invalid_chunks(void)
{
	const u8 *data = test_pattern();

	if (!test_connect())
		return;

	/* nothing was started */
	check_equal(test_send(CMD_INPUT, OPT_CHUNK, 0, NULL, 0), 0);
	check_equal(test_input_chunk(1), -EPROTO);

	/* too long */
	check_equal(test_send(CMD_INPUT, OPT_CHUNK | OPT_CHUNK_START, 0x10000,
			      data, CHUNK_LEN), -EINVAL);

	/* more data than announced */
	check_equal(test_send(CMD_INPUT, OPT_CHUNK | OPT_CHUNK_START, 10, data,
			      11), -EINVAL);
	check_equal(test_input_chunk(0), 0);
	check_equal(test_send(CMD_INPUT, OPT_CHUNK, TOTAL - 10, data, 11),
		    -EINVAL);
	check_equal(test_send(CMD_INPUT, OPT_CHUNK, 0xfffffff, data, 1),
		    -EINVAL);

	/* another command in between */
	check_equal(test_send_chunk(CMD_IDENTIFY, OPT_INTERNAL, data, TOTAL, 1),
		    -EALREADY);

	check_equal(test->received_count, 0);
}

/* the host sends more than fits in a packet */
static void test_send_chunks(void)
{
	const u32 total = 7 * CHUNK_LEN + 3;
	const u8 *data = test_pattern();
	u8 ack[ACK_LEN] = { 0, CMD_RUMBLE, OPT_INTERNAL };
	struct test_pkt *pkt;
	u32 offset;

	if (!test_connect())
		return;

	check_equal(gip_send_rumble(test->client, (void *)data, total), 0);

	pkt = test_next();
	if (check(pkt)) {
		check(pkt->options & OPT_CHUNK_START);
		check(pkt->options & OPT_ACKNOWLEDGE);
		check_equal(pkt->offset, total);
		check_equal(pkt->length, CHUNK_LEN);
		check(!memcmp(pkt->data, data, CHUNK_LEN));
		/* the same for the whole transfer */
		test->sequence = pkt->sequence;
	}
	/* wait for the acknowledgment before sending more */
	check(test_nothing_sent());

	/* twice: the second time after chunk 3, as if the others got lost */
	for (offset = CHUNK_LEN; offset < total; offset += 3 * CHUNK_LEN) {
		u32 pos = offset;
		int i;

		put_unaligned_le16(offset, ack + 3);
		check_equal(test_send(CMD_ACKNOWLEDGE, OPT_INTERNAL, 0, ack,
				      sizeof(ack)), 0);
		for (i = 0; i < 5 && pos < total; i++) {
			u32 len = min_t(u32, total - pos, CHUNK_LEN);

			pkt = test_next();
			if (!check(pkt))
				break;

			check_equal(pkt->command, CMD_RUMBLE);
			check_equal(pkt->sequence, test->sequence);
			check(pkt->options & OPT_CHUNK);
			check(!(pkt->options & OPT_CHUNK_START));
			check_equal(pkt->offset, pos);
			check_equal(pkt->length, len);
			check(!memcmp(pkt->data, data + pos, len));
			pos += len;
			/* the last one has to be acknowledged */
			if (pos == total)
				check(pkt->options & OPT_ACKNOWLEDGE);
		}
		check(test_nothing_sent());
	}

	/* the empty chunk completes the transfer */
	put_unaligned_le16(total, ack + 3);
	test_send(CMD_ACKNOWLEDGE, OPT_INTERNAL, 0, ack, sizeof(ack));
	pkt = test_next();
	if (check(pkt)) {
		check_equal(pkt->sequence, test->sequence);
		check(!(pkt->options & OPT_CHUNK_START));
		check_equal(pkt->offset, total);
		check_equal(pkt->length, 0);
	}
	test_send(CMD_ACKNOWLEDGE, OPT_INTERNAL, 0, ack, sizeof(ack));
	check(test_nothing_sent());
}

static void test_disconnect_during_transfer(void)
{
	static const u8 status[4];

	if (!test_connect())
		return;

	check_equal(test_input_chunk(0), 0);
	check_ack(CMD_INPUT, CHUNK_LEN, TOTAL - CHUNK_LEN);

	check_equal(test_send(CMD_STATUS, OPT_INTERNAL, 0, status,
			      sizeof(status)), 0);
	check(!test->adap->clients[0]);
	test_sleep(REPEAT_MS);
	check(test_nothing_sent());
}

/* the adapter is removed while an acknowledgment is about to be repeated */
static void test_removal_during_transfer(void)
{
	if (!test_connect())
		return;

	check_equal(test_input_chunk(0), 0);
	check_ack(CMD_INPUT, CHUNK_LEN, TOTAL - CHUNK_LEN);
	check_repeated_ack(CMD_INPUT, CHUNK_LEN, TOTAL - CHUNK_LEN);

	gip_destroy_adapter(test->adap);
	test->adap = NULL;
	test->seen = test->sent;
	test_sleep(REPEAT_MS);
	check(test_nothing_sent());
}

/* a packet that ends too early is either rejected or ignored */
static void test_truncated_packets(void)
{
	u32 len = CHUNK_LEN;
	u8 *buf;
	int i;

	if (!test_connect())
		return;

	buf = test_encode(CMD_INPUT, OPT_CHUNK | OPT_CHUNK_START, TOTAL,
			  test_pattern(), &len);
	if (!buf)
		return;

	for (i = 0; i < len; i++) {
		u8 *copy = kmemdup(buf, max(i, 1), GFP_KERNEL);

		if (!check(copy))
			break;

		check_equal(test_process(copy, i), i > 3 ? -EINVAL : 0);
		kfree(copy);
	}
	kfree(buf);
	check(test_nothing_sent());
	check(!test->client->chunk_buf_out);
}

/* nothing to check, but KASAN and lockdep would complain */
static void test_random_packets(void)
{
	static const u8 commands[] = {
		CMD_ACKNOWLEDGE, CMD_ANNOUNCE, CMD_IDENTIFY, CMD_INPUT, 0x06,
		0x07, 0x08, 0x0b, 0x0c, 0x1e, 0x60,
	};
	struct rnd_state rnd;
	int i;

	if (!test_connect())
		return;

	prandom_seed_state(&rnd, 0x584f4e45);
	for (i = 0; i < random_packets; i++) {
		u32 r = prandom_u32_state(&rnd);
		int len = 1 + r % PKT_LEN;
		u8 *buf = kmalloc(len, GFP_KERNEL);

		if (!check(buf))
			return;

		prandom_bytes_state(&rnd, buf, len);
		buf[0] = commands[(r >> 8) % ARRAY_SIZE(commands)];
		if (len > 1)
			buf[1] &= ~0x0f; /* always the same client */
		/* mostly lengths that fit */
		if (len > 6 && r >> 30) {
			buf[3] = len - 6;
			buf[4] = r >> 16 | 0x80;
			buf[5] = (r >> 24) & 0x03;
		}
		test_process(buf, len);
		kfree(buf);
	}
}

static const struct {
	const char *name;
	void (*run)(void);
} tests[] = {
#define TEST(name) { #name, test_##name }
	TEST(repeated_announce),
	TEST(chunks),
	TEST(chunks_without_ack_flag),
	TEST(missing_chunk),
	TEST(lost_middle_chunk),
	TEST(lost_last_chunk),
	TEST(lost_final_ack),
	TEST(ack_repeats_stop),
	TEST(completion_offset),
	TEST(new_transfer_replaces_old),
	TEST(invalid_chunks),
	TEST(send_chunks),
	TEST(disconnect_during_transfer),
	TEST(removal_during_transfer),
	TEST(truncated_packets),
	TEST(random_packets),
};

static int __init test_run(int num)
{
	memset(test, 0, sizeof(*test));
	init_completion(&test->probed);
	test->sequence = 1;
	test->last_step = jiffies;
	test->adap = gip_create_adapter(NULL, &test_adapter_ops, 1);
	if (IS_ERR(test->adap))
		return PTR_ERR(test->adap);

	tests[num].run();
	if (test->adap)
		gip_destroy_adapter(test->adap);

	return 0;
}

static int __init gip_test_init(void)
{
	int failed = 0, err, i, tries;

	test = kzalloc(sizeof(*test), GFP_KERNEL);
	if (!test)
		return -ENOMEM;

	err = gip_register_driver(&test_driver);
	if (err)
		goto out;

	for (i = 0; i < ARRAY_SIZE(tests); i++) {
		for (tries = 0; tries < MAX_TRIES; tries++) {
			err = test_run(i);
			if (err || !test->failed || !test->late)
				break;

			pr_info("%s was interrupted\n", tests[i].name);
		}
		if (err)
			break;

		pr_info("%s %d - %s\n", test->failed ? "not ok" : "ok", i + 1,
			tests[i].name);
		failed += test->failed;
	}

	gip_unregister_driver(&test_driver);
	if (!err)
		pr_info("%d of %zu tests failed\n", failed, ARRAY_SIZE(tests));
	if (failed)
		err = -EINVAL;

out:
	kfree(test);
	return err;
}

static void __exit gip_test_exit(void)
{
}

module_init(gip_test_init);
module_exit(gip_test_exit);

MODULE_DESCRIPTION("xone GIP protocol tests");
MODULE_LICENSE("GPL");
