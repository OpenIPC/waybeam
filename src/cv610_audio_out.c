/* Speaker playback on CV610: the audio_out_hw_*() hooks on the vendor AO API.
 * Inner codec DAC, audio device 0, the same clock settings as the AI side in
 * cv610_audio.c (the two share one sample clock).
 *
 * hw_ctx is the capture state from cv610_audio_start(), used only as a flag.
 * Non-NULL: capture runs and owns the audio module -- its init, its exit and
 * the pre-clean that clears what a killed predecessor left.  NULL: nobody in
 * this process holds the module, so each clip brings it up and takes it down. */

#include "audio_out.h"
#include "cv610_audio.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "ot_common.h"
#include "ot_common_aio.h"
#include "ss_mpi_audio.h"

#define CV610_AO_DEV          0
#define CV610_AO_CHN          0
#define CV610_AO_SAMPLE_RATE  48000u
#define CV610_AO_POINT_NUM    960u    /* 20 ms, what audio_out.c writes */
#define CV610_AO_SEND_MS      1000
#define CV610_AO_DRAIN_MS     2000u
#define CV610_AO_DMA_MS       80u     /* /proc/umap/ao: cb_size 7680 bytes */

#define AO_CHECK(expr) do { \
	td_s32 ao_ret_ = (expr); \
	if (ao_ret_ != TD_SUCCESS) { \
		fprintf(stderr, "ERROR: %s=0x%x\n", #expr, ao_ret_); \
		goto fail; \
	} \
} while (0)

static int g_ao_dev_enabled;
static int g_ao_chn_enabled;
static int g_ao_owns_module;   /* this file did ss_mpi_audio_init() */

/* The AO device does not configure the codec.  Capture sets the codec's sample
 * rate when it runs; without capture nobody has, and /proc/umap/acodec shows
 * i2s1_fs unset while the device plays.  The codec may still be powering up
 * if the first clip comes right after boot, so this waits as capture does.
 * No soft reset here: the DAC defaults (0 dB, unmuted, powered) are what
 * playback wants. */
static int cv610_ao_codec_rate(void)
{
	int fd = open("/dev/acodec", O_RDWR | O_CLOEXEC);
	int ret;

	if (fd < 0) {
		fprintf(stderr, "ERROR: audio out: /dev/acodec: %s\n",
			strerror(errno));
		return -1;
	}
	ret = cv610_acodec_set_rate_48k(fd);
	close(fd);
	return ret;
}

int audio_out_hw_open(void *hw_ctx, uint32_t sample_rate, int volume_pct)
{
	ot_aio_attr attr = {
		.sample_rate = (ot_audio_sample_rate)CV610_AO_SAMPLE_RATE,
		.bit_width = OT_AUDIO_BIT_WIDTH_16,
		.work_mode = OT_AIO_MODE_I2S_MASTER,
		.snd_mode = OT_AUDIO_SOUND_MODE_MONO,
		.frame_num = 8,
		.point_num_per_frame = CV610_AO_POINT_NUM,
		.chn_cnt = 1,
		.clk_share = 1,
		.i2s_type = OT_AIO_I2STYPE_INNERCODEC,
	};
	td_s32 ret;

	if (sample_rate != CV610_AO_SAMPLE_RATE) {
		fprintf(stderr, "ERROR: CV610 audio out takes %u Hz only, got %u\n",
			CV610_AO_SAMPLE_RATE, sample_rate);
		return -1;
	}
	if (!hw_ctx) {
		AO_CHECK(ss_mpi_audio_init());
		g_ao_owns_module = 1;
	}
	ret = ss_mpi_ao_set_pub_attr(CV610_AO_DEV, &attr);
	if (ret == OT_ERR_AO_NOT_PERM && g_ao_owns_module) {
		/* A predecessor killed in the middle of a clip still holds the
		 * device.  Same cure as cv610_audio_preclean(), which does this for
		 * us when capture runs: a module exit/init pair from a process that
		 * has initialised. */
		(void)ss_mpi_audio_exit();
		AO_CHECK(ss_mpi_audio_init());
		(void)ss_mpi_ao_disable(CV610_AO_DEV);
		ret = ss_mpi_ao_set_pub_attr(CV610_AO_DEV, &attr);
		printf("  audio out pre-clean: set_pub_attr=0x%x\n", ret);
	}
	if (ret != TD_SUCCESS) {
		fprintf(stderr, "ERROR: ss_mpi_ao_set_pub_attr=0x%x\n", ret);
		goto fail;
	}
	AO_CHECK(ss_mpi_ao_enable(CV610_AO_DEV));
	g_ao_dev_enabled = 1;
	AO_CHECK(ss_mpi_ao_enable_chn(CV610_AO_DEV, CV610_AO_CHN));
	g_ao_chn_enabled = 1;
	if (g_ao_owns_module && cv610_ao_codec_rate() != 0)
		goto fail;
	/* 100 -> 0 dB, 50 -> -20 dB, 0 -> the SDK's floor (silent). */
	AO_CHECK(ss_mpi_ao_set_volume(CV610_AO_DEV,
		volume_pct <= 0 ? -121 : (volume_pct - 100) * 2 / 5));
	return 0;

fail:
	audio_out_hw_close(hw_ctx, 0);
	return -1;
}

int audio_out_hw_write(void *hw_ctx, const int16_t *pcm, size_t samples)
{
	ot_audio_frame frame = {
		.bit_width = OT_AUDIO_BIT_WIDTH_16,
		.snd_mode = OT_AUDIO_SOUND_MODE_MONO,
		.len = (td_u32)(samples * sizeof(pcm[0])),
	};
	td_s32 ret;

	frame.virt_addr[0] = (td_u8 *)(uintptr_t)pcm;
	ret = ss_mpi_ao_send_frame(CV610_AO_DEV, CV610_AO_CHN, &frame,
		CV610_AO_SEND_MS);
	if (ret != TD_SUCCESS) {
		fprintf(stderr, "ERROR: ss_mpi_ao_send_frame=0x%x\n", ret);
		return -1;
	}
	return 0;
}

void audio_out_hw_close(void *hw_ctx, int drain)
{
	ot_ao_chn_state state;
	td_u32 waited;

	if (g_ao_chn_enabled) {
		for (waited = 0; drain && waited < CV610_AO_DRAIN_MS; waited += 10) {
			if (ss_mpi_ao_query_chn_status(CV610_AO_DEV, CV610_AO_CHN,
					&state) != TD_SUCCESS || state.chn_busy_num == 0)
				break;
			usleep(10 * 1000);
		}
		/* A frame stops being busy when the driver copies it to the DMA
		 * ring, and closing drops what is still in there.  Let that play;
		 * the driver holds the last sample once it runs out. */
		if (drain)
			usleep(CV610_AO_DMA_MS * 1000u);
		(void)ss_mpi_ao_disable_chn(CV610_AO_DEV, CV610_AO_CHN);
	}
	if (g_ao_dev_enabled)
		(void)ss_mpi_ao_disable(CV610_AO_DEV);
	if (g_ao_owns_module)
		(void)ss_mpi_audio_exit();
	g_ao_chn_enabled = 0;
	g_ao_dev_enabled = 0;
	g_ao_owns_module = 0;
}
