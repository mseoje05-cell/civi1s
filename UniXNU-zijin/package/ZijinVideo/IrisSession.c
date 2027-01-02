/* SPDX-License-Identifier: GPL-2.0-only */
/* IrisSession.h. The numbers are of linux's iris_hfi_gen1_defines.h and venus/hfi_helper.h, the sizes of iris_vpu_buffer.c. */
#include <libkern/libkern.h>
#include <string.h>
#include <sys/param.h>
#include "IrisSession.h"
#include "VideoHw.h"

enum {
	/* commands; the first words of all: bytes, type, session */
	SESSION_INIT = 0x10007, SESSION_END = 0x10008, SET_PROPERTY = 0x11001, SET_BUFFERS = 0x11002, LOAD_RESOURCES = 0x211001,
	START = 0x211002, STOP = 0x211003, EMPTY_BUFFER = 0x211004, FILL_BUFFER = 0x211005, FLUSH = 0x211008, RELEASE_BUFFERS = 0x21100b,
	RELEASE_RESOURCES = 0x21100c, CONTINUE = 0x21100d,
	/* messages; a session's: bytes, type, session, error */
	SESSION_INIT_DONE = 0x20006, SESSION_END_DONE = 0x20007, EVENT = 0x21001, LOAD_RESOURCES_DONE = 0x221001, START_DONE = 0x221002,
	STOP_DONE = 0x221003, FLUSH_DONE = 0x221006, EMPTY_BUFFER_DONE = 0x221007, FILL_BUFFER_DONE = 0x221008,
	RELEASE_RESOURCES_DONE = 0x22100a, RELEASE_BUFFERS_DONE = 0x22100c,
	/* properties */
	FRAME_SIZE = 0x1001, PLANE_ACTUAL_INFO = 0x1002, FORMAT = 0x1003, PROFILE_LEVEL = 0x1005, WORK_MODE = 0x1015, WORK_ROUTE = 0x1017,
	FRAME_RATE = 0x2001, CORES = 0x2002,
	BUFFER_COUNT = 0x201001, PLANE_CONSTRAINTS = 0x201002, BUFFER_SIZE = 0x20100c, BUFFER_REQUIREMENTS = 0x202001,
	INPUT_CROP = 0x700000e, MULTI_STREAM = 0x1003001, BIT_DEPTH = 0x1003007, PICTURE_STRUCTURE = 0x1003009, COLOUR = 0x100300a,
	OUTPUT_ORDER = 0x1203005, REFERENCE_COUNTS = 0x120300e, ENTROPY = 0x1204004,
	VENC_H264_ENTROPY = 0x2005002, VENC_H264_DEBLOCK = 0x2005003, VENC_RATE_CONTROL = 0x2005004, VENC_QP_RANGE_V2 = 0x2005009,
	VENC_H264_TRANSFORM_8X8 = 0x2005025,
	VENC_TARGET_BITRATE = 0x2006001, VENC_IDR_PERIOD = 0x2006002, VENC_INTRA_PERIOD = 0x2006003,
	VENC_REQUEST_SYNC_FRAME = 0x2006004, VENC_SYNC_FRAME_SEQ_HDR = 0x2006008,
	/* kinds of buffers; "output" is the firmware's references (decoder) or bitstream (encoder), "output 2" the client's pictures */
	INPUT = 1, OUTPUT = 2, OUTPUT2 = 3, PERSIST_ENC = 4, PERSIST = 5, BIN = 6, SCRATCH = 7, SCRATCH2 = 8,
	ENC_PERSIST_BYTES = 204800,
	RATE_CONTROL_VBR_CFR = 0x1000003,
	H264_PROFILE_BASELINE = 0x1, H264_PROFILE_MAIN = 0x2, H264_PROFILE_HIGH = 0x4, H264_LEVEL_51 = 0x8000,
	HEVC_PROFILE_MAIN = 0x1, HEVC_LEVEL_51 = 0x100,
	EVENT_SESSION_ERROR = 2, EVENT_SEQUENCE_CHANGED = 0x1000003,
	FLUSH_OUTPUT = 0x1000002, FLUSH_ALL = 0x1000004,
	FLAG_EOS = 1, FLAG_CORRUPT = 8, FLAG_DROPPED = 0x20000000,
	UNSUPPORTED_STREAM = 0x100d,
	MOST = 32,                              /* buffers of a kind (VIDEO_MAX_FRAME) */
	DRAIN_ADDRESS = 0xdeadb000,             /* the "buffer" of the end of a stream */
};

#define ROUND(x, a)     (((x) + (a) - 1) / (a) * (a))
#define BLOCKS(x, a)    (((x) + (a) - 1) / (a))
#define A256(x)         ROUND((uint32_t)(x), 256u)

/* ---- sizes (linux: iris_vpu_buffer.c, one pipe, with an output of its own for the pictures) --------------------------- */

static uint32_t
persist_bytes(enum iris_codec codec)
{
	return codec == IrisH264 ? A256(512 * 288 + 3328 * 66 + 32 * 4096) :
	    A256(1024 * 100 + 48 * 3072 + (128 * 32 + 1) * 4 + 32 * 4096 + 32 * 768);   /* (the last: venus asks for it) */
}

static uint32_t
bin_bytes(enum iris_codec codec, uint32_t w, uint32_t h)
{
	uint32_t yuv = MAX(ROUND(w, 16) * ROUND(h, 16), 1280u * 736) * 3 / 2;

	return codec == IrisH264 ? A256(yuv) + A256(yuv * 3) : 2 * A256(yuv * 2);
}

/* the lines above and beside a picture's part in work, then those of the linear output's */
static uint32_t
line_bytes(enum iris_codec codec, uint32_t w, uint32_t h)
{
	uint32_t mbw = BLOCKS(w, 16), mbh = BLOCKS(h, 16), bytes, top, side;

	if (codec == IrisH264) {
		bytes = A256(640 * ROUND(w, 16) * 3) + A256(64 * mbw) + A256(64 * mbh) + A256(16 * mbw) + A256(16 * mbh) +
		    A256(384 * mbw) + A256(mbw << 7) + A256(ROUND(h, 16) * 32) * 2;
	} else {
		bytes = A256(640 * (ROUND(w, 64) + 8) * 2) + A256(64 * ROUND(w, 64) / 16) + A256(64 * ROUND(h, 64) / 16) +
		    A256((h + 63) / 8 * 16) + A256(64 / 8 * 16 * mbw) + A256(384 * mbw) + A256(BLOCKS(w, 64) * 128) +
		    A256(BLOCKS(h, 64) * 128) + A256(ROUND(h, 16) * 32) * 4;
	}
	bytes += A256(BLOCKS(w, 64) * BLOCKS(h, 64) * 128);
	top = MAX(A256(BLOCKS(w, 32) * 256) + 31 * 256, 32 * ROUND(h, 8));
	side = ROUND(ROUND(h, 8) / 2 * 64, 32);
	return A256(A256(bytes) + 2 * top + 2 * side);
}

int zijin_video_pictures = 20;                  /* for how many pictures the firmware keeps motion vectors (USB: video STEP DIRECT PICTURES) */

/* the motion vectors of those pictures, the commands of one, the lines */
static uint32_t
scratch_bytes(enum iris_codec codec, uint32_t w, uint32_t h)
{
	uint32_t mbw = BLOCKS(w, 16), mbh = BLOCKS(h, 16), vectors, commands, zeroes, blocks;

	if (codec == IrisH264) {
		zeroes = ROUND(ROUND(ROUND(mbw * 4, 16) * ((mbh + 1) / 2), 64) * 2, 512);
		vectors = ROUND(ROUND((mbw << 7) * ((mbh + 1) / 2), 64) * 2, 512) + zeroes + 256 * 2;
		blocks = MIN(BLOCKS(ROUND(h, 32), 16) * 48, 1800u);
		commands = A256(blocks * 128) + A256(MIN(blocks * 512, 1u << 20)) + A256(32 * 2048);
	} else {
		vectors = ROUND((mbw * mbh) << 8, 512);
		blocks = ROUND(w, 64) / 16 * (ROUND(h, 64) / 16);
		commands = MIN(blocks * 32, 3601u);     /* (venus; linux's iris asks for a third of it, which this firmware refuses) */
		commands = A256(2 * commands * 64) + A256(MIN(2 * ROUND(commands, 4) * 256, 1u << 20)) + A256(32 * 20 * 22 * 4) +
		    A256(4 * blocks) + A256(32 * 2048) + 4096;
	}
	return vectors * (uint32_t)zijin_video_pictures + 512 + A256(commands) + line_bytes(codec, w, h);
}

/* (w and h the aligned ones: 128, 32) */
static uint32_t
picture_bytes(uint32_t w, uint32_t h, bool ten)
{
	w <<= ten;
	return ROUND(w * h + w * ROUND((h + 1) / 2, 16), 4096);
}

/* linux: iris_yuv_buffer_size_qc08c(): each plane compressed, with a table of its blocks; venus, get_framesize_raw_yuv420_tp10_ubwc() */
static uint32_t
reference_bytes(uint32_t w, uint32_t h, bool ten)
{
	if (ten) {
		uint32_t row = ROUND(w * 4 / 3, 256);

		return ROUND(row * ROUND(h, 16), 4096) + ROUND(row * ROUND(h / 2, 16), 4096) +
		    ROUND(ROUND(BLOCKS(w, 48), 64) * ROUND(BLOCKS(h, 4), 16), 4096) +
		    ROUND(ROUND(BLOCKS(w / 2, 24), 64) * ROUND(BLOCKS(h / 2, 4), 16), 4096) + ROUND(MAX(24576u, row * 48), 4096);
	}
	return ROUND(ROUND(BLOCKS(w, 32), 64) * ROUND(BLOCKS(h, 8), 16), 4096) + ROUND(w * h, 4096) +
	    ROUND(ROUND(BLOCKS(w / 2, 16), 64) * ROUND(BLOCKS(h / 2, 8), 16), 4096) + ROUND(w * ROUND(h / 2, 32), 4096);
}

/* ---- encoder sizes (linux: iris_vpu_buffer.c & venus/hfi_plat_bufs_v6.c, one pipe, STAGE_2, 8-bit, 1 ref) --------------- */

uint32_t
iris_enc_input_bytes(uint32_t w, uint32_t h)
{
	uint32_t stride = ROUND(w, 128u), y = ROUND(h, 32u), uv = ROUND((h + 1) / 2, 16u);

	return ROUND(stride * y + stride * uv, 4096u);
}

static uint32_t
enc_bitstream_bytes(uint32_t w, uint32_t h)
{
	uint32_t mbs = ROUND(ROUND(w, 32u), 16u) * ROUND(ROUND(h, 32u), 16u) / 256u;
	uint32_t size = w * h * 3u;

	if (mbs < 3600u) {
		size <<= 1;
	} else if (mbs <= 36864u) {
		size >>= 2;
	} else {
		size >>= 3;
	}
	return ROUND(size * 5u / 4u, 4096u);
}

uint32_t
iris_enc_output_bytes(uint32_t w, uint32_t h)
{
	return MAX(enc_bitstream_bytes(w, h), 512u * 1024u);
}

static uint32_t
enc_bin_bytes(uint32_t w, uint32_t h)
{
	uint32_t bitstream = A256(enc_bitstream_bytes(w, h));
	uint32_t bitbin = A256(bitstream * 17u / 10u);
	uint32_t sao = 64u * (((w + 32u) * (h + 32u)) >> 10) + 384u;

	return A256(sao + bitbin) * 3u + 512u;
}

static uint32_t
enc_scratch1_bytes(enum iris_codec codec, uint32_t w, uint32_t h)
{
	bool h265 = codec == IrisHevc;
	uint32_t lcu = h265 ? 32u : 16u;
	uint32_t wlcu = BLOCKS(w, lcu), hlcu = BLOCKS(h, lcu), nlcu = wlcu * hlcu;
	uint32_t wc = wlcu * lcu, hc = hlcu * lcu;
	uint32_t num_lcu_mb = (hc / lcu) * ((wc + lcu * 8u) / lcu);
	uint32_t line_ctrl = A256(wc), line_ctrl2 = A256(wc);
	uint32_t line_data = A256(8u * wc + 1024u) + 2u * A256((8u * wc + 1024u) >> 1);
	uint32_t left_ctrl = A256(h265 ? (hc + 32u) / 32u * 64u : (hc + 15u) / 16u * 80u);
	uint32_t left_recon = A256(2u * hc + 256u);
	uint32_t top_fe = A256(h265 ? 64u * (wc >> 5) : 256u + 16u * (wc >> 4));
	uint32_t left_fe = A256(256u + 64u * (hc >> 4));
	uint32_t left_meta_y = A256(256u + 64u * (hc / 64u));
	uint32_t left_meta_uv = A256(256u + 64u * (hc / 32u));
	uint32_t line_recon = A256(2u * wc);
	uint32_t slice_cmd = A256(20480u), sps_pps_hdr = 2048u + 4096u;
	uint32_t col_mv = A256(h265 ? 16u * ((nlcu << 2) + 32u) : 48u * (nlcu + 32u)) * 2u;
	uint32_t colrc = A256(((wlcu + 7u) >> 3) * 32u * hlcu) * 6u;
	uint32_t framerc = ROUND((h265 ? 256u + 16u * (14u + (((hc >> 5) + 7u) >> 3)) :
	    256u + 16u * (14u + (((hc >> 4) + 7u) >> 3))) * 6u, 512u) * 6u;
	uint32_t lcubitcnt = A256(256u + 4u * nlcu);
	uint32_t lcubitmap = A256(256u + (nlcu >> 3));
	uint32_t line_sde = A256(256u + 16u * (wc >> 4));
	uint32_t se_stats = wc * hc > 4096u * 2160u ? 0u :
	    wc * hc > 1920u * 1088u ? A256(160u * nlcu + 512u) * 2u : A256(1024u * nlcu + 512u) * 2u;
	uint32_t bse_slice_cmd = (((8192u << 2) + 7u) & ~7u) * 6u;
	uint32_t bse_reg = (((512u << 3) + 7u) & ~7u) * 4u;
	uint32_t vpp_reg = (((2048u << 3) + 31u) & ~31u) * 10u;
	uint32_t lambda_lut = 256u * 11u;
	uint32_t override_buf = A256(16u * ((num_lcu_mb + 7u) >> 3)) * 2u;
	uint32_t ir_buf = (((nlcu << 1) + 7u) & ~7u) * 3u;
	uint32_t vpss_line = ((((MAX(wc, hc) + 3u) >> 2) << 5) + 256u) * 16u + (((8192u >> 2) << 5) + 64u);
	uint32_t top_sao = A256(16u * (wc >> 5));
	uint32_t slice_info = A256(256u + (nlcu << 4));

	return line_ctrl + line_data + line_ctrl2 + left_ctrl + vpss_line + col_mv + top_fe + left_fe + line_recon + left_recon +
	    left_meta_y + left_meta_uv + colrc + framerc + lcubitcnt + lcubitmap + line_sde + top_sao + override_buf + bse_reg +
	    vpp_reg + sps_pps_hdr + slice_cmd + bse_slice_cmd + ir_buf + slice_info + lambda_lut + se_stats + 1024u;
}

static uint32_t
enc_scratch2_bytes(uint32_t w, uint32_t h)
{
	uint32_t ah = ROUND(h, 32u), ch = ROUND(h >> 1, 32u), aw = ROUND(w, 128u);
	uint32_t ms = ROUND(BLOCKS(w, 32u), 64u), mh = ROUND(BLOCKS(h, 8u), 16u);
	uint32_t meta = ROUND(ms * mh, 4096u);

	return ((ah + ch) * aw + 2u * meta) * 4u + 4096u;
}

/* ---- commands ---------------------------------------------------------------------------------------------------------- */

static bool
send(struct iris_session *s, uint32_t type, const uint32_t *words, uint32_t count)
{
	uint32_t packet[32] = { (3 + count) * 4, type, s->id };

	memcpy(packet + 3, words, count * 4);
	return iris_device_send(packet) == 0;
}
#define SEND(s, type, ...)      send(s, type, (const uint32_t[]){ __VA_ARGS__ }, sizeof((uint32_t[]){ __VA_ARGS__ }) / 4)
#define PROPERTY(s, id, ...)    SEND(s, SET_PROPERTY, 1, id, __VA_ARGS__)

static bool
answer(struct iris_session *s, bool sent)
{
	return sent && iris_device_wait(&s->answered) && !s->refused;
}
#define ASK(s, type, ...)       ((s)->answered = (s)->refused = false, answer(s, SEND(s, type, __VA_ARGS__)))
#define ASK_PLAIN(s, type)      ((s)->answered = (s)->refused = false, answer(s, send(s, type, &(s)->id, 0)))

static bool
flush(struct iris_session *s, uint32_t what)
{
	if (!SEND(s, FLUSH, what)) {
		return false;
	}
	s->flushes++;
	return true;
}

static bool
flushed(struct iris_session *s)
{
	while (s->flushes != 0) {
		s->answered = false;
		if (!iris_device_wait(&s->answered)) {
			return false;
		}
	}
	return true;
}

/* Memory of the firmware's own, for as long as the session; more than before: taken back first. */
static bool
internal(struct iris_session *s, struct iris_memory *memory, uint32_t kind, uint32_t bytes)
{
	if (memory->handle != NULL) {
		if (!ASK(s, RELEASE_BUFFERS, kind, memory->bytes, 0, 1, 1, memory->address)) {
			return false;
		}
		if (memory->bytes < bytes) {
			iris_device_memory_free(memory->handle);
			memory->handle = NULL;
		}
	}
	if (memory->handle == NULL) {
		memory->bytes = bytes;
		memory->handle = kind == PERSIST_ENC ? video_persist_alloc(bytes, &memory->address) :
		    iris_device_memory(bytes, &memory->address);
	}
	return memory->handle != NULL && SEND(s, SET_BUFFERS, kind, memory->bytes, 0, memory->bytes, 1, memory->address);
}

/* What the firmware is to know before input, and again with the stream's own size (linux: sm8250_vdec_input_config_params). */
static bool
configure(struct iris_session *s, bool first)
{
	uint32_t w = ROUND(s->width, 128), h = ROUND(s->height, 32), pictures = s->known ? s->stream.output_count : 4;
	bool ten = s->known && s->stream.ten_bit;

	return (!first || !s->decode_order || PROPERTY(s, OUTPUT_ORDER, 0x1000002)) &&
	    (!first || PROPERTY(s, CORES, 1)) &&
	    PROPERTY(s, FORMAT, OUTPUT, ten ? 0xc002 : 0x8002) &&      /* NV12, compressed and linear; three samples in a word, and P010 */
	    PROPERTY(s, FORMAT, OUTPUT2, ten ? 0x4003 : 0x02) &&
	    PROPERTY(s, PLANE_CONSTRAINTS, OUTPUT2, 2, 128, 8192, 32, 256, 128, 8192, 16, 256) &&
	    PROPERTY(s, BUFFER_COUNT, INPUT, MOST, MOST) && PROPERTY(s, BUFFER_COUNT, OUTPUT, zijin_video_pictures, zijin_video_pictures) &&
	    PROPERTY(s, BUFFER_COUNT, OUTPUT2, pictures, pictures) &&
	    PROPERTY(s, MULTI_STREAM, OUTPUT, 0) && PROPERTY(s, MULTI_STREAM, OUTPUT2, 1) &&
	    (!first || PROPERTY(s, FRAME_SIZE, INPUT, s->width, s->height)) && PROPERTY(s, FRAME_SIZE, OUTPUT2, w, h) &&
	    PROPERTY(s, BUFFER_SIZE, OUTPUT, reference_bytes(w, h, ten)) && PROPERTY(s, BUFFER_SIZE, OUTPUT2, picture_bytes(w, h, ten)) &&
	    PROPERTY(s, WORK_ROUTE, 1) &&
	    /* venus: one stage for little pictures, two otherwise */
	    PROPERTY(s, WORK_MODE, BLOCKS(s->width, 16) * BLOCKS(s->height, 16) <= 80 * 46 ? 1 : 2);
}

int
iris_session_open(struct iris_session *s, uint32_t id, enum iris_codec codec, uint32_t width, uint32_t height)
{
	bzero(s, sizeof(*s));
	s->id = id;
	s->codec = codec;
	s->width = ROUND(width, codec == IrisH264 ? 16 : 32);
	s->height = ROUND(height, codec == IrisH264 ? 16 : 32);
	s->state = IrisOpen;
	if (!ASK(s, SESSION_INIT, 2, codec == IrisH264 ? 0x2 : 0x2000)) {
		s->state = IrisClosed;
		return -1;
	}
	return 0;
}

int
iris_session_open_encoder(struct iris_session *s, uint32_t id, enum iris_codec codec, uint32_t width, uint32_t height)
{
	bzero(s, sizeof(*s));
	s->id = id;
	s->codec = codec;
	s->encoder = true;
	s->width = ROUND(width, 2u);
	s->height = ROUND(height, 2u);
	s->stride = ROUND(s->width, 128u);
	s->scanline = ROUND(s->height, 32u);
	s->enc_input_bytes = iris_enc_input_bytes(s->width, s->height);
	s->enc_output_bytes = iris_enc_output_bytes(s->width, s->height);
	s->bitrate = 8000000u;
	s->fps = 30u;
	s->gop_size = 60u;
	s->profile = codec == IrisH264 ? H264_PROFILE_HIGH : HEVC_PROFILE_MAIN;
	s->level = codec == IrisH264 ? H264_LEVEL_51 : HEVC_LEVEL_51;
	s->cabac = true;
	s->state = IrisOpen;
	if (!ASK(s, SESSION_INIT, 1 /* HFI_SESSION_TYPE_ENC */, codec == IrisH264 ? 0x2 : 0x2000)) {
		s->state = IrisClosed;
		return -1;
	}
	return 0;
}

static bool
configure_encoder(struct iris_session *s)
{
	uint32_t fps = s->fps ? MIN(MAX(s->fps, 1u), 120u) : 30u;
	uint32_t bitrate = s->bitrate ? MIN(MAX(s->bitrate, 64000u), 100000000u) : 8000000u;
	uint32_t pframes = s->gop_size > 0 ? s->gop_size - 1u : 59u;
	uint32_t profile = s->profile ? s->profile : (s->codec == IrisH264 ? H264_PROFILE_HIGH : HEVC_PROFILE_MAIN);
	uint32_t level = s->level ? s->level : (s->codec == IrisH264 ? H264_LEVEL_51 : HEVC_LEVEL_51);
	bool cabac = s->cabac && profile != H264_PROFILE_BASELINE;
	uint32_t min_qp = 10u | (10u << 8) | (10u << 16);
	uint32_t max_qp = 51u | (51u << 8) | (51u << 16);

	if (!PROPERTY(s, CORES, 1) ||
	    !PROPERTY(s, WORK_ROUTE, 1) ||
	    !PROPERTY(s, WORK_MODE, 2) ||
	    !PROPERTY(s, FRAME_RATE, OUTPUT, fps << 16) ||
	    !PROPERTY(s, PLANE_ACTUAL_INFO, INPUT, 2, s->stride, s->scanline, s->stride, s->scanline / 2u) ||
	    !PROPERTY(s, FRAME_SIZE, INPUT, s->width, s->height) ||
	    !PROPERTY(s, FRAME_SIZE, OUTPUT, s->width, s->height) ||
	    !PROPERTY(s, FORMAT, INPUT, 0x02 /* NV12 */) ||
	    !PROPERTY(s, BUFFER_COUNT, INPUT, MOST, MOST) ||
	    !PROPERTY(s, BUFFER_COUNT, OUTPUT, MOST, MOST) ||
	    !PROPERTY(s, PROFILE_LEVEL, profile, level) ||
	    !PROPERTY(s, VENC_SYNC_FRAME_SEQ_HDR, 1) ||
	    !PROPERTY(s, VENC_RATE_CONTROL, RATE_CONTROL_VBR_CFR) ||
	    !PROPERTY(s, VENC_TARGET_BITRATE, bitrate, 0) ||
	    !PROPERTY(s, VENC_INTRA_PERIOD, pframes, 0) ||
	    !PROPERTY(s, VENC_IDR_PERIOD, 1) ||
	    !PROPERTY(s, VENC_QP_RANGE_V2, min_qp, 0xffu, 7u, 0u, 0u, 0u, max_qp, 0xffu, 7u, 0u, 0u, 0u, 0u, 0u, 0u, 0u)) {
		return false;
	}
	if (s->codec == IrisH264) {
		if (!PROPERTY(s, VENC_H264_ENTROPY, cabac ? 2u : 1u, cabac ? 1u : 0u) ||
		    !PROPERTY(s, VENC_H264_DEBLOCK, 3u, 0u, 0u) ||
		    !PROPERTY(s, VENC_H264_TRANSFORM_8X8, profile == H264_PROFILE_HIGH ? 1u : 0u)) {
			return false;
		}
	}
	return true;
}

int
iris_session_start_encoder(struct iris_session *s)
{
	if (!s->encoder || s->state != IrisOpen || !configure_encoder(s) ||
	    !internal(s, &s->persist, PERSIST_ENC, ENC_PERSIST_BYTES) ||
	    !internal(s, &s->bin, BIN, enc_bin_bytes(s->width, s->height)) ||
	    !internal(s, &s->scratch, SCRATCH, enc_scratch1_bytes(s->codec, s->width, s->height)) ||
	    !internal(s, &s->scratch2, SCRATCH2, enc_scratch2_bytes(s->width, s->height))) {
		return -1;
	}
	printf("video: enc session %u (%s %ux%u stride %u x %u): persist %#x(%u) bin %#x(%u) s1 %#x(%u) s2 %#x(%u)\n",
	    s->id, s->codec == IrisHevc ? "HEVC" : "H264", s->width, s->height, s->stride, s->scanline,
	    s->persist.address, s->persist.bytes, s->bin.address, s->bin.bytes,
	    s->scratch.address, s->scratch.bytes, s->scratch2.address, s->scratch2.bytes);
	s->loaded = true;
	if (!ASK_PLAIN(s, LOAD_RESOURCES) || !ASK_PLAIN(s, START)) {
		return -1;
	}
	s->state = IrisStreaming;
	return 0;
}

int
iris_session_enc_set_bitrate(struct iris_session *s, uint32_t bitrate)
{
	s->bitrate = MIN(MAX(bitrate, 64000u), 100000000u);
	if (!s->encoder || s->state != IrisStreaming || s->failed) {
		return 0;
	}
	return PROPERTY(s, VENC_TARGET_BITRATE, s->bitrate, 0) ? 0 : -1;
}

int
iris_session_enc_request_sync(struct iris_session *s)
{
	if (!s->encoder || s->state != IrisStreaming || s->failed) {
		return 0;
	}
	return SEND(s, SET_PROPERTY, 1, VENC_REQUEST_SYNC_FRAME) ? 0 : -1;
}

int
iris_session_start_input(struct iris_session *s)
{
	if (s->state != IrisOpen || !configure(s, true) || !internal(s, &s->persist, PERSIST, persist_bytes(s->codec)) ||
	    !internal(s, &s->bin, BIN, bin_bytes(s->codec, s->width, s->height)) ||
	    !internal(s, &s->scratch, SCRATCH, scratch_bytes(s->codec, s->width, s->height))) {
		return -1;
	}
	s->loaded = true;
	if (!ASK_PLAIN(s, LOAD_RESOURCES) || !ASK_PLAIN(s, START)) {
		return -1;
	}
	s->state = IrisInput;
	return 0;
}

static bool
reference_give(struct iris_session *s, uint32_t i)
{
	return s->with_firmware[i] = SEND(s, FILL_BUFFER, 0, 0, s->reference[i].bytes, 0, i, s->reference[i].address, 0, 0);
}

int
iris_session_start_output(struct iris_session *s)
{
	if (s->state != IrisInput || !s->known || !configure(s, false) ||
	    !internal(s, &s->bin, BIN, bin_bytes(s->codec, s->width, s->height)) ||
	    !internal(s, &s->scratch, SCRATCH, scratch_bytes(s->codec, s->width, s->height))) {
		return -1;
	}
	for (uint32_t i = 0; i < s->stream.output_count; i++) {
		struct iris_memory *memory = &s->reference[i];

		memory->bytes = reference_bytes(s->stream.output_width, s->stream.output_height, s->stream.ten_bit);
		memory->handle = iris_device_memory(memory->bytes, &memory->address);
		if (memory->handle == NULL) {
			return -1;
		}
	}
	if (!send(s, CONTINUE, &s->id, 0)) {
		return -1;
	}
	s->state = IrisStreaming;
	for (uint32_t i = 0; i < s->stream.output_count; i++) {
		if (!reference_give(s, i)) {
			return -1;
		}
	}
	return 0;
}

int
iris_session_queue_input(struct iris_session *s, uint32_t index, uint32_t address, uint32_t bytes, uint64_t timestamp)
{
	if (s->encoder) {
		return SEND(s, EMPTY_BUFFER, 0, (uint32_t)(timestamp >> 32), (uint32_t)timestamp, 0, 0, 0,
		    s->enc_input_bytes, bytes, 0, index, address, 0, 0) ? 0 : -1;
	}
	return SEND(s, EMPTY_BUFFER, (uint32_t)(timestamp >> 32), (uint32_t)timestamp, 0, 0, 0, 0, IrisInputBytes, bytes, index, address, 0, 0) ?
	       0 : -1;
}

int
iris_session_queue_output(struct iris_session *s, uint32_t index, uint32_t address)
{
	if (s->encoder) {
		return SEND(s, FILL_BUFFER, 0, 0, s->enc_output_bytes, 0, index, address, 0, 0) ? 0 : -1;
	}
	return SEND(s, FILL_BUFFER, 1, 0, s->stream.output_bytes, 0, index, address, 0, 0) ? 0 : -1;
}

int
iris_session_drain(struct iris_session *s)
{
	s->draining = true;
	s->last_given = false;
	if (s->encoder) {
		return SEND(s, EMPTY_BUFFER, 0, 0, 0, FLAG_EOS, 0, 0, 0, 0, 0, 0, DRAIN_ADDRESS, 0, 0) ? 0 : -1;
	}
	return SEND(s, EMPTY_BUFFER, 0, 0, FLAG_EOS, 0, 0, 0, 0, 0, 0, DRAIN_ADDRESS, 0, 0) ? 0 : -1;
}

/* This firmware has no command for it: it goes on with the next input, given back the buffers the drain's end flushed out. */
int
iris_session_resume(struct iris_session *s)
{
	if (!flushed(s)) {
		return -1;
	}
	s->paused = s->draining = false;
	if (s->encoder) {
		return 0;
	}
	for (uint32_t i = 0; i < MOST; i++) {
		if (s->reference[i].handle != NULL && !s->with_firmware[i] && !reference_give(s, i)) {
			return -1;
		}
	}
	return 0;
}

void
iris_session_stop(struct iris_session *s)
{
	bool fine = true;

	s->paused = true;
	if (!s->encoder && s->state == IrisStreaming && !s->failed) {
		fine = flush(s, FLUSH_ALL) && flushed(s);
	} else if (s->flushes != 0 && !s->failed) {
		fine = flushed(s);
	}
	if (s->loaded) {
		s->loaded = false;
		fine = ASK_PLAIN(s, STOP) && fine;
		fine = ASK_PLAIN(s, RELEASE_RESOURCES) && fine;
	}
	if (s->state != IrisClosed) {
		s->state = IrisStopped;
	}
	if (!fine) {
		printf("video: session %u did not stop as it should\n", s->id);
	}
}

void
iris_session_close(struct iris_session *s)
{
	if (s->state == IrisClosed) {
		return;
	}
	iris_session_stop(s);
	s->answered = false;
	if (send(s, SESSION_END, &s->id, 0) && !iris_device_wait(&s->answered)) {
		iris_device_failed("a session does not end");
	}
	s->state = IrisClosed;
	if (s->encoder) {
		video_persist_free(s->persist.handle);
	} else {
		iris_device_memory_free(s->persist.handle);
	}
	iris_device_memory_free(s->bin.handle);
	iris_device_memory_free(s->scratch.handle);
	iris_device_memory_free(s->scratch2.handle);
	for (uint32_t i = 0; i < MOST; i++) {
		iris_device_memory_free(s->reference[i].handle);
	}
}

void
iris_session_fail(struct iris_session *s, const char *why, uint32_t error)
{
	if (!s->failed) {
		s->failed = true;
		printf("video: session %u: %s (%#x)\n", s->id, why, error);
		iris_session_failed(s);
	}
}

/* ---- messages ----------------------------------------------------------------------------------------------------------- */

/* What the firmware found in the stream: `count' properties, each its number and its words. */
static void
sequence_changed(struct iris_session *s, const uint32_t *at, const uint32_t *end, uint32_t count)
{
	static const struct { uint32_t id, words; } known[] = {
		{ FRAME_SIZE, 3 }, { PROFILE_LEVEL, 2 }, { BIT_DEPTH, 2 }, { PICTURE_STRUCTURE, 1 }, { COLOUR, 1 }, { ENTROPY, 1 },
		{ BUFFER_REQUIREMENTS, 8 }, { INPUT_CROP, 7 }, { REFERENCE_COUNTS, 5 },
	};
	struct iris_stream now = { .supported = true };

	for (; count != 0 && at < end; count--) {
		const uint32_t *v = at + 1;
		uint32_t words = 0;

		for (uint32_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
			words = known[i].id == at[0] ? known[i].words : words;
		}
		if (words == 0 || v + words > end) {
			printf("video: session %u: property %#x of the stream is not known\n", s->id, at[0]);
			break;
		}
		switch (at[0]) {
		case FRAME_SIZE:
			now.coded_width = v[1];
			now.coded_height = v[2];
			break;
		case BIT_DEPTH:
			now.ten_bit = v[1] == 0x20002;          /* (the luma's and the chroma's, more than 8) */
			now.supported = now.supported && (v[1] == 0 || (now.ten_bit && s->codec == IrisHevc));
			break;
		case PICTURE_STRUCTURE:
			now.supported = now.supported && v[0] != 0;     /* progressive */
			break;
		case BUFFER_REQUIREMENTS:
			now.output_count = v[4];
			break;
		case REFERENCE_COUNTS:
			now.output_count = v[4];
			break;
		case INPUT_CROP:
			now.left = v[3];
			now.top = v[4];
			now.width = v[5];
			now.height = v[6];
			break;
		}
		at = v + words;
	}
	if (now.coded_width == 0 || now.coded_height == 0 || now.coded_width > 4096 || now.coded_height > 4096) {
		iris_session_fail(s, "a stream of no size", now.coded_width << 16 | (now.coded_height & 0xffff));
		return;
	}
	if (now.width == 0 || now.height == 0) {
		now.width = now.coded_width;
		now.height = now.coded_height;
	}
	now.output_count = now.output_count == 0 ? 4 : MIN(now.output_count, MOST);
	zijin_video_pictures = MAX(zijin_video_pictures, (int)now.output_count);
	now.output_width = ROUND(now.coded_width, 128);
	now.output_height = ROUND(now.coded_height, 32);
	now.output_bytes = picture_bytes(now.output_width, now.output_height, now.ten_bit);
	if (s->known) {
		/* The client starts another session at the stream's next key frame, of the new size. */
		iris_session_fail(s, "the stream changes", now.coded_width << 16 | now.coded_height);
		return;
	}
	s->known = true;
	s->stream = now;
	s->width = now.coded_width;
	s->height = now.coded_height;
	printf("video: session %u: %ux%u (seen %ux%u at %u, %u), %u pictures, %u bits%s\n", s->id, s->width, s->height, now.width,
	    now.height, now.left, now.top, now.output_count, now.ten_bit ? 10 : 8, now.supported ? "" : ": not for this decoder");
	iris_stream_known(s);
}

static void
event(struct iris_session *s, const uint32_t *m, uint32_t words)
{
	if (words < 6) {
		return;
	}
	if (m[3] == EVENT_SEQUENCE_CHANGED) {
		sequence_changed(s, m + 6, m + words, m[5]);
	} else if (m[3] == EVENT_SESSION_ERROR && m[4] != 0x1008 && m[4] != 0x1010 && m[4] != 0x1012 && m[4] != 0x1013) {
		if (m[5] != 0) {
			printf("video: session %u: command %#x failed with %#x\n", s->id, m[5], m[4]);
		}
		iris_session_fail(s, "the firmware's error", m[4]);
	}
}

/* Decoder (uncompressed plane0): 3 stream, 5 error, 6..7 time, 8 flags, 13 bytes, 21 index, 22 picture type.
 * Encoder (compressed): 3..4 time, 5 error, 6 flags, 10 offset, 12 bytes, 14 index, 15 picture type. */
static void
filled(struct iris_session *s, const uint32_t *m, uint32_t words)
{
	struct iris_frame frame = { 0 };

	if (s->encoder) {
		if (words < 18 || m[14] >= MOST) {
			return;
		}
		if ((m[6] & FLAG_EOS) && m[12] == 0 && !s->paused) {
			s->paused = true;
			(void)flush(s, FLUSH_OUTPUT);
		}
		const bool failed = m[5] != 0 || ((m[6] & (FLAG_CORRUPT | FLAG_DROPPED)) != 0 && (m[12] != 0 || (m[6] & FLAG_EOS) == 0));
		frame.index = m[14];
		frame.offset = m[10];
		frame.bytes = m[12];
		frame.timestamp = (m[12] != 0 || failed) ? ((uint64_t)m[3] << 32 | m[4]) : 0;
		frame.error = failed;
		frame.keyframe = m[15] == 1 || m[15] == 8;
		if (s->draining && !s->last_given && ((m[6] & FLAG_EOS) != 0 || (m[12] == 0 && s->paused))) {
			frame.last = s->last_given = true;
		}
		iris_output_done(s, &frame);
		return;
	}
	if (words < 23 || m[21] >= MOST) {
		return;
	}
	if ((m[8] & FLAG_EOS) && m[13] == 0 && !s->paused) {
		s->paused = true;                       /* the end of a drain: every buffer back */
		(void)flush(s, FLUSH_OUTPUT);
	}
	if (m[3] == 0) {
		s->with_firmware[m[21]] = false;
		if (!s->paused && !s->failed) {
			(void)reference_give(s, m[21]);
		}
		return;
	}
	frame.index = m[21];
	frame.bytes = m[13];
	frame.timestamp = (uint64_t)m[6] << 32 | m[7];
	frame.error = (m[8] & (FLAG_CORRUPT | FLAG_DROPPED)) != 0 && (m[13] != 0 || frame.timestamp != 0);
	frame.keyframe = m[22] == 1 || m[22] == 8;
	if (m[13] == 0 && s->draining && s->paused && !s->last_given) {
		frame.last = s->last_given = true;
	}
	iris_output_done(s, &frame);
}

void
iris_session_message(struct iris_session *s, const uint32_t *m)
{
	uint32_t words = m[0] / 4;

	switch (m[1]) {
	case EVENT:
		event(s, m, words);
		break;
	case FILL_BUFFER_DONE:
		filled(s, m, words);
		break;
	case EMPTY_BUFFER_DONE:
		if (words >= 8 && m[7] != DRAIN_ADDRESS) {
			iris_input_done(s, m[6], m[3] != 0);
			if (m[3] == UNSUPPORTED_STREAM) {
				iris_session_fail(s, "a stream the firmware does not take", m[3]);
			}
		}
		break;
	case FLUSH_DONE:
		s->flushes -= s->flushes != 0;
		s->answered = true;
		iris_device_signal();
		break;
	case SESSION_INIT_DONE:
	case SESSION_END_DONE:
	case LOAD_RESOURCES_DONE:
	case START_DONE:
	case STOP_DONE:
	case RELEASE_RESOURCES_DONE:
	case RELEASE_BUFFERS_DONE:
		if (words >= 4 && m[3] != 0) {
			s->refused = true;
			printf("video: session %u: answer %#x: error %#x\n", s->id, m[1], m[3]);
		}
		s->answered = true;
		iris_device_signal();
		break;
	default:
		printf("video: session %u: message %#x is not known\n", s->id, m[1]);
	}
}
