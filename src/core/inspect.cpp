#include "inspect.h"

#include "encoder.h"
#include "pipeline.h"

#include <algorithm>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

namespace gs {

namespace {

struct Deadline {
	int64_t until_us;
	std::atomic<bool> *cancel;
};

int deadline_cb(void *opaque) {
	auto *d = static_cast<Deadline *>(opaque);
	return (now_us() > d->until_us || (d->cancel && d->cancel->load())) ? 1 : 0;
}

std::string av_error(int err) {
	char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
	av_strerror(err, buf, sizeof(buf));
	return buf;
}

} // namespace

InspectResult inspect(const std::string &url_in, int max_frames, double timeout_s, int image_frame, const std::string &format,
		std::atomic<bool> *cancel) {
	InspectResult r;
	std::string url = url_in;
	if (url.rfind("file:", 0) == 0)
		url = url.substr(5);
	Deadline deadline{now_us() + int64_t(timeout_s * 1e6), cancel};
	AVFormatContext *ic = avformat_alloc_context();
	ic->interrupt_callback.callback = deadline_cb;
	ic->interrupt_callback.opaque = &deadline;
	const AVInputFormat *ifmt = format.empty() ? nullptr : av_find_input_format(format.c_str());
	// (no fflags nobuffer: the packets read while probing would be lost)
	AVDictionary *opts = nullptr;
	const bool sdp = url.size() > 4 && url.compare(url.size() - 4, 4, ".sdp") == 0;
	if (sdp) // an RTP session description: let it open the RTP sockets it names
		av_dict_set(&opts, "protocol_whitelist", "file,udp,rtp,crypto,data", 0);
	int err = avformat_open_input(&ic, url.c_str(), ifmt, &opts);
	av_dict_free(&opts);
	if (err < 0) {
		r.error = "cannot open " + url_in + ": " + av_error(err);
		return r; // avformat_open_input frees ic on failure
	}
	ic->probesize = 1 << 20;
	if ((err = avformat_find_stream_info(ic, nullptr)) < 0) {
		r.error = "no stream info: " + av_error(err);
		avformat_close_input(&ic);
		return r;
	}
	const int vs = av_find_best_stream(ic, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
	if (vs < 0) {
		r.error = "no video stream";
		avformat_close_input(&ic);
		return r;
	}
	r.format = ic->iformat->name;
	AVStream *st = ic->streams[vs];
	const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
	if (!dec) {
		r.error = "no decoder";
		avformat_close_input(&ic);
		return r;
	}
	r.codec = avcodec_get_name(st->codecpar->codec_id);
	AVCodecContext *dc = avcodec_alloc_context3(dec);
	avcodec_parameters_to_context(dc, st->codecpar);
	dc->thread_count = 1;
	if ((err = avcodec_open2(dc, dec, nullptr)) < 0) {
		r.error = "cannot open the decoder: " + av_error(err);
		avcodec_free_context(&dc);
		avformat_close_input(&ic);
		return r;
	}
	AVPacket *pkt = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();
	int64_t first_pts = AV_NOPTS_VALUE, last_pts = AV_NOPTS_VALUE;
	auto keep_image = [&](AVFrame *f) {
		SwsContext *sws = sws_getContext(f->width, f->height, AVPixelFormat(f->format), f->width, f->height, AV_PIX_FMT_RGB24,
				SWS_POINT, nullptr, nullptr, nullptr);
		if (!sws)
			return;
		const bool full = f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P;
		const int *coeffs = sws_getCoefficients(f->colorspace == AVCOL_SPC_BT470BG || f->colorspace == AVCOL_SPC_SMPTE170M ? SWS_CS_ITU601 : SWS_CS_ITU709);
		sws_setColorspaceDetails(sws, coeffs, full ? 1 : 0, coeffs, 1, 0, 1 << 16, 1 << 16);
		r.image_width = f->width;
		r.image_height = f->height;
		r.image_rgb.assign(size_t(f->width) * f->height * 3, 0);
		uint8_t *dst[4] = {r.image_rgb.data(), nullptr, nullptr, nullptr};
		int lines[4] = {f->width * 3, 0, 0, 0};
		sws_scale(sws, f->data, f->linesize, 0, f->height, dst, lines);
		sws_freeContext(sws);
	};
	std::vector<int64_t> frame_us; // time stamps of the decoded frames
	auto take = [&](AVFrame *f) {
		const int index = r.frames;
		r.frames++;
		r.width = f->width;
		r.height = f->height;
		r.pix_fmt = av_get_pix_fmt_name(AVPixelFormat(f->format)) ? av_get_pix_fmt_name(AVPixelFormat(f->format)) : "?";
		r.color_range = f->color_range == AVCOL_RANGE_JPEG ? "pc" : "tv";
		if (f->flags & AV_FRAME_FLAG_KEY)
			r.keyframes++;
		const int64_t ts = f->best_effort_timestamp;
		if (ts != AV_NOPTS_VALUE) {
			if (first_pts == AV_NOPTS_VALUE)
				first_pts = ts;
			last_pts = ts;
		}
		frame_us.push_back(ts == AV_NOPTS_VALUE ? INT64_MAX : av_rescale_q(ts, st->time_base, AVRational{1, 1000000}));
		for (int i = 0; i < f->nb_side_data; i++) {
			const AVFrameSideData *sd = f->side_data[i];
			if (sd->type == AV_FRAME_DATA_SEI_UNREGISTERED && sd->size >= 16 && std::memcmp(sd->data, kSeiUuid, 16) == 0) {
				r.metadata.emplace_back(reinterpret_cast<const char *>(sd->data) + 16, sd->size - 16);
				r.metadata_frame.push_back(uint64_t(index));
			}
		}
		if (image_frame < 0 || image_frame == index)
			keep_image(f);
	};
	int klv_index = -1;
	for (unsigned i = 0; i < ic->nb_streams; i++)
		if (ic->streams[i]->codecpar->codec_id == AV_CODEC_ID_SMPTE_KLV)
			klv_index = int(i);
	r.klv_stream = klv_index >= 0;
	std::vector<int64_t> klv_us;
	const AVRational micro{1, 1000000};
	bool done = false;
	while (!done && r.frames < max_frames) {
		err = av_read_frame(ic, pkt);
		if (err < 0) {
			avcodec_send_packet(dc, nullptr); // drain
			while (avcodec_receive_frame(dc, frame) == 0 && r.frames < max_frames)
				take(frame);
			break;
		}
		if (pkt->stream_index == klv_index && pkt->size > 0) {
			r.klv.emplace_back(reinterpret_cast<const char *>(pkt->data), size_t(pkt->size));
			klv_us.push_back(pkt->pts == AV_NOPTS_VALUE ? INT64_MIN : av_rescale_q(pkt->pts, ic->streams[klv_index]->time_base, micro));
		}
		if (pkt->stream_index == vs && avcodec_send_packet(dc, pkt) >= 0) {
			while (avcodec_receive_frame(dc, frame) == 0) {
				take(frame);
				if (r.frames >= max_frames) {
					done = true;
					break;
				}
			}
		}
		av_packet_unref(pkt);
	}
	if (first_pts != AV_NOPTS_VALUE && last_pts != first_pts) {
		r.duration_s = double(last_pts - first_pts) * av_q2d(st->time_base);
		if (r.frames > 1 && r.duration_s > 0)
			r.fps = double(r.frames - 1) / r.duration_s;
	}
	for (const int64_t t : klv_us) {
		const auto it = std::find(frame_us.begin(), frame_us.end(), t);
		r.klv_frame.push_back(it == frame_us.end() ? -1 : int64_t(it - frame_us.begin()));
	}
	if (r.frames == 0 && r.error.empty())
		r.error = err < 0 && err != AVERROR_EOF ? "no frame decoded: " + av_error(err) : "no frame decoded";
	av_frame_free(&frame);
	av_packet_free(&pkt);
	avcodec_free_context(&dc);
	avformat_close_input(&ic);
	return r;
}

} // namespace gs
