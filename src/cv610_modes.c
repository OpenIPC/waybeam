#include "cv610_modes.h"

#include <stdlib.h>
#include <strings.h>

/* ---- IMX662: 1920x1080, seven rates --------------------------------------
 *
 * All seven entries are hardware-verified on the IMX662 bring-up board.
 *
 * The clock column is the one that bites.  The sensor keeps whatever line
 * timing it was programmed with regardless of the MCLK it is actually fed,
 * so a mismatch is silent: frames simply arrive at fps * actual / expected
 * while /fps/live and /api/v1/modes both still report the nominal rate.
 * Measured 43.6 fps for the 60 fps mode when it ran on the 100 fps mode's
 * 27 MHz clock.  Only the 100 fps setup (every 27 MHz row) takes the sensor's 24 MHz
 * INCK profile overclocked to 27 MHz (INCK_SEL 0x04); the rest run 37.125 MHz.
 *
 * 95 fps is the 100 fps mode with a longer frame: the plugin takes its
 * 100 fps setup above 90 fps and cmos_fps_set() stretches VMAX, so it shares
 * that mode's clock, bit depth and readout.  It is for a 100 Hz VRR display,
 * where exactly 100 fps queues frames.  94 is the same stretch one step
 * further: measured on a 100 Hz FreeSync panel it is the fastest rate whose
 * every frame still gets its own refresh at 1080p.
 *
 * The fast 30 is that stretch to 30 fps, for a low bitrate that still needs
 * about 10 datagrams a frame.  It names the 100 fps setup (sns_mode 3), since
 * by rate alone the plugin would take its 30 fps setup: it reads a frame out
 * in about 9 ms instead of about 29.  Pinned only: an automatic 30 fps pick
 * still takes row 0.  Appended last: sensor.mode indices are config and must
 * not move. */
static const Cv610SensorMode g_imx662_modes[] = {
	{ 1920, 1080,  30, 12, 37125000u, "1080p30 RAW12", 0 },
	{ 1920, 1080,  60, 12, 37125000u, "1080p60 RAW12", 0 },
	{ 1920, 1080,  90, 10, 37125000u, "1080p90 RAW10", 0 },
	{ 1920, 1080, 100, 10, 27000000u, "1080p100 RAW10", 0 },
	{ 1920, 1080,  95, 10, 27000000u, "1080p95 RAW10", 0 },
	{ 1920, 1080,  94, 10, 27000000u, "1080p94 RAW10", 0 },
	/* 3: the plugin's IMX662_SENSOR_2M_100FPS_10BIT_LINEAR_MODE */
	{ 1920, 1080,  30, 10, 27000000u, "1080p30 RAW10 fast readout", 3 },
};

/* ---- IMX335: 2592x1944 and crops, five fixed modes -----------------------
 *
 * The plugin is OpenIPC/openhisilicon's sony_imx335 as the firmware image
 * installs it; nothing about it needs a workaround here.  These rows are the
 * fixed modes of its mode_tbl[], in the same order, at the rates #127 brought
 * them up at (binning can reach 76), and every one runs on 37.125 MHz.
 * pub.sns_mode stays 0 ("auto"): the plugin then picks its mode from the exact
 * capture size and a rate inside that mode's range, which keeps rows 0 and 3
 * (same size, 30 vs 40) and 0 and 4 (same rate, different size) apart.  Its
 * flexible window crop (mode 5) has no fixed size and is not listed.  The
 * plugin refuses vertical flip in the two crop windows and logs why; their
 * labels say so, since /api/v1/modes is where an operator reads them. */
static const Cv610SensorMode g_imx335_modes[] = {
	{ 2592, 1944, 30, 12, 37125000u, "2592x1944p30 RAW12", 0 },
	{ 1296,  972, 60, 10, 37125000u, "1296x972p60 RAW10 binned", 0 },
	{ 1920, 1080, 90, 10, 37125000u, "1080p90 RAW10 crop, no V-flip", 0 },
	{ 2592, 1944, 40, 10, 37125000u, "2592x1944p40 RAW10", 0 },
	{ 2592, 1520, 30, 10, 37125000u, "2592x1520p30 RAW10 crop, no V-flip", 0 },
};

/* ---- IMX335 on two CSI-2 lanes ------------------------------------------
 *
 * For a board that routes two of the sensor's data lanes.  The plugin never
 * picks its two-lane modes from size and rate -- the lane count is the
 * board's, not the picture's -- so each row names one (openhisilicon's
 * sony_imx335 modes 6 to 9).  Only 30 fps is a vendor setting; 45 fps and
 * the 2560x1440 window run the clock tree 6.25% fast.  Measurements and
 * limits: documentation/CV610_IMX335_2LANE_FPS_TESTS.md. */
static const Cv610SensorMode g_imx335_2l_modes[] = {
	{ 2592, 1944, 30, 10, 37125000u, "2592x1944p30 RAW10 2-lane", 6 },
	{ 2592, 1944, 40, 10, 37125000u, "2592x1944p40 RAW10 2-lane", 7 },
	{ 2592, 1944, 45, 10, 37125000u, "2592x1944p45 RAW10 2-lane", 8 },
	{ 2560, 1440, 60, 10, 37125000u,
	  "2560x1440p60 RAW10 2-lane window, no V-flip", 9 },
};

#define TABLE(t) (t), (sizeof(t) / sizeof((t)[0]))
#define LANES_4 { 0, 1, 2, 3 }

/* IMX662 is waybeam's own plugin, built from sensors/cv610/imx662 and kept
 * out of /usr/lib/sensors so an image's stock copy (which refuses 100 fps)
 * can never stand in for it.  IMX335 is the image's. */
static const Cv610Sensor g_sensors[] = {
	{ "imx662", "/usr/lib/cv610/libsns_imx662.so", "g_sns_imx662_obj", 662,
	  TABLE(g_imx662_modes), LANES_4 },
	{ "imx335", "/usr/lib/sensors/libsns_imx335.so", "g_sns_imx335_obj", 335,
	  TABLE(g_imx335_modes), LANES_4 },
	/* Lanes 0 and 2, not 0 and 1: where the measured board's data arrives,
	 * with PHY lanes 1 and 3 idle. */
	{ "imx335_2l", "/usr/lib/sensors/libsns_imx335.so", "g_sns_imx335_obj",
	  335, TABLE(g_imx335_2l_modes), { 0, 2, -1, -1 } },
};

const Cv610Sensor *cv610_sensor_find(const char *name)
{
	size_t i;

	if (name == NULL)
		return NULL;
	for (i = 0; i < sizeof(g_sensors) / sizeof(g_sensors[0]); ++i) {
		if (strcasecmp(name, g_sensors[i].name) == 0)
			return &g_sensors[i];
	}
	return NULL;
}

const Cv610Sensor *cv610_sensor_current(void)
{
	const Cv610Sensor *s = cv610_sensor_find(getenv("SENSOR"));

	return s ? s : &g_sensors[0];
}

/* VPSS scales, it does not invent detail: upscaling past the captured size
 * costs encoder bandwidth for no information.  Refuse it rather than let a
 * config quietly waste the link. */
#define CV610_OUT_ALIGN 8u
#define CV610_OUT_MIN   128u

/* Whether a mode captures at least the requested encode size, so VPSS can
 * produce it without upscaling.  An unset size (0x0) fits every mode. */
static int mode_fits(const Cv610SensorMode *m, uint32_t width,
	uint32_t height)
{
	return (width == 0 && height == 0) ||
		(m->width >= width && m->height >= height);
}

/* The rate rule over the modes that fit: exact rate (first row wins), else the
 * slowest mode still faster than the target -- never deliver fewer frames than
 * asked for while a mode can keep up -- else the fastest.  NULL when no mode
 * fits.  *pick_i receives the row. */
static const Cv610SensorMode *select_by_rate(const Cv610Sensor *sensor,
	uint32_t target_fps, uint32_t width, uint32_t height, size_t *pick_i)
{
	const Cv610SensorMode *pick = NULL;
	size_t i;

	for (i = 0; i < sensor->mode_count; ++i) {
		const Cv610SensorMode *m = &sensor->modes[i];

		if (mode_fits(m, width, height) && m->fps == target_fps) {
			*pick_i = i;
			return m;
		}
	}
	for (i = 0; i < sensor->mode_count; ++i) {
		const Cv610SensorMode *m = &sensor->modes[i];

		if (mode_fits(m, width, height) && m->fps > target_fps &&
			(pick == NULL || m->fps < pick->fps)) {
			pick = m;
			*pick_i = i;
		}
	}
	if (pick != NULL)
		return pick;
	/* Target above every mode that fits: clamp to the fastest. */
	for (i = 0; i < sensor->mode_count; ++i) {
		const Cv610SensorMode *m = &sensor->modes[i];

		if (mode_fits(m, width, height) &&
			(pick == NULL || m->fps > pick->fps)) {
			pick = m;
			*pick_i = i;
		}
	}
	return pick;
}

const Cv610SensorMode *cv610_mode_select(const Cv610Sensor *sensor,
	int forced_mode, uint32_t target_fps, uint32_t width, uint32_t height,
	int *out_index)
{
	const Cv610SensorMode *pick;
	size_t pick_i = 0;

	if (out_index)
		*out_index = -1;

	/* A forced index is the whole answer: it exists or the config is wrong.
	 * Parity with find_best_mode(), which fails bring-up rather than
	 * quietly running a mode the operator did not ask for. */
	if (forced_mode >= 0) {
		if ((size_t)forced_mode >= sensor->mode_count)
			return NULL;
		if (out_index)
			*out_index = forced_mode;
		return &sensor->modes[forced_mode];
	}
	/* Nothing to select against.  Rejecting rather than inventing a rate for
	 * a config that names none. */
	if (target_fps == 0)
		return NULL;

	pick = select_by_rate(sensor, target_fps, width, height, &pick_i);
	/* No mode captures the requested size: choose on rate alone and let
	 * cv610_mode_check_output() reject the size against that mode. */
	if (pick == NULL)
		pick = select_by_rate(sensor, target_fps, 0, 0, &pick_i);
	if (out_index)
		*out_index = (int)pick_i;
	return pick;
}

const char *cv610_mode_check_output(const Cv610SensorMode *mode,
	uint32_t width, uint32_t height)
{
	if (mode == NULL)
		return "no sensor mode selected";
	/* Only a fully unset geometry means "the mode's own size".  A half-set
	 * one (1920x0) is a typo, not a request, and must not be completed into
	 * something the caller did not ask for. */
	if (width == 0 && height == 0)
		return NULL;
	if (width == 0 || height == 0)
		return "CV610 video0.size needs both a width and a height";
	if (width % CV610_OUT_ALIGN != 0 || height % CV610_OUT_ALIGN != 0)
		return "CV610 video0.size must be a multiple of 8";
	if (width < CV610_OUT_MIN || height < CV610_OUT_MIN)
		return "CV610 video0.size must be at least 128x128";
	if (width > mode->width || height > mode->height)
		return "CV610 video0.size exceeds the sensor mode's capture size; "
			"lower video0.size, or select a larger mode (sensor.mode, "
			"or video0.fps when the mode is automatic)";
	return NULL;
}

void cv610_mode_resolve_output(const Cv610SensorMode *mode,
	uint32_t req_width, uint32_t req_height,
	uint32_t *out_width, uint32_t *out_height)
{
	uint32_t w = 0;
	uint32_t h = 0;

	if (mode != NULL) {
		int given = (req_width != 0 && req_height != 0);

		/* Auto is the capture, held to the alignment an explicit size
		 * must meet: IMX335's binned 1296x972 encodes as 1296x968. */
		w = given ? req_width : mode->width / CV610_OUT_ALIGN * CV610_OUT_ALIGN;
		h = given ? req_height : mode->height / CV610_OUT_ALIGN * CV610_OUT_ALIGN;
	}
	if (out_width)
		*out_width = w;
	if (out_height)
		*out_height = h;
}
