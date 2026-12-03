#include "decoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixfmt.h>
}

#include <array>

namespace aircast {

namespace {

AVPixelFormat select_hw_format(AVCodecContext *ctx, const AVPixelFormat *pix_fmts)
{
	const auto want = static_cast<AVPixelFormat>(reinterpret_cast<intptr_t>(ctx->opaque));
	for (const AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
		if (*p == want)
			return *p;
	}
	return pix_fmts[0];
}

bool try_init_hw(AVCodecContext *ctx, const AVCodec *codec, AVBufferRef **hw_dev, int *hw_pix_fmt, const char **backend)
{
#if defined(_WIN32)
	constexpr std::array<AVHWDeviceType, 3> kTypes = {
		AV_HWDEVICE_TYPE_D3D11VA,
		AV_HWDEVICE_TYPE_CUDA,
		AV_HWDEVICE_TYPE_DXVA2,
	};
#elif defined(__APPLE__)
	constexpr std::array<AVHWDeviceType, 1> kTypes = {
		AV_HWDEVICE_TYPE_VIDEOTOOLBOX,
	};
#else
	constexpr std::array<AVHWDeviceType, 2> kTypes = {
		AV_HWDEVICE_TYPE_CUDA,
		AV_HWDEVICE_TYPE_VAAPI,
	};
#endif

	for (AVHWDeviceType type : kTypes) {
		AVPixelFormat fmt = AV_PIX_FMT_NONE;
		for (int i = 0;; ++i) {
			const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, i);
			if (!cfg)
				break;
			if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) && cfg->device_type == type) {
				fmt = cfg->pix_fmt;
				break;
			}
		}
		if (fmt == AV_PIX_FMT_NONE)
			continue;

		AVBufferRef *dev = nullptr;
		if (av_hwdevice_ctx_create(&dev, type, nullptr, nullptr, 0) < 0) {
#if !defined(_WIN32) && !defined(__APPLE__)
			if (type != AV_HWDEVICE_TYPE_VAAPI ||
			    av_hwdevice_ctx_create(&dev, type, "/dev/dri/renderD128", nullptr, 0) < 0)
				continue;
#else
			continue;
#endif
		}

		ctx->hw_device_ctx = av_buffer_ref(dev);
		ctx->opaque = reinterpret_cast<void *>(static_cast<intptr_t>(fmt));
		ctx->get_format = select_hw_format;
		*hw_dev = dev;
		*hw_pix_fmt = int(fmt);
		const char *name = av_hwdevice_get_type_name(type);
		*backend = name ? name : "hardware";
		return true;
	}
	return false;
}

} // namespace

Decoder::Decoder(Codec codec)
{
	const AVCodec *c = avcodec_find_decoder(codec == Codec::H264 ? AV_CODEC_ID_H264 : AV_CODEC_ID_OPUS);
	if (!c)
		return;
	ctx_ = avcodec_alloc_context3(c);
	if (!ctx_)
		return;

	if (codec == Codec::H264) {
		ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
		if (!try_init_hw(ctx_, c, &hw_dev_, &hw_pix_fmt_, &backend_)) {
			ctx_->thread_type = FF_THREAD_SLICE; // frame threads add a frame of latency per thread
			ctx_->thread_count = 0;
		}
	} else {
		ctx_->sample_rate = 48000; // WebRTC Opus is always 48 kHz; the phone sends mono (03-protocol §2)
		av_channel_layout_default(&ctx_->ch_layout, 1);
	}

	if (avcodec_open2(ctx_, c, nullptr) < 0) {
		// If HW open failed, fall back cleanly to software H.264 decoding.
		if (codec == Codec::H264 && hw_dev_) {
			avcodec_free_context(&ctx_);
			av_buffer_unref(&hw_dev_);
			hw_pix_fmt_ = AV_PIX_FMT_NONE;
			backend_ = "software";
			ctx_ = avcodec_alloc_context3(c);
			if (!ctx_)
				return;
			ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
			ctx_->thread_type = FF_THREAD_SLICE;
			ctx_->thread_count = 0;
			if (avcodec_open2(ctx_, c, nullptr) < 0) {
				avcodec_free_context(&ctx_);
				return;
			}
		} else {
			avcodec_free_context(&ctx_);
			return;
		}
	}

	frame_ = av_frame_alloc();
	sw_frame_ = av_frame_alloc();
	pkt_ = av_packet_alloc();
}

Decoder::~Decoder()
{
	av_packet_free(&pkt_);
	av_frame_free(&sw_frame_);
	av_frame_free(&frame_);
	avcodec_free_context(&ctx_);
	av_buffer_unref(&hw_dev_);
}

bool Decoder::decode(const uint8_t *data, size_t len, const std::function<void(const AVFrame *)> &on_frame)
{
	if (!ctx_)
		return false;
	pkt_->data = const_cast<uint8_t *>(data); // no buf: avcodec copies what it keeps
	pkt_->size = int(len);
	int r = avcodec_send_packet(ctx_, pkt_);
	av_packet_unref(pkt_);
	if (r < 0 && r != AVERROR(EAGAIN))
		return false;

	bool ok = true;
	while ((r = avcodec_receive_frame(ctx_, frame_)) >= 0) {
		if (frame_->decode_error_flags || (frame_->flags & AV_FRAME_FLAG_CORRUPT))
			ok = false; // concealed picture: still show it, but ask for a keyframe

		if (hw_pix_fmt_ != AV_PIX_FMT_NONE && frame_->format == hw_pix_fmt_) {
			if (av_hwframe_transfer_data(sw_frame_, frame_, 0) == 0) {
				av_frame_copy_props(sw_frame_, frame_);
				on_frame(sw_frame_);
				av_frame_unref(sw_frame_);
			} else {
				ok = false;
			}
		} else {
			on_frame(frame_);
		}
		av_frame_unref(frame_);
	}
	return ok && (r == AVERROR(EAGAIN) || r == AVERROR_EOF);
}

} // namespace aircast
