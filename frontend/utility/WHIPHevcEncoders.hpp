#pragma once

#include <utility/ForceNoBFrames.hpp>
#include <utility/WHIPSimulcastEncoders.hpp>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

// HEVC/H264 multitrack simulcast feature - see
// docs/design/whip-hevc-h264-multitrack-simulcast-design.zh-CN.md §4.1.
//
// Builds the HEVC encoder ladder for the dual-codec (HEVC+H264 multitrack)
// publish. It mirrors WHIPSimulcastEncoders' H264 ladder: same per-layer
// resolution (including PPCDN's fixed 4K/2K ladder), and each HEVC level
// defaults to 50% of the H264 bitrate at that level (or its own manually
// edited value when "HEVC auto" is unchecked in Settings > Stream). It
// always starts from its own dedicated HEVC encoder rather than reusing the
// main Stream encoder. The ladder's layer count follows
// Stream1.WHIPSimulcastTotalLayers, capped at WHIPHevcEncoders::kMaxLayers
// (3 for the dual-codec publish) - so unchecking "Follow Main" per layer and
// resolution steps behave identically to the H264 side; only the encoder
// identity, codec, and default bitrate ratio differ. An HEVC-only publish
// (multitrack off) does not use this struct; it builds its ladder through
// WHIPSimulcastEncoders with the HEVC encoder and may use up to 4 layers.

// Picks a HEVC encoder id to pair with the given H264 encoder id: prefers
// the same hardware vendor's HEVC encoder when the user's H264 pick is
// hardware-accelerated (matching encoder families tend to share the same
// underlying session limits and behavior), and falls back to the first
// HEVC encoder OBS has registered at all. Returns an empty string if no
// HEVC encoder is available - the caller must treat that as "cannot start
// multitrack", not fall back to H264 (see the design doc's §4.1 "对无法创
// 建 HEVC encoder 的情况，启动失败并明确提示").
static inline std::string ResolveWHIPHevcEncoderId(const std::string &h264EncoderId)
{
	struct VendorHint {
		const char *h264Substr;
		const char *hevcId;
	};
	// Ordered by how the underlying vendor plugins name their H264/HEVC
	// pairs (obs-qsv11, obs-nvenc, obs-amf on Windows; VideoToolbox on
	// macOS) - see plugins/obs-qsv11/obs-qsv11.c, plugins/obs-nvenc/nvenc.c,
	// plugins/obs-amf's registration, and translate_macvth264_encoder()
	// in AdvancedOutput.cpp for the matching VideoToolbox ids.
	static const VendorHint hints[] = {
		{"qsv", "obs_qsv11_hevc"},
		{"nvenc", "obs_nvenc_hevc_tex"},
		{"amf", "h265_texture_amf"},
		{"videotoolbox", "com.apple.videotoolbox.videoencoder.ave.hevc"},
	};

	auto encoderRegistered = [](const char *id) {
		size_t i = 0;
		const char *val;
		while (obs_enum_encoder_types(i++, &val))
			if (strcmp(val, id) == 0)
				return true;
		return false;
	};

	for (const auto &hint : hints) {
		if (h264EncoderId.find(hint.h264Substr) != std::string::npos && encoderRegistered(hint.hevcId))
			return hint.hevcId;
	}

	// No vendor match (e.g. software x264, or a hardware family with no
	// HEVC counterpart registered) - fall back to whatever HEVC encoder
	// OBS has, if any.
	size_t i = 0;
	const char *val;
	while (obs_enum_encoder_types(i++, &val)) {
		const char *codec = obs_get_encoder_codec(val);
		if (codec && strcmp(codec, "hevc") == 0 && obs_get_encoder_type(val) == OBS_ENCODER_VIDEO)
			return val;
	}
	return std::string();
}

// WHIP always needs H264 as its base track. Convert an HEVC/AV1 encoder
// saved by an older profile to the matching H264 encoder family; this is
// also used as a runtime guard when the user starts streaming without first
// opening Settings (where non-H264 WHIP choices are filtered out).
static inline std::string ResolveWHIPH264EncoderId(const std::string &encoderId)
{
	const char *codec = obs_get_encoder_codec(encoderId.c_str());
	if (codec && strcmp(codec, "h264") == 0)
		return encoderId;

	struct Fallback {
		const char *sourceSubstring;
		const char *h264Id;
	};
	static const Fallback fallbacks[] = {
		{"nvenc", "obs_nvenc_h264_tex"},
		{"qsv", "obs_qsv11_v2"},
		{"amf", "h264_texture_amf"},
		{"videotoolbox", "com.apple.videotoolbox.videoencoder.ave.avc"},
	};

	for (const auto &fallback : fallbacks) {
		if (encoderId.find(fallback.sourceSubstring) != std::string::npos &&
		    obs_get_encoder_codec(fallback.h264Id))
			return fallback.h264Id;
	}
	return "obs_x264";
}

// PPCDN's HEVC pricing rule: at the same resolution HEVC runs at 50% of
// the H264 bitrate. Auto bitrates are derived here; a non-zero explicit
// value saved by Settings > Stream overrides that for the level.
static inline int WHIPHevcAutoBitrate(int h264Bitrate)
{
	return h264Bitrate > 0 ? std::max(1, h264Bitrate / 2) : 0;
}

// Returns true and fills bitrate when the user has explicitly disabled the
// auto 50% rule for this level. A missing auto flag means auto (same
// defaulting convention as WHIPSimulcastLayer::followMain).
static inline bool WHIPHevcBitrateOverride(config_t *config, const char *autoKey, const char *valueKey,
					   int &bitrate)
{
	if (!config)
		return false;

	const bool automatic = !config_has_user_value(config, "Stream1", autoKey) ||
			       config_get_bool(config, "Stream1", autoKey);
	if (automatic)
		return false;

	const int value = static_cast<int>(config_get_int(config, "Stream1", valueKey));
	if (value <= 0)
		return false;

	bitrate = value;
	return true;
}

struct WHIPHevcEncoders {
public:
	// Dual-codec (HEVC+H264) publishes cap the ladder at 3 layers. A
	// single-codec HEVC publish uses WHIPSimulcastEncoders (up to 4)
	// instead of this struct.
	static constexpr int kMaxLayers = 3;

	static constexpr const char *kMainBitrateAutoKey = "WHIPHevcBitrateAuto";
	static constexpr const char *kMainBitrateKey = "WHIPHevcBitrateKbps";

	static inline std::string LayerBitrateAutoKey(int slot)
	{
		return "WHIPSimulcastLayer" + std::to_string(slot) + "HevcBitrateAuto";
	}

	static inline std::string LayerBitrateKey(int slot)
	{
		return "WHIPSimulcastLayer" + std::to_string(slot) + "HevcBitrateKbps";
	}

	static inline std::string LayerBitrateExplicitKey(int slot)
	{
		return "WHIPSimulcastLayer" + std::to_string(slot) + "HevcBitrateExplicit";
	}

	static bool LayerBitrateOverride(config_t *config, int slot, int &bitrate)
	{
		int value;
		if (!WHIPHevcBitrateOverride(config, LayerBitrateAutoKey(slot).c_str(), LayerBitrateKey(slot).c_str(),
					     value))
			return false;
		// Older settings saved the small-tier clamp as a manual value. An
		// unmarked 186 cannot be distinguished from that generated value.
		if (value == ppobs_push_limits::kSmallSpecBitrateKbps &&
		    !config_get_bool(config, "Stream1", LayerBitrateExplicitKey(slot).c_str()))
			return false;
		bitrate = value;
		return true;
	}

	static int MainBitrate(int h264Bitrate, config_t *config)
	{
		int bitrate = WHIPHevcAutoBitrate(h264Bitrate);
		WHIPHevcBitrateOverride(config, kMainBitrateAutoKey, kMainBitrateKey, bitrate);
		return bitrate;
	}

	static int LayerBitrate(int h264LayerBitrate, int slot, config_t *config, uint32_t width, uint32_t height)
	{
		if (ppobs_push_limits::IsSmallSpec(width, height))
			return ppobs_push_limits::kSmallSpecBitrateKbps;
		int bitrate = WHIPHevcAutoBitrate(h264LayerBitrate);
		LayerBitrateOverride(config, slot, bitrate);
		return bitrate;
	}

	// hevcEncoderId must be non-empty and already validated as an
	// available HEVC encoder (see ResolveWHIPHevcEncoderId) - this
	// struct does not fall back to H264 on failure, matching the
	// strong-consistency start requirement.
	// existingMain, when non-null, is an already-created HEVC encoder the
	// caller publishes as its main stream track; the ladder adopts it as
	// its base layer instead of creating its own. Creating a second one
	// would put two full-resolution HEVC tracks on the output, so
	// collectVideoLayers() (whip-output.cpp) would count one layer more
	// than the user configured and the server would reject the offer.
	// Mirrors how WHIPSimulcastEncoders reuses the main encoder for H264.
	void Create(const std::string &hevcEncoderId, obs_data_t *videoSettings, int h264MainBitrate,
		    int rescaleFilter, int requestedTotalLayers, uint32_t outputWidth, uint32_t outputHeight,
		    config_t *config = nullptr, obs_encoder_t *existingMain = nullptr)
	{
		if (rescaleFilter == OBS_SCALE_DISABLE)
			rescaleFilter = OBS_SCALE_BICUBIC;

		int totalLayers = std::min(requestedTotalLayers, kMaxLayers);
		if (totalLayers < 1)
			totalLayers = 1;

		// The HEVC ladders follow the H264 main's bitrate unless the
		// caller couldn't provide one (e.g. Simple output creates the
		// encoders before Update() feeds their settings).
		const int h264Reference = h264MainBitrate > 0
						  ? h264MainBitrate
						  : (videoSettings
							     ? static_cast<int>(obs_data_get_int(videoSettings, "bitrate"))
							     : 0);
		const int hevcMainBitrate = MainBitrate(h264Reference, config);

		if (existingMain) {
			// OBSEncoder (OBSSafeRef) takes its own reference on
			// assignment, so sharing this encoder with the caller's
			// videoStreaming is safe without any extra bookkeeping for
			// its lifetime. ownsMainEncoder below is a separate concern
			// from that safety: SetStreamOutput() still needs to know
			// the caller already placed this exact encoder at its own
			// output slot, so it doesn't register the same pointer at
			// a second slot too (see that method's comment).
			mainEncoder = existingMain;
			ownsMainEncoder = false;
		} else {
			OBSDataAutoRelease mainSettings =
				videoSettings ? obs_data_create_from_json(obs_data_get_json(videoSettings)) : nullptr;
			if (mainSettings && hevcMainBitrate > 0)
				obs_data_set_int(mainSettings, "bitrate", hevcMainBitrate);
			// See WHIPSimulcastEncoders::Create: this ladder is created
			// outside the WHIP service, so it must opt in to repeated
			// parameter sets itself or late-joining viewers get no
			// VPS/SPS/PPS and cannot decode H265.
			if (mainSettings)
				obs_data_set_bool(mainSettings, "repeat_headers", true);
			mainEncoder =
				obs_video_encoder_create(hevcEncoderId.c_str(), "whip_hevc_main", mainSettings, nullptr);
			if (!mainEncoder) {
				blog(LOG_ERROR, "Failed to create main HEVC encoder '%s' for WHIP HEVC/H264 multitrack",
				     hevcEncoderId.c_str());
				return;
			}
			obs_encoder_set_video(mainEncoder, obs_get_video());
			obs_encoder_release(mainEncoder);
			ownsMainEncoder = true;
		}

		// Covers both branches above: the separately-created HEVC main and
		// the existingMain owned by the caller (already enforced there, so
		// this is idempotent).
		ForceEncoderNoBFrames(mainEncoder);

		if (totalLayers <= 1)
			return;

		usingCustomLayer.assign(totalLayers, false);

		auto widthStep = outputWidth / totalLayers;
		auto heightStep = outputHeight / totalLayers;
		std::string encoder_name = "whip_hevc_layer_0";

		// Same rid convention as WHIPSimulcastEncoders::Create(): slot
		// numbering (1, 2, ...) matches the H264 side's per-layer
		// config keys ("WHIPSimulcastLayer<slot>...") so a HEVC layer
		// and its equivalently-numbered H264 layer follow the same
		// user-configured resolution ladder and, by default, take half
		// of that H264 layer's bitrate. Settings > Stream's per-layer
		// row also carries the HEVC auto/manual override fields.
		for (int i = totalLayers - 1; i > 0; i--) {
			encoder_name.back() = std::to_string(i).at(0);

			int slot = totalLayers - i;
			WHIPSimulcastLayer custom;
			bool haveCustom = GetWHIPSimulcastLayerConfig(config, slot, &custom);

			uint32_t width, height;
			if (haveCustom && !custom.followMain) {
				usingCustomLayer[i] = true;
				width = custom.width;
				height = custom.height;
			} else if (!GetPPCDNSimulcastLayerSize(outputWidth, outputHeight, slot, totalLayers, width,
							       height)) {
				width = widthStep * i;
				width -= width % 2;
				height = heightStep * i;
				height -= height % 2;
			}

			OBSDataAutoRelease layerSettings;
			if (videoSettings) {
				layerSettings = obs_data_create_from_json(obs_data_get_json(videoSettings));
				obs_data_set_bool(layerSettings, "repeat_headers", true);

				// The H264 layer at this slot is what the HEVC layer
				// must be measured against: a custom H264 layer
				// bitrate when Follow Main is off, otherwise the
				// proportional share of the H264 main. HEVC then
				// takes half of that unless explicitly overridden.
				const int h264LayerBitrate =
					(haveCustom && !custom.followMain)
						? custom.bitrateKbps
						: static_cast<int>(WHIPSimulcastProportionalBitrate(
							  h264Reference, outputWidth, outputHeight, width, height));
				const int hevcLayerBitrate =
					LayerBitrate(h264LayerBitrate, slot, config, width, height);

				if (hevcLayerBitrate > 0)
					obs_data_set_int(layerSettings, "bitrate", hevcLayerBitrate);

				const int64_t layerBitrate = obs_data_get_int(layerSettings, "bitrate");
				const int64_t mainMaxBitrate = obs_data_get_int(layerSettings, "max_bitrate");
				if (mainMaxBitrate > 0 && h264Reference > 0) {
					int64_t layerMax = mainMaxBitrate * layerBitrate / h264Reference;
					if (layerMax < layerBitrate)
						layerMax = layerBitrate;
					obs_data_set_int(layerSettings, "max_bitrate", layerMax);
				}
			}

			auto layerEncoder =
				obs_video_encoder_create(hevcEncoderId.c_str(), encoder_name.c_str(), layerSettings, nullptr);
			if (layerEncoder) {
				obs_encoder_set_video(layerEncoder, obs_get_video());
				obs_encoder_set_scaled_size(layerEncoder, width, height);
				obs_encoder_set_gpu_scale_type(layerEncoder, (obs_scale_type)rescaleFilter);
				ForceEncoderNoBFrames(layerEncoder);
				hevcLayerEncoders.push_back(layerEncoder);
				obs_encoder_release(layerEncoder);
			} else {
				blog(LOG_WARNING, "Failed to create HEVC Simulcast layer encoder (WHIPHevcEncoders)");
			}
		}
	}

	void Update(obs_data_t *videoSettings, int h264MainBitrate, config_t *config = nullptr)
	{
		if (!mainEncoder)
			return;

		const int h264Reference = h264MainBitrate > 0
						  ? h264MainBitrate
						  : (videoSettings
							     ? static_cast<int>(obs_data_get_int(videoSettings, "bitrate"))
							     : 0);
		const int hevcMainBitrate = MainBitrate(h264Reference, config);

		OBSDataAutoRelease mainSettings =
			videoSettings ? obs_data_create_from_json(obs_data_get_json(videoSettings)) : nullptr;
		if (mainSettings && hevcMainBitrate > 0)
			obs_data_set_int(mainSettings, "bitrate", hevcMainBitrate);
		obs_encoder_update(mainEncoder, mainSettings);
		ForceEncoderNoBFrames(mainEncoder);

		uint32_t outputWidth = video_output_get_width(obs_get_video());
		uint32_t outputHeight = video_output_get_height(obs_get_video());

		for (size_t idx = 0; idx < hevcLayerEncoders.size(); idx++) {
			OBSDataAutoRelease layerSettings = obs_data_create_from_json(obs_data_get_json(videoSettings));

			WHIPSimulcastLayer custom;
			int slot = static_cast<int>(idx) + 1;
			const bool customBitrate = GetWHIPSimulcastLayerConfig(config, slot, &custom) &&
						   !custom.followMain;
			const uint32_t layerWidth = obs_encoder_get_width(hevcLayerEncoders[idx]);
			const uint32_t layerHeight = obs_encoder_get_height(hevcLayerEncoders[idx]);
			const int h264LayerBitrate =
				customBitrate
					? custom.bitrateKbps
					: static_cast<int>(WHIPSimulcastProportionalBitrate(
						  h264Reference, outputWidth, outputHeight, layerWidth, layerHeight));
			const int hevcLayerBitrate =
				LayerBitrate(h264LayerBitrate, slot, config, layerWidth, layerHeight);

			if (hevcLayerBitrate > 0)
				obs_data_set_int(layerSettings, "bitrate", hevcLayerBitrate);

			obs_encoder_update(hevcLayerEncoders[idx], layerSettings);
			ForceEncoderNoBFrames(hevcLayerEncoders[idx]);
		}
	}

	void SetVideoFormat(enum video_format format)
	{
		if (mainEncoder)
			obs_encoder_set_preferred_video_format(mainEncoder, format);
		for (auto enc : hevcLayerEncoders)
			obs_encoder_set_preferred_video_format(enc, format);
	}

	// See WHIPSimulcastEncoders::SetVideo()'s identical comment - rebinds
	// every encoder to the current video mix after a video reset.
	void SetVideo()
	{
		if (mainEncoder)
			obs_encoder_set_video(mainEncoder, obs_get_video());
		for (auto enc : hevcLayerEncoders)
			obs_encoder_set_video(enc, obs_get_video());
	}

	// Assigns this ladder to encoder slots starting at firstSlot -
	// distinct from H264's slots (0..N) so WHIPOutput::collectVideoLayers
	// can tell the two codecs' layers apart purely by
	// obs_encoder_get_codec() (see whip-output.cpp), without needing to
	// know slot ranges itself.
	//
	// When mainEncoder is borrowed (existingMain, !ownsMainEncoder), the
	// caller has already placed it at its own slot (videoStreaming's slot
	// 0) - re-placing the same encoder pointer at firstSlot here would
	// register it under two slot indices, and collectVideoLayers() (which
	// scans by slot, not by distinct encoder) would then count it twice,
	// reporting one HEVC layer more than actually exists and pushing the
	// offer over mmx's Simulcast cap. Only place mainEncoder here - and
	// only then advance where the additional layers start - when this
	// ladder created it itself.
	void SetStreamOutput(obs_output_t *streamOutput, uint32_t firstSlot)
	{
		if (!mainEncoder)
			return;
		uint32_t layerStart = firstSlot;
		if (ownsMainEncoder) {
			obs_output_set_video_encoder2(streamOutput, mainEncoder, firstSlot);
			layerStart = firstSlot + 1;
		}
		for (size_t i = 0; i < hevcLayerEncoders.size(); i++)
			obs_output_set_video_encoder2(streamOutput, hevcLayerEncoders[i],
						      layerStart + static_cast<uint32_t>(i));
	}

	bool HasMainEncoder() const { return mainEncoder != nullptr; }
	int LayerCount() const { return mainEncoder ? static_cast<int>(hevcLayerEncoders.size()) + 1 : 0; }
	// SlotsUsed is LayerCount() minus the borrowed main encoder when this
	// ladder doesn't own it (see SetStreamOutput) - the number of *new*
	// output slots SetStreamOutput actually fills, for callers computing
	// where to place something after this ladder (e.g. whipH264Base in
	// AdvancedOutput.cpp). Distinct from LayerCount(), which is the
	// logical layer count regardless of slot sharing.
	int SlotsUsed() const
	{
		if (!mainEncoder)
			return 0;
		return ownsMainEncoder ? LayerCount() : LayerCount() - 1;
	}

private:
	OBSEncoder mainEncoder;
	bool ownsMainEncoder = false;
	std::vector<OBSEncoder> hevcLayerEncoders;
	std::vector<bool> usingCustomLayer;
};
