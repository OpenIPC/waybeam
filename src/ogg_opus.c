/* Ogg Opus demuxer.  See include/ogg_opus.h. */

#include "ogg_opus.h"

#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

/* RFC 6716 caps a packet at 120 ms; 6 frames of 1275 bytes is the most that
 * holds.  A larger packet (only OpusTags with cover art, in practice) is
 * skipped over rather than buffered. */
#define OGG_OPUS_MAX_PACKET 7680u

#define OGG_FLAG_CONTINUED 0x01u
#define OGG_FLAG_BOS       0x02u
#define OGG_FLAG_EOS       0x04u

struct OggOpus {
	FILE *f;
	uint32_t serial;
	int have_serial;
	int eos;                 /* the current page is the last one */
	int64_t end_granule;
	uint8_t lacing[255];
	unsigned nsegs, seg;     /* segment table of the current page */
	uint8_t packet[OGG_OPUS_MAX_PACKET];
};

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
		((uint32_t)p[3] << 24);
}

/* Reads the next page header of our stream and its segment table; the body
 * is then read segment by segment.  Returns 1, 0 at end of file, -1 damaged. */
static int next_page(OggOpus *o)
{
	uint8_t h[27];

	for (;;) {
		uint32_t serial, body = 0;
		unsigned i;

		if (o->eos)
			return 0;
		if (fread(h, 1, sizeof(h), o->f) != sizeof(h))
			return 0;
		if (memcmp(h, "OggS", 4) != 0 || h[4] != 0)
			return -1;
		if (fread(o->lacing, 1, h[26], o->f) != h[26])
			return -1;
		serial = le32(h + 14);
		if (!o->have_serial) {
			if (!(h[5] & OGG_FLAG_BOS))
				return -1;
			o->serial = serial;
			o->have_serial = 1;
		}
		if (serial == o->serial) {
			o->nsegs = h[26];
			o->seg = 0;
			if (h[5] & OGG_FLAG_EOS) {
				o->eos = 1;
				o->end_granule = (int64_t)((uint64_t)le32(h + 6) |
					((uint64_t)le32(h + 10) << 32));
			}
			return 1;
		}
		/* Another logical stream multiplexed in: skip its body. */
		for (i = 0; i < h[26]; i++)
			body += o->lacing[i];
		if (fseeko(o->f, (off_t)body, SEEK_CUR) != 0)
			return -1;
	}
}

/* Reassembles the next packet into o->packet, across pages if needed.  *len
 * is its full length, which can exceed the buffer: only what fits is kept. */
static int next_packet(OggOpus *o, size_t *len)
{
	size_t got = 0;

	for (;;) {
		unsigned lace;

		if (o->seg == o->nsegs) {
			int rc = next_page(o);

			if (rc <= 0)
				return got ? -1 : rc;
			continue;
		}
		lace = o->lacing[o->seg++];
		if (got + lace <= sizeof(o->packet)) {
			if (fread(o->packet + got, 1, lace, o->f) != lace)
				return -1;
		} else if (fseeko(o->f, (off_t)lace, SEEK_CUR) != 0) {
			return -1;
		}
		got += lace;
		if (lace < 255) {
			*len = got;
			return 1;
		}
	}
}

const char *ogg_opus_open(FILE *f, OggOpus **out, OggOpusHead *head)
{
	OggOpus *o = calloc(1, sizeof(*o));
	const char *err = NULL;
	size_t len = 0;

	*out = NULL;
	if (!o)
		return "out of memory";
	o->f = f;
	o->end_granule = -1;
	if (next_packet(o, &len) != 1 || len < 19 ||
		memcmp(o->packet, "OpusHead", 8) != 0) {
		err = "not an Ogg Opus file";
	} else if ((o->packet[8] & 0xF0u) != 0) {
		err = "Ogg Opus version not supported";
	} else if (o->packet[9] < 1 || o->packet[9] > 2 || o->packet[18] != 0) {
		err = "Ogg Opus must be mono or stereo";
	} else {
		head->channels = o->packet[9];
		head->pre_skip = (uint16_t)(o->packet[10] | (o->packet[11] << 8));
		head->gain_q8 = (int16_t)(o->packet[16] | (o->packet[17] << 8));
		if (next_packet(o, &len) != 1 || len < 8 ||
			memcmp(o->packet, "OpusTags", 8) != 0)
			err = "Ogg Opus file has no tags header";
	}
	if (err) {
		free(o);
		return err;
	}
	*out = o;
	return NULL;
}

int ogg_opus_next(OggOpus *o, const uint8_t **data, size_t *len,
	int64_t *end_granule)
{
	int rc;

	do {
		rc = next_packet(o, len);
	} while (rc == 1 && *len == 0);   /* empty packets carry nothing */
	if (rc == 1 && *len > sizeof(o->packet))
		return -1;
	*data = o->packet;
	*end_granule = o->end_granule;
	return rc;
}

void ogg_opus_close(OggOpus *o)
{
	free(o);
}
