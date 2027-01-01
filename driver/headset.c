// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2021 Severin von Wnuck-Lipinski <severinvonw@outlook.de>
 */

#include <linux/module.h>
#include <linux/hrtimer.h>
#include <linux/kref.h>
#include <linux/slab.h>
#include <linux/version.h>
#include <sound/control.h>
#include <sound/core.h>
#include <sound/initval.h>
#include <sound/pcm.h>

#include "common.h"
#include "../auth/auth.h"

#if defined(RHEL_RELEASE_CODE) && defined(RHEL_RELEASE_VERSION)
#if RHEL_RELEASE_CODE >= RHEL_RELEASE_VERSION(10, 2)
#define GIP_HS_RHEL_HRTIMER_SETUP
#endif
#endif

#define GIP_HS_NAME "Microsoft Xbox Headset"

#define GIP_HS_NUM_BUFFERS 128

/* product ID for the chat headset */
#define GIP_HS_PID_CHAT 0x0111

#define GIP_HS_MAX_RETRIES 6
#define GIP_HS_CONFIG_DELAY msecs_to_jiffies(10)
#define GIP_HS_POWER_ON_DELAY msecs_to_jiffies(250)
#define GIP_HS_START_DELAY_MS 500

/* a headset that asks again this soon still doesn't have enough (or too much) */
#define GIP_HS_FLOW_REPEAT msecs_to_jiffies(3000)
#define GIP_HS_FLOW_EXTRA 12
#define GIP_HS_FLOW_MAX_FRAMES 384

static struct gip_vidpid GIP_HS_CHECK_AUTH_IDS[] = {
	{ 0x1532, 0x0a16 }, // Razer Thresher
	{ 0x1532, 0x0a25 }, // Razer Kaira Pro
	{ 0x1532, 0x0a27 }, // Razer Kaira Pro
	{ 0x2f12, 0x0023 }, // LucidSound LS35X
};

static const struct snd_pcm_hardware gip_headset_pcm_hw = {
	.info = SNDRV_PCM_INFO_MMAP |
		SNDRV_PCM_INFO_MMAP_VALID |
		SNDRV_PCM_INFO_BATCH |
		SNDRV_PCM_INFO_INTERLEAVED |
		SNDRV_PCM_INFO_BLOCK_TRANSFER,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_CONTINUOUS,
	.periods_min = 2,
	.periods_max = GIP_HS_NUM_BUFFERS,
};

struct gip_headset {
	/* held by the bound driver and by the sound card */
	struct kref kref;
	struct gip_client *client;
	struct gip_battery battery;
	struct gip_auth auth;

	bool chat_headset;

	struct delayed_work work_config;
	struct delayed_work work_power_on;
	struct work_struct work_register;
	bool got_authenticated;
	int start_counter;
	bool got_initial_volume;
	bool got_audio_packet;

	/* microphone muted by the button on the headset */
	bool mic_muted;
	struct snd_card *card;
	struct snd_kcontrol *mute_ctl;

	struct hrtimer timer;
	struct hrtimer start_audio_timer;
	void *buffer;

	struct gip_headset_flow {
		/* still to send in addition, or to leave out if negative */
		atomic_t frames;
		/* what the last packet asked for (1: more, -1: less, 0: neither) */
		int dir;
		/* the last request, which can span several packets */
		int last_dir;
		unsigned long last_time;
	} flow;

	struct gip_headset_stream {
		struct snd_pcm_substream *substream;
		snd_pcm_uframes_t pointer;
		snd_pcm_uframes_t period;
	} playback, capture;
};

static void gip_headset_release(struct kref *kref)
{
	struct gip_headset *headset = container_of(kref, typeof(*headset),
						   kref);

	put_device(&headset->client->dev);
	kfree(headset->buffer);
	kfree(headset);
}

static void gip_headset_put(void *data)
{
	struct gip_headset *headset = data;

	kref_put(&headset->kref, gip_headset_release);
}

static void gip_headset_card_free(struct snd_card *card)
{
	gip_headset_put(card->private_data);
}

static int gip_headset_frame_size(struct gip_audio_config *cfg)
{
	return cfg->channels * sizeof(s16);
}

/* a packet can be one frame longer than usual, see gip_headset_next_length() */
static int gip_headset_max_length(struct gip_audio_config *cfg)
{
	return cfg->buffer_size + gip_headset_frame_size(cfg);
}

static int gip_headset_pcm_open(struct snd_pcm_substream *sub)
{
	struct gip_headset *headset = snd_pcm_substream_chip(sub);
	struct gip_audio_config *cfg;
	struct snd_pcm_hardware hw = gip_headset_pcm_hw;

	if (sub->stream == SNDRV_PCM_STREAM_PLAYBACK)
		cfg = &headset->client->audio_config_out;
	else
		cfg = &headset->client->audio_config_in;

	hw.rate_min = cfg->sample_rate;
	hw.rate_max = cfg->sample_rate;
	hw.channels_min = cfg->channels;
	hw.channels_max = cfg->channels;
	hw.buffer_bytes_max = cfg->buffer_size * GIP_HS_NUM_BUFFERS;
	hw.period_bytes_min = cfg->buffer_size;
	hw.period_bytes_max = cfg->buffer_size * 2;
	hw.periods_min = 1;
	hw.periods_max = 8;

	sub->runtime->hw = hw;

	return 0;
}

static int gip_headset_pcm_close(struct snd_pcm_substream *sub)
{
	return 0;
}

static int gip_headset_pcm_prepare(struct snd_pcm_substream *sub)
{
	return 0;
}

static int gip_headset_pcm_trigger(struct snd_pcm_substream *sub, int cmd)
{
	struct gip_headset *headset = snd_pcm_substream_chip(sub);
	struct gip_headset_stream *stream;

	if (sub->stream == SNDRV_PCM_STREAM_PLAYBACK)
		stream = &headset->playback;
	else
		stream = &headset->capture;

	stream->pointer = 0;
	stream->period = 0;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
		stream->substream = sub;
		break;
	case SNDRV_PCM_TRIGGER_STOP:
		stream->substream = NULL;
		break;
	default:
		return -EINVAL;
	}

	if (!stream->substream && sub->stream == SNDRV_PCM_STREAM_PLAYBACK)
		memset(headset->buffer, 0,
		       gip_headset_max_length(&headset->client->audio_config_out));

	return 0;
}

static snd_pcm_uframes_t gip_headset_pcm_pointer(struct snd_pcm_substream *sub)
{
	struct gip_headset *headset = snd_pcm_substream_chip(sub);
	struct gip_headset_stream *stream;

	if (sub->stream == SNDRV_PCM_STREAM_PLAYBACK)
		stream = &headset->playback;
	else
		stream = &headset->capture;

	return bytes_to_frames(sub->runtime, stream->pointer);
}

static const struct snd_pcm_ops gip_headset_pcm_ops = {
	.open = gip_headset_pcm_open,
	.close = gip_headset_pcm_close,
	.prepare = gip_headset_pcm_prepare,
	.trigger = gip_headset_pcm_trigger,
	.pointer = gip_headset_pcm_pointer,
};

static bool gip_headset_advance_pointer(struct gip_headset_stream *stream,
					int len, size_t buf_size)
{
	/* pointer and period are counted in bytes, period_size in frames */
	size_t period = snd_pcm_lib_period_bytes(stream->substream);

	stream->pointer = (stream->pointer + len) % buf_size;

	stream->period += len;
	if (stream->period >= period) {
		/* a packet can be longer than one period */
		stream->period %= period;
		return true;
	}

	return false;
}

static bool gip_headset_copy_playback(struct gip_headset_stream *stream,
				      unsigned char *data, int len)
{
	unsigned char *src = stream->substream->runtime->dma_area;
	size_t buf_size = snd_pcm_lib_buffer_bytes(stream->substream);
	size_t remaining = buf_size - stream->pointer;

	/*
	 * The buffer holds at least one packet of the usual length, and the
	 * longest one has only one frame more (see gip_headset_max_length()).
	 * So it never wraps around more than once.
	 */
	if (len <= remaining) {
		memcpy(data, src + stream->pointer, len);
	} else {
		memcpy(data, src + stream->pointer, remaining);
		memcpy(data + remaining, src, len - remaining);
	}

	return gip_headset_advance_pointer(stream, len, buf_size);
}

static bool gip_headset_copy_capture(struct gip_headset_stream *stream,
				     unsigned char *data, int len)
{
	unsigned char *dest = stream->substream->runtime->dma_area;
	size_t buf_size = snd_pcm_lib_buffer_bytes(stream->substream);
	size_t remaining = buf_size - stream->pointer;

	/* the length comes from the device */
	if (len > buf_size)
		return false;

	if (len <= remaining) {
		memcpy(dest + stream->pointer, data, len);
	} else {
		memcpy(dest + stream->pointer, data, remaining);
		memcpy(dest, data + remaining, len - remaining);
	}

	return gip_headset_advance_pointer(stream, len, buf_size);
}

/*
 * The headset's clock never runs at exactly the same speed as ours, so its
 * buffer would slowly run empty or full. To prevent that, it tells us in every
 * packet how many bytes it wants to get in return: a bit more or less than
 * usual if its buffer isn't as full as it should be (MS-GIPUSB, 3.2.5.1.5).
 *
 * The Elite controller (model 1698) checks its buffer every 2 seconds and then
 * asks for one more frame in 4 packets, no matter how much is missing. That's
 * just enough for the difference between the clocks, but its buffer can start
 * with 10 ms too little. So if it asks again, send some more on top. Not too
 * much though: it reacts slowly, so its buffer would swing up and down.
 */
static void gip_headset_update_flow(struct gip_headset *headset)
{
	struct gip_audio_config *cfg = &headset->client->audio_config_out;
	struct gip_headset_flow *flow = &headset->flow;
	int frames, dir;

	/* USB packets have a fixed length for now */
	if (headset->client->adapter->audio_packet_count != 1)
		return;

	/* the format isn't known yet */
	if (!cfg->channels)
		return;

	/* at most one frame per ms, anything else doesn't make sense */
	frames = (cfg->flow_rate - cfg->buffer_size) /
		 gip_headset_frame_size(cfg);
	if (abs(frames) > GIP_AUDIO_INTERVAL)
		frames = 0;

	dir = (frames > 0) - (frames < 0);
	if (dir && dir != flow->dir) {
		if (dir == flow->last_dir &&
		    time_before(jiffies, flow->last_time + GIP_HS_FLOW_REPEAT))
			frames += dir * GIP_HS_FLOW_EXTRA;

		flow->last_dir = dir;
		flow->last_time = jiffies;
		dev_dbg(&headset->client->dev, "%s: wants %u bytes, frames=%d\n",
			__func__, cfg->flow_rate, frames);
	}

	flow->dir = dir;
	if (abs(atomic_read(&flow->frames)) < GIP_HS_FLOW_MAX_FRAMES)
		atomic_add(frames, &flow->frames);
}

static int gip_headset_next_length(struct gip_headset *headset)
{
	struct gip_audio_config *cfg = &headset->client->audio_config_out;
	int frames = atomic_read(&headset->flow.frames);

	if (frames > 0) {
		atomic_dec(&headset->flow.frames);
		return cfg->buffer_size + gip_headset_frame_size(cfg);
	}

	if (frames < 0) {
		atomic_inc(&headset->flow.frames);
		return cfg->buffer_size - gip_headset_frame_size(cfg);
	}

	return cfg->buffer_size;
}

static enum hrtimer_restart gip_headset_send_samples(struct hrtimer *timer)
{
	struct gip_headset *headset = container_of(timer, typeof(*headset),
						   timer);
	struct snd_pcm_substream *sub = headset->playback.substream;
	int len = gip_headset_next_length(headset);
	bool elapsed = false;
	int err;
	unsigned long flags;

	if (sub) {
		snd_pcm_stream_lock_irqsave(sub, flags);

		if (sub->runtime && snd_pcm_running(sub))
			elapsed = gip_headset_copy_playback(&headset->playback,
							    headset->buffer,
							    len);

		snd_pcm_stream_unlock_irqrestore(sub, flags);

		if (elapsed)
			snd_pcm_period_elapsed(sub);
	}

	if (headset->got_authenticated) {
		/* retry if driver runs out of buffers */
		err = gip_send_audio_samples(headset->client, headset->buffer,
					     len);
		if (err && err != -ENOSPC)
			return HRTIMER_NORESTART;
	}

	hrtimer_forward_now(timer, ms_to_ktime(GIP_AUDIO_INTERVAL));

	return HRTIMER_RESTART;
}

/*
 * start pcm devices then launch the work that
 * sends START every 500ms until an audio packet is received
 * or audio volume control command is received
 * or time out of 3.5 seconds (7 start messages, 500ms each)
 */
static enum hrtimer_restart gip_headset_start_audio(struct hrtimer *timer)
{
	struct gip_headset *headset =
		container_of(timer, typeof(*headset), start_audio_timer);
	int err;

	/*
	 * check if the number of retries (GIP_HS_MAX_RETRIES, in addition to
	 * the first try) has been exceeded : start audio anyway
	 */
	bool max_retries_reached =
		(headset->start_counter > GIP_HS_MAX_RETRIES ? true : false);

	/* check here if audio was started : HRTIMER_NORESTART */
	if (headset->got_initial_volume || headset->got_audio_packet ||
	    max_retries_reached) {
		dev_dbg(&headset->client->dev,
			"%s: start audio try %d/%d, audio = %d, vol = %d.\n",
			__func__, headset->start_counter, GIP_HS_MAX_RETRIES,
			headset->got_audio_packet, headset->got_initial_volume);

		/* start work handling pcm config and audio timer */
		schedule_work(&headset->work_register);
		return HRTIMER_NORESTART;
	}

	// otherwise resend START and wait for another GIP_HS_START_DELAY_MS
	headset->start_counter++;
	dev_dbg(&headset->client->dev, "%s: send device start, try %d/%d.\n",
		__func__, headset->start_counter, GIP_HS_MAX_RETRIES);
	err = gip_set_power_mode(headset->client, GIP_PWR_ON);
	if (err)
		dev_err(&headset->client->dev,
			"%s: set power mode failed: %d\n", __func__, err);
	hrtimer_forward_now(timer, ms_to_ktime(GIP_HS_START_DELAY_MS));

	return HRTIMER_RESTART;
}

static int gip_headset_mute_get(struct snd_kcontrol *kctl,
				struct snd_ctl_elem_value *val)
{
	struct gip_headset *headset = snd_kcontrol_chip(kctl);

	/* switch is on when the microphone is live */
	val->value.integer.value[0] = !READ_ONCE(headset->mic_muted);

	return 0;
}

/* read-only: the mute state is owned by the button on the headset */
static const struct snd_kcontrol_new gip_headset_mute_ctl = {
	.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
	.name = "Capture Switch",
	.access = SNDRV_CTL_ELEM_ACCESS_READ,
	.info = snd_ctl_boolean_mono_info,
	.get = gip_headset_mute_get,
};

static int gip_headset_init_pcm(struct gip_headset *headset)
{
	struct snd_card *card;
	struct snd_kcontrol *kctl;
	struct snd_pcm *pcm;
	int err;

	/*
	 * Not devres-managed: that would wait for userspace to close the card
	 * when the client is removed, see gip_headset_remove().
	 */
	err = snd_card_new(&headset->client->dev, SNDRV_DEFAULT_IDX1,
			   SNDRV_DEFAULT_STR1, THIS_MODULE, 0, &card);
	if (err)
		return err;

	kref_get(&headset->kref);
	card->private_data = headset;
	card->private_free = gip_headset_card_free;

	strscpy(card->driver, "xone-gip-headset", sizeof(card->driver));
	strscpy(card->shortname, GIP_HS_NAME, sizeof(card->shortname));
	snprintf(card->longname, sizeof(card->longname), "%s at %s",
		 GIP_HS_NAME, dev_name(&headset->client->dev));

	err = snd_pcm_new(card, GIP_HS_NAME, 0, 1, 1, &pcm);
	if (err)
		goto err_free_card;

	strscpy(pcm->name, GIP_HS_NAME, sizeof(pcm->name));
	pcm->private_data = headset;

	snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_PLAYBACK, &gip_headset_pcm_ops);
	snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_CAPTURE, &gip_headset_pcm_ops);
	snd_pcm_set_managed_buffer_all(pcm, SNDRV_DMA_TYPE_VMALLOC, NULL, 0, 0);

	kctl = snd_ctl_new1(&gip_headset_mute_ctl, headset);
	if (!kctl) {
		err = -ENOMEM;
		goto err_free_card;
	}

	err = snd_ctl_add(card, kctl);
	if (err)
		goto err_free_card;

	err = snd_card_register(card);
	if (err)
		goto err_free_card;

	/* publish only once the card can no longer be freed on error */
	headset->card = card;
	smp_store_release(&headset->mute_ctl, kctl);

	return 0;

err_free_card:
	/* registration can fail after userspace has already opened the card */
	snd_card_free_when_closed(card);
	return err;
}

static void gip_headset_config(struct work_struct *work)
{
	struct gip_headset *headset = container_of(to_delayed_work(work),
						   typeof(*headset),
						   work_config);
	struct gip_client *client = headset->client;
	struct gip_info_element *fmts = client->audio_formats;
	int err;

	/*
	 * The headset's answer is dropped until probe has returned and the
	 * bus has released the lock, and it isn't sent again. Don't wait for
	 * the lock: gip_headset_remove() holds it while canceling this work.
	 */
	if (down_trylock(&client->drv_lock)) {
		schedule_delayed_work(&headset->work_config,
				      GIP_HS_CONFIG_DELAY);
		return;
	}

	up(&client->drv_lock);

	dev_dbg(&client->dev, "%s: format=0x%02x/0x%02x\n", __func__,
		fmts->data[0], fmts->data[1]);

	/* force headset in idle mode */
	err = gip_set_power_mode(client, GIP_PWR_SLEEP);
	if (err)
		dev_err(&client->dev,
			"%s: set headset power mode to IDLE failed: %d\n",
			__func__, err);
	/* suggest initial audio format */
	dev_dbg(&client->dev, "%s: suggest format.\n", __func__);
	err = gip_suggest_audio_format(client, fmts->data[0], fmts->data[1],
				       headset->chat_headset);
	if (err)
		dev_err(&client->dev, "%s: suggest format failed: %d\n",
			__func__, err);
}

static void gip_headset_power_on(struct work_struct *work)
{
	struct gip_headset *headset = container_of(
		to_delayed_work(work), typeof(*headset), work_power_on);
	struct gip_client *client = headset->client;
	const struct device *dev = &client->adapter->dev;
	int err;

	dev_dbg(dev, "Headset vendor:  0x%04x\n", client->hardware.vendor);
	dev_dbg(dev, "Headset product: 0x%04x\n", client->hardware.product);

	/* Check if headset needs authentication before receiving audio samples */
	headset->got_authenticated = true;
	for (int i = 0; i < ARRAY_SIZE(GIP_HS_CHECK_AUTH_IDS); i++)
		if (client->hardware.vendor == GIP_HS_CHECK_AUTH_IDS[i].vendor &&
		    client->hardware.product == GIP_HS_CHECK_AUTH_IDS[i].product) {
			headset->got_authenticated = false;
			dev_dbg(dev, "Headset needs auth before receiving audio");
			break;
		}

	/* not a standalone headset */
	if (client->id) {
		dev_dbg(dev, "Headset is not a standalone headset\n");
		return;
	}

	err = gip_init_battery(&headset->battery, client, GIP_HS_NAME);
	if (err) {
		dev_err(&client->dev, "%s: init battery failed: %d\n",
			__func__, err);
		return;
	}

	err = gip_auth_start_handshake(&headset->auth, client);
	if (err)
		dev_err(&client->dev, "%s: start handshake failed: %d\n",
			__func__, err);
}

static void gip_headset_register(struct work_struct *work)
{
	struct gip_headset *headset = container_of(work, typeof(*headset),
						   work_register);
	struct gip_client *client = headset->client;
	int err;

	headset->buffer = kzalloc(gip_headset_max_length(&client->audio_config_out),
				  GFP_KERNEL);
	if (!headset->buffer)
		return;

	/* set hardware volume to maximum for headset jack */
	/* standalone & chat headsets have physical volume controls */
	if (client->id && !headset->chat_headset) {
		err = gip_set_audio_volume(client, 100, 50, 100);
		if (err) {
			dev_err(&client->dev, "%s: set volume failed: %d\n",
				__func__, err);
			return;
		}
	}

	dev_dbg(&client->dev, "%s: init audio out.\n", __func__);
	err = gip_init_audio_out(client);
	if (err) {
		dev_err(&client->dev, "%s: init audio out failed: %d\n",
			__func__, err);
		return;
	}

	dev_dbg(&client->dev, "%s: init audio in.\n", __func__);
	err = gip_init_audio_in(client);
	if (err) {
		dev_err(&client->dev, "%s: init audio in failed: %d\n",
			__func__, err);
		return;
	}

	/* only register the card once everything above has worked */
	dev_dbg(&client->dev, "%s: init pcm device.\n", __func__);
	err = gip_headset_init_pcm(headset);
	if (err) {
		dev_err(&client->dev, "%s: init PCM failed: %d\n",
			__func__, err);
		gip_disable_audio(client);
		return;
	}

	/* start audio timer */
	hrtimer_start(&headset->timer, 0, HRTIMER_MODE_REL);
}

static int gip_headset_op_battery(struct gip_client *client,
				  enum gip_battery_type type,
				  enum gip_battery_level level)
{
	struct gip_headset *headset = dev_get_drvdata(&client->dev);

	gip_report_battery(&headset->battery, type, level);

	return 0;
}

static int gip_headset_op_authenticate(struct gip_client *client,
				       void *data, u32 len)
{
	struct gip_headset *headset = dev_get_drvdata(&client->dev);

	return gip_auth_process_pkt(&headset->auth, data, len);
}

static int gip_headset_op_authenticated(struct gip_client *client)
{
	struct gip_headset *headset = dev_get_drvdata(&client->dev);
	headset->got_authenticated = true;
	return 0;
}

/*
 * headset reported supported audio formats so
 * we can allocate buffer with proper size
 */
static int gip_headset_op_audio_ready(struct gip_client *client)
{
	struct gip_headset *headset = dev_get_drvdata(&client->dev);

	dev_dbg(&client->dev,
		"%s: audio ready : initialize start sequence.\n", __func__);
	headset->start_counter = 0;
	hrtimer_start(&headset->start_audio_timer, 0, HRTIMER_MODE_REL);
	/* start auth handshake after GIP_HS_POWER_ON_DELAY */
	schedule_delayed_work(&headset->work_power_on, GIP_HS_POWER_ON_DELAY);

	return 0;
}

static int gip_headset_op_audio_volume(struct gip_client *client,
				       u8 in, u8 out, bool mic_muted)
{
	struct gip_headset *headset = dev_get_drvdata(&client->dev);
	struct snd_kcontrol *kctl;

	/* headset reported initial volume, ready to start audio I/O */
	headset->got_initial_volume = true;

	/* report mute button changes to userspace (e.g. PipeWire) */
	if (READ_ONCE(headset->mic_muted) != mic_muted) {
		WRITE_ONCE(headset->mic_muted, mic_muted);

		kctl = smp_load_acquire(&headset->mute_ctl);
		if (kctl)
			snd_ctl_notify(headset->card,
				       SNDRV_CTL_EVENT_MASK_VALUE, &kctl->id);
	}

	/* ignore hardware volume, let software handle volume changes */
	return 0;
}

static int gip_headset_op_audio_samples(struct gip_client *client,
					void *data, u32 len)
{
	struct gip_headset *headset = dev_get_drvdata(&client->dev);
	struct snd_pcm_substream *sub = headset->capture.substream;
	bool elapsed = false;
	unsigned long flags;

	headset->got_audio_packet = true;
	gip_headset_update_flow(headset);

	if (!sub)
		return 0;

	snd_pcm_stream_lock_irqsave(sub, flags);

	if (sub->runtime && snd_pcm_running(sub))
		elapsed = gip_headset_copy_capture(&headset->capture,
						   data, len);

	snd_pcm_stream_unlock_irqrestore(sub, flags);

	if (elapsed)
		snd_pcm_period_elapsed(sub);

	return 0;
}

static int gip_headset_probe(struct gip_client *client)
{
	struct gip_headset *headset;
	struct gip_info_element *fmts = client->audio_formats;
	int err;

	if (!fmts || !fmts->count)
		return -ENODEV;

	headset = kzalloc(sizeof(*headset), GFP_KERNEL);
	if (!headset)
		return -ENOMEM;

	kref_init(&headset->kref);
	get_device(&client->dev);
	headset->client = client;

	err = devm_add_action_or_reset(&client->dev, gip_headset_put, headset);
	if (err)
		return err;

	headset->chat_headset = client->hardware.vendor == GIP_VID_MICROSOFT &&
				client->hardware.product == GIP_HS_PID_CHAT;

	INIT_DELAYED_WORK(&headset->work_config, gip_headset_config);
	INIT_DELAYED_WORK(&headset->work_power_on, gip_headset_power_on);
	INIT_WORK(&headset->work_register, gip_headset_register);

#if LINUX_VERSION_CODE < KERNEL_VERSION(6,15,0) && \
    !defined(GIP_HS_RHEL_HRTIMER_SETUP)
	hrtimer_init(&headset->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	headset->timer.function = gip_headset_send_samples;
	hrtimer_init(&headset->start_audio_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	headset->start_audio_timer.function = gip_headset_start_audio;
#else
	hrtimer_setup(&headset->timer, gip_headset_send_samples,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	hrtimer_setup(&headset->start_audio_timer, gip_headset_start_audio,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);
#endif

	err = gip_enable_audio(client);
	if (err)
		return err;

	dev_set_drvdata(&client->dev, headset);

	/* a new format is rejected while one from an earlier probe is set */
	memset(&client->audio_config_in, 0, sizeof(client->audio_config_in));
	memset(&client->audio_config_out, 0, sizeof(client->audio_config_out));

	/* start audio configuration */
	schedule_delayed_work(&headset->work_config, 0);

	return 0;
}

static void gip_headset_remove(struct gip_client *client)
{
	struct gip_headset *headset = dev_get_drvdata(&client->dev);

	cancel_delayed_work_sync(&headset->work_config);
	cancel_delayed_work_sync(&headset->work_power_on);
	/* queues work_register, which starts the audio timer */
	hrtimer_cancel(&headset->start_audio_timer);
	cancel_work_sync(&headset->work_register);
	hrtimer_cancel(&headset->timer);
	gip_disable_audio(client);

	/*
	 * Don't wait for userspace to close the card: during system suspend
	 * the USB core disconnects the wired driver after userspace has been
	 * frozen, so it would never return.
	 */
	if (headset->card)
		snd_card_free_when_closed(headset->card);
}

static struct gip_driver gip_headset_driver = {
	.name = "xone-gip-headset",
	.class = "Windows.Xbox.Input.Headset",
	.ops = {
		.battery = gip_headset_op_battery,
		.authenticate = gip_headset_op_authenticate,
		.authenticated = gip_headset_op_authenticated,
		.audio_ready = gip_headset_op_audio_ready,
		.audio_volume = gip_headset_op_audio_volume,
		.audio_samples = gip_headset_op_audio_samples,
	},
	.probe = gip_headset_probe,
	.remove = gip_headset_remove,
};
module_gip_driver(gip_headset_driver);

MODULE_ALIAS("gip:Windows.Xbox.Input.Headset");
MODULE_AUTHOR("Severin von Wnuck-Lipinski <severinvonw@outlook.de>");
MODULE_DESCRIPTION("xone GIP headset driver");
MODULE_VERSION("#VERSION#");
MODULE_LICENSE("GPL");
