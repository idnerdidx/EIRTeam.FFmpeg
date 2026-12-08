// Deterministic libavcodec tests: no Godot, services or physical GPU required.
#include "../hardware_decoder.h"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

namespace {
int failures = 0;
int device_calls = 0;
int transfer_calls = 0;
bool fail_transfer = false;
int opened_hardware = 0;
int freed_devices = 0;
#define CHECK(condition) do { if (!(condition)) { \
	std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); ++failures; } } while (0)

void mode(const char *value) {
#ifdef _WIN32
	_putenv_s("IDX_FFMPEG_HW_DECODE", value);
#else
	setenv("IDX_FFMPEG_HW_DECODE", value, 1);
#endif
}

int no_device(AVBufferRef **, AVHWDeviceType, const char *, AVDictionary *, int) {
	++device_calls;
	return AVERROR(ENODEV);
}

int fake_device(AVBufferRef **out, AVHWDeviceType type, const char *, AVDictionary *, int) {
	*out = av_hwdevice_ctx_alloc(type);
	if (!*out) {
		return AVERROR(ENOMEM);
	}
	((AVHWDeviceContext *)(*out)->data)->free = [](AVHWDeviceContext *) { ++freed_devices; };
	return 0;
}

int reject_hardware_open(AVCodecContext *context, const AVCodec *codec, AVDictionary **options) {
	if (context->hw_device_ctx) {
		++opened_hardware;
		av_buffer_unref(&context->hw_device_ctx); // even partial-open cleanup must retry software
		return AVERROR(EIO);
	}
	CHECK(context->opaque == nullptr); // fresh software context, no stale callback state
	return avcodec_open2(context, codec, options);
}

int formats(AVBufferRef *, AVHWFrameTransferDirection, AVPixelFormat **out, int) {
	*out = (AVPixelFormat *)av_malloc(2 * sizeof(AVPixelFormat));
	(*out)[0] = AV_PIX_FMT_NV12;
	(*out)[1] = AV_PIX_FMT_NONE;
	return 0;
}

int transfer(AVFrame *out, const AVFrame *, int) {
	++transfer_calls;
	if (fail_transfer) {
		return AVERROR(EIO);
	}
	int result = av_frame_get_buffer(out, 32);
	if (result < 0) {
		return result;
	}
	for (int y = 0; y < out->height; ++y) {
		for (int x = 0; x < out->width; ++x) {
			out->data[0][y * out->linesize[0] + x] = x & 255;
		}
	}
	for (int y = 0; y < (out->height + 1) / 2; ++y) {
		for (int x = 0; x < (out->width + 1) / 2; ++x) {
			out->data[1][y * out->linesize[1] + x * 2] = 40 + x;
			out->data[1][y * out->linesize[1] + x * 2 + 1] = 100 + x;
		}
	}
	return 0;
}

void selection() {
	AVCodecParameters *parameters = avcodec_parameters_alloc();
	parameters->codec_type = AVMEDIA_TYPE_VIDEO;
	parameters->codec_id = AV_CODEC_ID_H264;
	parameters->format = AV_PIX_FMT_YUV420P;
	parameters->profile = AV_PROFILE_H264_HIGH;
	parameters->width = 128;
	parameters->height = 72;
	CHECK(eirteam::HardwareDecoder::eligible(parameters));
	for (AVCodecID codec : {AV_CODEC_ID_PRORES, AV_CODEC_ID_CFHD, AV_CODEC_ID_HEVC, AV_CODEC_ID_VP9}) {
		parameters->codec_id = codec;
		CHECK(!eirteam::HardwareDecoder::eligible(parameters));
	}
	parameters->codec_id = AV_CODEC_ID_H264;
	for (AVPixelFormat format : {AV_PIX_FMT_YUVA420P, AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_YUV444P, AV_PIX_FMT_NONE}) {
		parameters->format = format;
		CHECK(!eirteam::HardwareDecoder::eligible(parameters));
	}
	parameters->format = AV_PIX_FMT_YUV420P;
	parameters->profile = AV_PROFILE_UNKNOWN;
	CHECK(!eirteam::HardwareDecoder::eligible(parameters));
	parameters->profile = AV_PROFILE_H264_HIGH;
	AVPixelFormat offered[] = {AV_PIX_FMT_CUDA, AV_PIX_FMT_VAAPI, AV_PIX_FMT_YUV420P, AV_PIX_FMT_NONE};
	CHECK(eirteam::HardwareDecoder::choose_format(offered, AV_PIX_FMT_VAAPI, AV_PIX_FMT_YUV420P) == AV_PIX_FMT_VAAPI);
	CHECK(eirteam::HardwareDecoder::choose_format(offered, AV_PIX_FMT_D3D11, AV_PIX_FMT_YUV420P) == AV_PIX_FMT_YUV420P);
	CHECK(eirteam::HardwareDecoder::choose_format(offered, AV_PIX_FMT_VAAPI, AV_PIX_FMT_YUV420P10LE) == AV_PIX_FMT_YUV420P);
	AVPixelFormat hardware_only[] = {AV_PIX_FMT_CUDA, AV_PIX_FMT_NONE};
	CHECK(eirteam::HardwareDecoder::choose_format(hardware_only, AV_PIX_FMT_VAAPI, AV_PIX_FMT_YUV420P) == AV_PIX_FMT_NONE);

	eirteam::HardwareDecoder::Operations operations;
	operations.create_device = no_device;
	eirteam::HardwareDecoder decoder("unit", operations);
	AVCodecContext *context = nullptr;
	const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
	mode("software");
	CHECK(decoder.open(&context, codec, parameters, AVRational{1, 90000}) == 0);
	CHECK(!context->hw_device_ctx && device_calls == 0);
	mode("auto");
	CHECK(decoder.open(&context, codec, parameters, AVRational{1, 90000}) == 0);
	CHECK(!context->hw_device_ctx && device_calls == 1);
	// Device failure and explicit runtime demotion are per-stream sticky.
	CHECK(decoder.open(&context, codec, parameters, AVRational{1, 90000}) == 0);
	CHECK(device_calls == 1);
	decoder.demote("unit_decode_failure");
	CHECK(decoder.open(&context, codec, parameters, AVRational{1, 90000}) == 0);
	CHECK(device_calls == 1);
	avcodec_free_context(&context);
	decoder.reset();
	CHECK(decoder.open(&context, codec, parameters, AVRational{1, 90000}) == 0);
	CHECK(device_calls == 2);
	avcodec_free_context(&context);
	operations.create_device = fake_device;
	operations.open_codec = reject_hardware_open;
	eirteam::HardwareDecoder open_failure("unit", operations);
	CHECK(open_failure.open(&context, codec, parameters, AVRational{1, 90000}) == 0);
	CHECK(opened_hardware == 1 && freed_devices == 1 && !context->hw_device_ctx);
	avcodec_free_context(&context);
	avcodec_parameters_free(&parameters);
}

void download() {
	eirteam::HardwareDecoder::Operations operations;
	operations.transfer = transfer;
	operations.transfer_formats = formats;
	eirteam::HardwareDecoder decoder("unit", operations);
	AVFrame *frame = av_frame_alloc();
	frame->format = AV_PIX_FMT_VAAPI;
	frame->width = 128;
	frame->height = 72;
	frame->hw_frames_ctx = av_buffer_allocz(sizeof(AVHWFramesContext));
	frame->buf[0] = av_buffer_alloc(1); // synthetic opaque surface, never a real GPU claim
	frame->data[0] = frame->buf[0]->data;
	auto *frames = (AVHWFramesContext *)frame->hw_frames_ctx->data;
	frames->sw_format = AV_PIX_FMT_NV12;
	frame->pts = 90000;
	frame->best_effort_timestamp = 89999;
	frame->duration = 3000;
	frame->colorspace = AVCOL_SPC_BT709;
	frame->color_range = AVCOL_RANGE_MPEG;
	frame->crop_left = 2;
	AVFrame *saved = av_frame_clone(frame);
	CHECK(decoder.download(frame) == 0);
	CHECK(frame->format == AV_PIX_FMT_YUV420P && frame->data[0] && frame->buf[0]);
	CHECK(frame->pts == 90000 && frame->best_effort_timestamp == 89999 && frame->duration == 3000);
	CHECK(frame->colorspace == AVCOL_SPC_BT709 && frame->color_range == AVCOL_RANGE_MPEG);
	CHECK(frame->crop_left == 0 && frame->width == 126); // crop applied to owned CPU pixels
	CHECK(frame->data[0][0] == 2 && frame->data[1][0] == 41 && frame->data[2][0] == 101);
	CHECK(std::strcmp(decoder.active_path(), "software") != 0);
	// The consumer's downloaded buffer survives the next download (no aliasing).
	frame->data[0][0] = 42;
	CHECK(decoder.download(saved) == 0);
	CHECK(frame->data[0][0] == 42 && frame->data[0] != saved->data[0]);
	av_frame_unref(saved);
	saved->format = AV_PIX_FMT_VAAPI;
	saved->width = 65;
	saved->height = 33;
	saved->hw_frames_ctx = av_buffer_allocz(sizeof(AVHWFramesContext));
	((AVHWFramesContext *)saved->hw_frames_ctx->data)->sw_format = AV_PIX_FMT_YUVA420P;
	int before = transfer_calls;
	CHECK(decoder.download(saved) < 0 && transfer_calls == before); // alpha cannot reach NV12
	((AVHWFramesContext *)saved->hw_frames_ctx->data)->sw_format = AV_PIX_FMT_NV12;
	fail_transfer = true;
	CHECK(decoder.download(saved) < 0 && saved->format == AV_PIX_FMT_VAAPI);
	fail_transfer = false;
	CHECK(decoder.download(saved) == 0 && saved->width == 65 && saved->height == 33);
	av_frame_free(&frame);
	av_frame_free(&saved);
}

struct CapturedLog {
	int level;
	std::string text;
};

std::vector<CapturedLog> *captured_logs = nullptr;

void capture_av_log(void *, int level, const char *fmt, va_list vl) {
	if (!captured_logs) {
		return;
	}
	char buf[1024];
	std::vsnprintf(buf, sizeof(buf), fmt, vl);
	if (std::strncmp(buf, "[idx-ffmpeg]", 12) == 0) {
		captured_logs->push_back(CapturedLog{level, buf});
	}
}

int count_logs(const std::vector<CapturedLog> &logs, int level, const char *needle) {
	int count = 0;
	for (const CapturedLog &entry : logs) {
		if (entry.level == level && entry.text.find(needle) != std::string::npos) {
			++count;
		}
	}
	return count;
}

int observed_thread_count = -1;

int record_threads_open(AVCodecContext *context, const AVCodec *codec, AVDictionary **options) {
	observed_thread_count = context->thread_count;
	return avcodec_open2(context, codec, options);
}

void logging_and_threads() {
	std::vector<CapturedLog> logs;
	captured_logs = &logs;
	av_log_set_callback(capture_av_log);

	AVCodecParameters *parameters = avcodec_parameters_alloc();
	parameters->codec_type = AVMEDIA_TYPE_VIDEO;
	parameters->codec_id = AV_CODEC_ID_H264;
	parameters->format = AV_PIX_FMT_YUV420P;
	parameters->profile = AV_PROFILE_H264_HIGH;
	parameters->width = 128;
	parameters->height = 72;
	const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);

	eirteam::HardwareDecoder::Operations ops;
	ops.create_device = no_device;
	ops.open_codec = record_threads_open;
	AVCodecContext *context = nullptr;

	// File path caps software decode to 4 threads and deduplicates identical open logs.
	mode("software");
	eirteam::HardwareDecoder file_a("file", ops);
	CHECK(file_a.open(&context, codec, parameters, AVRational{1, 90000}) == 0);
	CHECK(observed_thread_count == 4);
	eirteam::HardwareDecoder file_b("file", ops);
	CHECK(file_b.open(&context, codec, parameters, AVRational{1, 90000}) == 0);
	CHECK(observed_thread_count == 4);

	// Distinct reason ("device_unavailable") logs once at INFO, repeat goes to VERBOSE.
	mode("auto");
	eirteam::HardwareDecoder file_c("file", ops);
	CHECK(file_c.open(&context, codec, parameters, AVRational{1, 90000}) == 0);
	CHECK(observed_thread_count == 4);
	eirteam::HardwareDecoder file_d("file", ops);
	CHECK(file_d.open(&context, codec, parameters, AVRational{1, 90000}) == 0);

	// Live path leaves thread_count at 0 and still logs its distinct open line once at INFO.
	mode("software");
	eirteam::HardwareDecoder live_a("live", ops);
	CHECK(live_a.open(&context, codec, parameters, AVRational{1, 90000}) == 0);
	CHECK(observed_thread_count == 0);
	eirteam::HardwareDecoder live_b("live", ops);
	CHECK(live_b.open(&context, codec, parameters, AVRational{1, 90000}) == 0);
	CHECK(observed_thread_count == 0);

	CHECK(count_logs(logs, AV_LOG_INFO, "path=file mode=software selected=software codec=h264 reason=software_requested_or_invalid_mode") == 1);
	CHECK(count_logs(logs, AV_LOG_VERBOSE, "path=file mode=software selected=software codec=h264 reason=software_requested_or_invalid_mode") == 1);
	CHECK(count_logs(logs, AV_LOG_INFO, "path=file mode=auto selected=software codec=h264 reason=device_unavailable") == 1);
	CHECK(count_logs(logs, AV_LOG_VERBOSE, "path=file mode=auto selected=software codec=h264 reason=device_unavailable") == 1);
	CHECK(count_logs(logs, AV_LOG_INFO, "path=live mode=software selected=software codec=h264 reason=software_requested_or_invalid_mode") == 1);
	CHECK(count_logs(logs, AV_LOG_VERBOSE, "path=live mode=software selected=software codec=h264 reason=software_requested_or_invalid_mode") == 1);

	// Demotions are exceptional runtime events and must always log at INFO.
	file_c.demote("unit_repeat_demote");
	file_d.demote("unit_repeat_demote");
	CHECK(count_logs(logs, AV_LOG_INFO, "path=file fallback=software reason=unit_repeat_demote") == 2);

	// Duplicate active= download lines downgrade to VERBOSE after first occurrence.
	eirteam::HardwareDecoder::Operations dl_ops;
	dl_ops.transfer = transfer;
	dl_ops.transfer_formats = formats;
	AVFrame *frame_a = av_frame_alloc();
	frame_a->format = AV_PIX_FMT_VAAPI;
	frame_a->width = 64;
	frame_a->height = 32;
	frame_a->hw_frames_ctx = av_buffer_allocz(sizeof(AVHWFramesContext));
	frame_a->buf[0] = av_buffer_alloc(1);
	frame_a->data[0] = frame_a->buf[0]->data;
	((AVHWFramesContext *)frame_a->hw_frames_ctx->data)->sw_format = AV_PIX_FMT_NV12;
	AVFrame *frame_b = av_frame_clone(frame_a);
	eirteam::HardwareDecoder dl_a("file", dl_ops);
	eirteam::HardwareDecoder dl_b("file", dl_ops);
	CHECK(dl_a.download(frame_a) == 0);
	CHECK(dl_b.download(frame_b) == 0);
	CHECK(count_logs(logs, AV_LOG_INFO, "path=file active=") == 1);
	CHECK(count_logs(logs, AV_LOG_VERBOSE, "path=file active=") == 1);

	av_frame_free(&frame_a);
	av_frame_free(&frame_b);
	avcodec_free_context(&context);
	avcodec_parameters_free(&parameters);
	av_log_set_callback(av_log_default_callback);
	captured_logs = nullptr;
}
}

int main() {
	selection();
	download();
	logging_and_threads();
	std::printf("%s hardware selection, fresh software fallback, transfer properties and ownership\n", failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}
