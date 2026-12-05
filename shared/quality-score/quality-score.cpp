#include "quality-score.h"

#include <util/base.h>
#include <util/platform.h>
#include <util/threading.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>
#include <climits>
#include <cstring>

/* Ring/queue depths. 180 reference frames is ~3s at 60fps (~23MB at the
 * 480x270 detection size for a 1080p stream); decode latency behind the
 * matching raw frame is normally 1-3 frames, so this is generous. A
 * packet queue deeper than 120 means the decoder has fallen multiple
 * seconds behind realtime - at that point the whole queue is dropped
 * and decoding resyncs at the next keyframe rather than lagging
 * forever. */
static constexpr size_t MAX_REFS = 180;
static constexpr size_t MAX_QUEUE = 120;
static constexpr int64_t SAMPLE_INTERVAL_US = 500000; /* 2 scored frames/s */
static constexpr int64_t REPORT_INTERVAL_US = 10000000; /* one log line / 10s */
/* How far back (older than the clock-corrected content time) the reference
 * search may look. The min-latency clock-offset estimate is biased by the
 * encoder's constant pipeline delay (e.g. NVENC lookahead), which pushes the
 * corrected content time ahead of the true frame; matching only the nearest
 * reference then lines frame N up against frame N+K and tanks Y-SSIM. Scanning
 * this window and taking the best-matching reference (see CompareFrame) is
 * self-correcting regardless of that delay, and a real quality drop still
 * lowers the score because no reference matches better. */
static constexpr int64_t SEARCH_BACK_US = 1000000; /* 1s */
/* Window average below which the periodic score line is emitted as a
 * warning rather than info. The score is mean Y-SSIM x 100 against the
 * program feed, where the high 80s is ordinary streaming compression;
 * sustained sub-80 means the encode is visibly costing picture quality
 * (starved bitrate, a resolution the encoder can't hold), which is what
 * someone reads the log to find. It
 * raises the level of the existing line instead of adding a second one,
 * so a window still produces exactly one score entry. */
static constexpr double SCORE_WARN_THRESHOLD = 80.0;
/* Persistent avcodec errors (corrupt feed, unsupported profile) turn
 * the scorer off instead of spamming the log every packet. */
static constexpr uint32_t MAX_CONSECUTIVE_ERRORS = 30;

static AVCodecID codec_id_from_name(const char *codec)
{
	if (!codec)
		return AV_CODEC_ID_NONE;
	if (strcmp(codec, "h264") == 0)
		return AV_CODEC_ID_H264;
	if (strcmp(codec, "hevc") == 0)
		return AV_CODEC_ID_HEVC;
	if (strcmp(codec, "av1") == 0)
		return AV_CODEC_ID_AV1;
	return AV_CODEC_ID_NONE;
}

#ifdef _WIN32
static AVPixelFormat select_d3d11_format(AVCodecContext *, const AVPixelFormat *formats)
{
	for (; *formats != AV_PIX_FMT_NONE; ++formats)
		if (*formats == AV_PIX_FMT_D3D11)
			return *formats;
	return AV_PIX_FMT_NONE;
}
#endif

bool QualityScorer::OpenDecoder(bool prefer_hardware)
{
#ifndef _WIN32
	prefer_hardware = false;
#endif
	avcodec_free_context(&decoder);
	hardware_decoder = false;
	const AVCodec *codec = avcodec_find_decoder(static_cast<AVCodecID>(codec_id));
	for (bool hardware = prefer_hardware;; hardware = false) {
		decoder = avcodec_alloc_context3(codec);
		if (!decoder)
			return false;
		decoder->thread_count = 2;
		if (!decoder_headers.empty()) {
			decoder->extradata = static_cast<uint8_t *>(
				av_mallocz(decoder_headers.size() + AV_INPUT_BUFFER_PADDING_SIZE));
			if (!decoder->extradata) {
				avcodec_free_context(&decoder);
				return false;
			}
			memcpy(decoder->extradata, decoder_headers.data(), decoder_headers.size());
			decoder->extradata_size = static_cast<int>(decoder_headers.size());
		}

		bool ready = !hardware;
#ifdef _WIN32
		if (hardware) {
			for (int i = 0; const AVCodecHWConfig *config = avcodec_get_hw_config(codec, i); ++i) {
				if (config->pix_fmt != AV_PIX_FMT_D3D11 ||
				    !(config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
					continue;
				ready = av_hwdevice_ctx_create(&decoder->hw_device_ctx, AV_HWDEVICE_TYPE_D3D11VA,
							       nullptr, nullptr, 0) >= 0;
				if (ready)
					decoder->get_format = select_d3d11_format;
				break;
			}
		}
#endif
		if (ready && avcodec_open2(decoder, codec, nullptr) >= 0) {
			hardware_decoder = hardware;
			blog(LOG_INFO, "[quality-score] decoder initialized: %s %s, extradata=%zu bytes", codec->name,
			     hardware ? "D3D11VA" : "software", decoder_headers.size());
			return true;
		}
		avcodec_free_context(&decoder);
		if (!hardware)
			return false;
		blog(LOG_INFO, "[quality-score] D3D11VA unavailable for %s; using software decoder", codec->name);
	}
}

/* Mean SSIM over non-overlapping 8x8 luma blocks (x264-style), standard
 * K1/K2 constants. Identical planes give exactly 1.0. */
static double compute_ssim(const uint8_t *a, const uint8_t *b, uint32_t w, uint32_t h)
{
	constexpr double C1 = 6.5025; /* (0.01 * 255)^2 */
	constexpr double C2 = 58.5225; /* (0.03 * 255)^2 */

	double total = 0.0;
	size_t blocks = 0;

	for (uint32_t by = 0; by + 8 <= h; by += 8) {
		for (uint32_t bx = 0; bx + 8 <= w; bx += 8) {
			int32_t sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
			for (uint32_t y = 0; y < 8; y++) {
				const uint8_t *ra = a + (size_t)(by + y) * w + bx;
				const uint8_t *rb = b + (size_t)(by + y) * w + bx;
				for (uint32_t x = 0; x < 8; x++) {
					const int32_t pa = ra[x];
					const int32_t pb = rb[x];
					sa += pa;
					sb += pb;
					saa += pa * pa;
					sbb += pb * pb;
					sab += pa * pb;
				}
			}

			constexpr double n = 64.0;
			const double ma = sa / n;
			const double mb = sb / n;
			const double va = saa / n - ma * ma;
			const double vb = sbb / n - mb * mb;
			const double cov = sab / n - ma * mb;

			total += ((2.0 * ma * mb + C1) * (2.0 * cov + C2)) /
				 ((ma * ma + mb * mb + C1) * (va + vb + C2));
			blocks++;
		}
	}

	return blocks ? total / blocks : 1.0;
}

/* Luma PSNR in dB, capped at 99 for (near-)identical planes. */
static double compute_psnr(const uint8_t *a, const uint8_t *b, uint32_t w, uint32_t h)
{
	uint64_t se = 0;
	const size_t n = (size_t)w * h;
	for (size_t i = 0; i < n; i++) {
		const int32_t d = (int32_t)a[i] - (int32_t)b[i];
		se += (uint64_t)(d * d);
	}
	if (!se)
		return 99.0;
	const double mse = (double)se / (double)n;
	return std::min(99.0, 10.0 * log10(255.0 * 255.0 / mse));
}

QualityScorer::~QualityScorer()
{
	Stop();
}

void QualityScorer::PacketTap(obs_output_t *output, struct encoder_packet *packet,
			      struct encoder_packet_time *pkt_time, void *param)
{
	(void)output;
	(void)pkt_time;
	static_cast<QualityScorer *>(param)->OnPacket(packet);
}

void QualityScorer::Start(obs_output_t *output)
{
	if (started)
		return;
	if (!output)
		return;

	obs_encoder_t *encoder = obs_output_get_video_encoder2(output, 0);
	if (!encoder) {
		blog(LOG_WARNING, "[quality-score] no video encoder on layer 0, not starting");
		return;
	}

	const char *codec = obs_encoder_get_codec(encoder);
	codec_id = codec_id_from_name(codec);
	const AVCodec *avdec = avcodec_find_decoder(static_cast<AVCodecID>(codec_id));
	if (!avdec) {
		blog(LOG_WARNING, "[quality-score] no decoder available for codec '%s', not starting",
		     codec ? codec : "(null)");
		return;
	}

	const uint32_t enc_width = obs_encoder_get_width(encoder);
	const uint32_t enc_height = obs_encoder_get_height(encoder);
	if (!enc_width || !enc_height) {
		blog(LOG_WARNING, "[quality-score] encoder has no dimensions yet, not starting");
		return;
	}

	/* SSIM-standard downsample factor round(min(w,h)/256): 1080p -> 4
	 * (480x270), 720p -> 3, <=540p -> compared at full size. */
	const uint32_t f = std::max(1u, (std::min(enc_width, enc_height) + 128) / 256);
	det_width = std::max(16u, (enc_width / f) & ~1u);
	det_height = std::max(16u, (enc_height / f) & ~1u);

	video_t *video = obs_output_video(output);
	const struct video_output_info *voi = video ? video_output_get_info(video) : nullptr;
	if (voi && voi->fps_num)
		frame_dur_us = (int64_t)voi->fps_den * 1000000 / voi->fps_num;

	dec_frame = av_frame_alloc();
	cpu_frame = av_frame_alloc();
	if (!dec_frame || !cpu_frame) {
		av_frame_free(&dec_frame);
		av_frame_free(&cpu_frame);
		return;
	}
	decoder_headers.clear();
	logged_hardware_frame = false;
	det_y.assign((size_t)det_width * det_height, 0);
	det_u.assign((size_t)(det_width / 2) * (det_height / 2), 0);
	det_v.assign((size_t)(det_width / 2) * (det_height / 2), 0);

	target_encoder = encoder;
	score_output = output;
	dead = false;
	clock_offset_us = INT64_MAX;
	wait_keyframe = true;
	next_sample_us = 0;
	next_report_us = 0;
	win_samples = 0;
	win_ssim_sum = 0.0;
	win_ssim_min = 1.0;
	win_psnr_sum = 0.0;
	win_align_sum_ms = 0.0;
	win_misses = 0;
	win_decode_errors = 0;
	resyncs = 0;
	reported_resyncs = 0;
	consecutive_errors = 0;
	refs.clear();

	/* Start the queue before registering the tap so it can keep the first IDR. */
	running = true;
	decode_thread = std::thread(&QualityScorer::DecodeLoop, this);
	started = true;
	obs_output_add_packet_callback(output, PacketTap, this);

	/* Register the reference tap last so RawVideo's started check holds.
	 * Every frame (divisor 1) is needed: which instants get scored is
	 * only known decode-side, and matching is exact per frame. */
	struct video_scale_info conversion = {};
	conversion.format = VIDEO_FORMAT_I420;
	conversion.width = det_width;
	conversion.height = det_height;
	conversion.range = VIDEO_RANGE_DEFAULT;
	conversion.colorspace = VIDEO_CS_DEFAULT;
	obs_add_raw_video_callback2(&conversion, 1, RawVideo, this);

	blog(LOG_INFO,
	     "[quality-score] scorer started: decoding %s layer 0 (%ux%u), comparing at %ux%u, "
	     "%lld samples/s (program feed = 100)",
	     codec, enc_width, enc_height, det_width, det_height, (long long)(1000000 / SAMPLE_INTERVAL_US));
}

void QualityScorer::Stop()
{
	if (!started)
		return;
	started = false;

	/* Remove the packet tap first so OnPacket stops being called, then the
	 * reference tap (removal waits for in-flight callbacks; RawVideo takes
	 * ref_mutex, so don't hold it here). */
	if (score_output)
		obs_output_remove_packet_callback(score_output, PacketTap, this);
	obs_remove_raw_video_callback(RawVideo, this);

	{
		std::lock_guard<std::mutex> lock(queue_mutex);
		running = false;
		for (AVPacket *pkt : queue)
			av_packet_free(&pkt);
		queue.clear();
	}
	queue_cv.notify_all();
	if (decode_thread.joinable())
		decode_thread.join();

	if (sws) {
		sws_freeContext(sws);
		sws = nullptr;
	}
	if (dec_frame)
		av_frame_free(&dec_frame);
	av_frame_free(&cpu_frame);
	if (decoder)
		avcodec_free_context(&decoder);

	{
		std::lock_guard<std::mutex> lock(ref_mutex);
		refs.clear();
	}

	target_encoder = nullptr;
	score_output = nullptr;
	blog(LOG_INFO, "[quality-score] scorer stopped");
}

void QualityScorer::OnPacket(struct encoder_packet *packet)
{
	if (!started || dead)
		return;
	if (packet->type != OBS_ENCODER_VIDEO || packet->encoder != target_encoder)
		return;

	/* dts_usec is in the output's own interleaving-relative clock, not
	 * the reference tap's absolute clock (see header comment on
	 * clock_offset_us) - pts/dts delta correction still applies within
	 * that clock; with bf=0 pts==dts and the correction is zero, but
	 * compute it anyway in case an encoder reorders after all. */
	int64_t pts_us = packet->dts_usec;
	if (packet->pts != packet->dts && packet->timebase_den)
		pts_us += (packet->pts - packet->dts) * 1000000 * packet->timebase_num / packet->timebase_den;

	{
		const int64_t now_us = (int64_t)(os_gettime_ns() / 1000);
		const int64_t implied_offset = now_us - pts_us;
		int64_t prev = clock_offset_us.load(std::memory_order_relaxed);
		while (implied_offset < prev &&
		       !clock_offset_us.compare_exchange_weak(prev, implied_offset, std::memory_order_relaxed))
			;
	}

	std::lock_guard<std::mutex> lock(queue_mutex);
	if (!running)
		return;

	if ((wait_keyframe && !packet->keyframe) || !packet->size || packet->size > INT_MAX)
		return;

	if (queue.size() >= MAX_QUEUE) {
		/* Decoder fell way behind realtime: drop everything and pick
		 * the stream back up at the next keyframe. */
		for (AVPacket *pkt : queue)
			av_packet_free(&pkt);
		queue.clear();
		wait_keyframe = true;
		resyncs.fetch_add(1);
		return;
	}

	AVPacket *pkt = av_packet_alloc();
	if (!pkt)
		return;
	if (av_new_packet(pkt, (int)packet->size) < 0) {
		av_packet_free(&pkt);
		return;
	}
	memcpy(pkt->data, packet->data, packet->size);
	pkt->pts = pts_us;
	pkt->dts = pts_us;
	if (packet->keyframe) {
		pkt->flags |= AV_PKT_FLAG_KEY;
		/* NVENC only exposes sequence headers once it emits its first packet.
		 * Copy them on the producer thread, where the encoder is still live. */
		uint8_t *headers = nullptr;
		size_t size = 0;
		if (obs_encoder_get_extra_data(packet->encoder, &headers, &size) && headers && size &&
		    size <= INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE) {
			uint8_t *side = av_packet_new_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, size);
			if (!side) {
				av_packet_free(&pkt);
				return;
			}
			memcpy(side, headers, size);
		}
		wait_keyframe = false;
	}

	queue.push_back(pkt);
	queue_cv.notify_one();
}

void QualityScorer::RawVideo(void *param, struct video_data *frame)
{
	QualityScorer *self = static_cast<QualityScorer *>(param);

	std::lock_guard<std::mutex> lock(self->ref_mutex);
	if (!self->started || !frame->data[0])
		return;

	RefFrame ref;
	ref.ts_us = (int64_t)(frame->timestamp / 1000);
	ref.luma.resize((size_t)self->det_width * self->det_height);
	for (uint32_t y = 0; y < self->det_height; y++)
		memcpy(ref.luma.data() + (size_t)y * self->det_width, frame->data[0] + (size_t)y * frame->linesize[0],
		       self->det_width);

	self->refs.push_back(std::move(ref));
	while (self->refs.size() > MAX_REFS)
		self->refs.pop_front();
}

void QualityScorer::DecodeLoop()
{
	os_set_thread_name("quality scorer");

	while (true) {
		AVPacket *pkt = nullptr;
		{
			std::unique_lock<std::mutex> lock(queue_mutex);
			queue_cv.wait(lock, [this] { return !running || !queue.empty(); });
			if (!running)
				return;
			pkt = queue.front();
			queue.pop_front();
		}

		size_t size = 0;
		const uint8_t *headers = av_packet_get_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, &size);
		const bool changed = headers &&
				     (size != decoder_headers.size() || memcmp(headers, decoder_headers.data(), size));
		if (changed)
			decoder_headers.assign(headers, headers + size);
		// These headers configure the decoder context, not the packet payload.
		av_packet_free_side_data(pkt);
		if ((!decoder || changed) && !OpenDecoder(!decoder || hardware_decoder)) {
			av_packet_free(&pkt);
			blog(LOG_WARNING, "[quality-score] failed to open scoring decoder");
			dead = true;
			return;
		}

		auto decode = [this, pkt]() {
			int ret = avcodec_send_packet(decoder, pkt);
			if (ret == AVERROR(EAGAIN)) {
				ret = DrainDecoder();
				if (ret < 0)
					return ret;
				ret = avcodec_send_packet(decoder, pkt);
			}
			return ret < 0 ? ret : DrainDecoder();
		};
		int ret = decode();
		if (ret < 0 && hardware_decoder) {
			blog(LOG_WARNING, "[quality-score] D3D11VA decode or frame transfer failed (%d); using software",
			     ret);
			if (!OpenDecoder(false)) {
				av_packet_free(&pkt);
				dead = true;
				return;
			}
			if (pkt->flags & AV_PKT_FLAG_KEY) {
				ret = decode();
			} else {
				/* The new decoder needs a fresh random access point. */
				std::lock_guard<std::mutex> lock(queue_mutex);
				for (AVPacket *queued : queue)
					av_packet_free(&queued);
				queue.clear();
				wait_keyframe = true;
				resyncs.fetch_add(1);
				ret = 0;
			}
		}
		av_packet_free(&pkt);

		if (ret < 0 && ret != AVERROR_EOF) {
			win_decode_errors++;
			if (++consecutive_errors >= MAX_CONSECUTIVE_ERRORS) {
				blog(LOG_ERROR,
				     "[quality-score] scorer: %u consecutive decode errors, giving up "
				     "(stream itself is unaffected)",
				     consecutive_errors);
				dead = true;
				std::lock_guard<std::mutex> lock(queue_mutex);
				for (AVPacket *p : queue)
					av_packet_free(&p);
				queue.clear();
			}
			continue;
		}
		consecutive_errors = 0;
	}
}

int QualityScorer::DrainDecoder()
{
	int ret;
	while ((ret = avcodec_receive_frame(decoder, dec_frame)) == 0) {
		if (dec_frame->hw_frames_ctx) {
			ret = av_hwframe_transfer_data(cpu_frame, dec_frame, 0);
			if (ret >= 0) {
				if (!logged_hardware_frame) {
					blog(LOG_INFO, "[quality-score] first hardware-decoded frame transferred from D3D11VA");
					logged_hardware_frame = true;
				}
				cpu_frame->pts = dec_frame->pts;
				CompareFrame(cpu_frame);
			}
			av_frame_unref(cpu_frame);
		} else {
			CompareFrame(dec_frame);
		}
		av_frame_unref(dec_frame);
		if (ret < 0)
			return ret;
	}
	return ret == AVERROR(EAGAIN) || ret == AVERROR_EOF ? 0 : ret;
}

void QualityScorer::CompareFrame(AVFrame *frame)
{
	if (frame->pts == AV_NOPTS_VALUE)
		return;

	const int64_t offset = clock_offset_us.load(std::memory_order_relaxed);
	if (offset == INT64_MAX)
		return; // PacketTap() hasn't calibrated the clock offset yet

	const int64_t pts = frame->pts + offset;
	if (pts < next_sample_us)
		return;

	next_sample_us = pts + SAMPLE_INTERVAL_US;
	if (!next_report_us)
		next_report_us = pts + REPORT_INTERVAL_US;

	/* Same fast-bilinear kernel the libobs raw-video conversion uses for
	 * the reference tap, so a hypothetical lossless encode compares equal
	 * instead of eating a kernel-mismatch penalty. yuv->yuv conversion
	 * applies no range change. Scaled once, then compared against every
	 * candidate reference below. */
	sws = sws_getCachedContext(sws, frame->width, frame->height, (AVPixelFormat)frame->format, (int)det_width,
				   (int)det_height, AV_PIX_FMT_YUV420P, SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
	if (!sws)
		return;

	uint8_t *dst[3] = {det_y.data(), det_u.data(), det_v.data()};
	const int dst_linesize[3] = {(int)det_width, (int)(det_width / 2), (int)(det_width / 2)};
	sws_scale(sws, frame->data, frame->linesize, 0, frame->height, dst, dst_linesize);

	/* Find the best-matching reference in the window. the clock offset
	 * above comes from the minimum observed one-way delay, so it is
	 * biased ahead of the true frame by the encoder's constant pipeline
	 * delay; a nearest-by-timestamp match would line frame N up against
	 * frame N+K. Searching [pts - SEARCH_BACK_US, pts + one frame] and
	 * keeping the highest-SSIM candidate is self-correcting. pts only
	 * increases, so references older than the window are dead weight. */
	RefFrame ref;
	bool found = false;
	double chosen_ssim = 0.0;
	{
		std::lock_guard<std::mutex> lock(ref_mutex);
		while (!refs.empty() && refs.front().ts_us < pts - SEARCH_BACK_US)
			refs.pop_front();

		const int64_t hi = pts + frame_dur_us;
		double best_ssim = -1.0;
		size_t best_idx = 0;
		for (size_t i = 0; i < refs.size(); i++) {
			if (refs[i].ts_us > hi)
				break;
			const double s = compute_ssim(refs[i].luma.data(), det_y.data(), det_width, det_height);
			if (s > best_ssim) {
				best_ssim = s;
				best_idx = i;
			}
		}
		if (best_ssim >= 0.0) {
			/* How far the biased content time ran past the matched
			 * (true) frame - i.e. the observed pipeline delay. */
			win_align_sum_ms += (double)(pts - refs[best_idx].ts_us) / 1000.0;
			chosen_ssim = best_ssim;
			ref = std::move(refs[best_idx]);
			refs.erase(refs.begin(), refs.begin() + best_idx + 1);
			found = true;
		}
	}

	if (!found) {
		/* Reference already evicted (decoder lagging several seconds)
		 * or not yet arrived (shouldn't happen - the raw frame always
		 * precedes its packet). Counted, not scored. */
		win_misses++;
	} else {
		/* SSIM can go negative for structurally unrelated frames (a
		 * mismatch, not a quality level) - floor the score at 0. */
		const double ssim = std::max(0.0, chosen_ssim);
		const double psnr = compute_psnr(ref.luma.data(), det_y.data(), det_width, det_height);

		win_samples++;
		win_ssim_sum += ssim;
		win_ssim_min = std::min(win_ssim_min, ssim);
		win_psnr_sum += psnr;

		/* Per-sample score for the frontend's preview overlay. */
		if (sink)
			sink(sink_param, (float)(ssim * 100.0), (float)psnr);
	}

	if (pts < next_report_us)
		return;
	next_report_us = pts + REPORT_INTERVAL_US;

	const uint32_t total_resyncs = resyncs.load();
	const uint32_t new_resyncs = total_resyncs - reported_resyncs;
	reported_resyncs = total_resyncs;

	if (win_samples) {
		const double avg_score = win_ssim_sum / win_samples * 100.0;
		const double avg_align_ms = win_align_sum_ms / win_samples;

		blog(avg_score < SCORE_WARN_THRESHOLD ? LOG_WARNING : LOG_INFO,
		     "[quality-score] stream quality score: %.1f avg / %.1f min of 100 "
		     "(Y-SSIM vs program feed, PSNR %.1f dB avg, %u samples, pipeline delay %.0f ms)",
		     avg_score, win_ssim_min * 100.0, win_psnr_sum / win_samples, win_samples, avg_align_ms);
	}
	if (win_misses || win_decode_errors || new_resyncs) {
		blog(LOG_WARNING,
		     "[quality-score] scorer: %u unmatched samples, %u decode errors, %u queue resyncs "
		     "in the last window",
		     win_misses, win_decode_errors, new_resyncs);
	}

	win_samples = 0;
	win_ssim_sum = 0.0;
	win_ssim_min = 1.0;
	win_psnr_sum = 0.0;
	win_align_sum_ms = 0.0;
	win_misses = 0;
	win_decode_errors = 0;
}
