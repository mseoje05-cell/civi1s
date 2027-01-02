/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * One decoder session of the Iris2 firmware (HFI "Gen1"): the sequences of linux's media/platform/qcom/iris (iris_hfi_gen1_*.c,
 * iris_vdec.c), H.264 and HEVC (this of 10 bits too), with the firmware's own reference pictures compressed in memory of ours and
 * a second, linear NV12 (P010) output into the client's buffers ("split mode"). VideoDevice.cpp's lock is held in every call and callback; the
 * calls that wait for the firmware let go of it meanwhile.
 */
#ifndef ZIJIN_IRIS_SESSION_H
#define ZIJIN_IRIS_SESSION_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum iris_codec { IrisH264, IrisHevc };
enum iris_state { IrisClosed, IrisOpen, IrisInput /* the stream's size not known or not taken up yet */, IrisStreaming, IrisStopped };
enum { IrisInputBytes = 36864 * 256 * 3 / 2 / 2 };      /* linux: iris_dec_bitstream_buffer_size(), whatever the picture */

struct iris_frame {
	uint32_t index, bytes, offset;          /* the client's buffer, what is in it, and where it starts */
	uint64_t timestamp;                     /* that of the input it was made of */
	bool error, last, keyframe;
};
struct iris_stream {                            /* what the firmware read in the stream's own headers */
	uint32_t coded_width, coded_height;
	uint32_t left, top, width, height;      /* of it, what is to be seen */
	uint32_t output_width, output_height;   /* the linear pictures: the row's samples, the luma's rows; the chroma right behind */
	uint32_t output_bytes, output_count;    /* of one; how many the client should give */
	bool ten_bit;                           /* two bytes a sample, the value in the upper ten bits (P010) */
	bool supported;
};
struct iris_memory { uint32_t address, bytes; void *handle; };
struct iris_session {
	uint32_t id;
	enum iris_codec codec;
	enum iris_state state;
	bool encoder;
	uint32_t width, height;                 /* coded (decoder) or active even dimensions (encoder) */
	uint32_t stride, scanline;              /* encoder linear NV12 input alignment (128, 32) */
	uint32_t enc_input_bytes, enc_output_bytes;
	uint32_t bitrate, fps, gop_size, profile, level;
	bool cabac;
	bool decode_order, known, loaded, failed;
	bool paused;                            /* a drain has ended: no buffers for the firmware until iris_session_resume() */
	bool draining, last_given;
	uint32_t flushes;                       /* asked for, not answered */
	bool answered, refused;
	struct iris_stream stream;
	struct iris_memory persist, bin, scratch, scratch2, reference[32];
	bool with_firmware[32];                 /* of `reference' */
};

/* Encoder buffer layouts for active (even) dimensions. */
uint32_t iris_enc_input_bytes(uint32_t width, uint32_t height);
uint32_t iris_enc_output_bytes(uint32_t width, uint32_t height);

/* 0, or not: the session is of no use then, and is to be closed. */
int iris_session_open(struct iris_session *, uint32_t id, enum iris_codec, uint32_t width, uint32_t height);
int iris_session_open_encoder(struct iris_session *, uint32_t id, enum iris_codec, uint32_t width, uint32_t height);
int iris_session_start_input(struct iris_session *);
int iris_session_start_output(struct iris_session *);           /* after iris_stream_known() */
int iris_session_start_encoder(struct iris_session *);
int iris_session_enc_set_bitrate(struct iris_session *, uint32_t bitrate);
int iris_session_enc_request_sync(struct iris_session *);
int iris_session_queue_input(struct iris_session *, uint32_t index, uint32_t address, uint32_t bytes, uint64_t timestamp);
int iris_session_queue_output(struct iris_session *, uint32_t index, uint32_t address);
int iris_session_drain(struct iris_session *);                  /* until a frame that is `last' */
int iris_session_resume(struct iris_session *);
void iris_session_stop(struct iris_session *);                  /* the firmware holds none of the client's buffers after it */
void iris_session_close(struct iris_session *);
void iris_session_message(struct iris_session *, const uint32_t *message);
void iris_session_fail(struct iris_session *, const char *why, uint32_t error);

/* VideoDevice.cpp */
int iris_device_send(const uint32_t *packet);
void *iris_device_memory(uint32_t bytes, uint32_t *address);
void iris_device_memory_free(void *handle);
bool iris_device_wait(const bool *done);         /* false: not within a second */
void iris_device_signal(void);
void iris_device_failed(const char *why);                       /* the firmware is of no use any more */
/* IrisMedia.cpp */
void iris_input_done(struct iris_session *, uint32_t index, bool error);
void iris_output_done(struct iris_session *, const struct iris_frame *);
void iris_stream_known(struct iris_session *);
void iris_session_failed(struct iris_session *);
#ifdef __cplusplus
}
#endif
#endif
