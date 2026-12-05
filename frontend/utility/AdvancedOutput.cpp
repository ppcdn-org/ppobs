#include "AdvancedOutput.hpp"

#include <abs-ts.h>
#include <utility/audio-encoders.hpp>
#include <utility/EncoderSettingsFile.hpp>
#include <utility/PPCDNVideoBitrate.hpp>
#include <utility/PublishCodecCheck.hpp>
#include <utility/StartMultiTrackVideoStreamingGuard.hpp>
#include <widgets/OBSBasic.hpp>

#include <qt-wrappers.hpp>

using namespace std;

// SetStreamingAudioEncoders installs the single-audio Opus track or the
// dual-audio Opus+AAC pair. Enhanced RTMP's legacy audio framing only fits
// AAC in slot 0; WHIP and MPEG-TS keep Opus first.
static void SetStreamingAudioEncoders(obs_output_t *output, OBSEncoder &opus, OBSEncoder &aac,
				      const char *outputType)
{
	if (!aac) {
		obs_output_set_audio_encoder(output, opus, 0);
		return;
	}

	const bool aacFirst = outputType && strcmp(outputType, "rtmp_output") == 0;
	if (aacFirst) {
		obs_output_set_audio_encoder(output, aac, 0);
		obs_output_set_audio_encoder(output, opus, 1);
	} else {
		obs_output_set_audio_encoder(output, opus, 0);
		obs_output_set_audio_encoder(output, aac, 1);
	}
}

static OBSData GetDataFromJsonFile(const char *jsonFile)
{
	const OBSBasic *basic = OBSBasic::Get();

	const OBSProfile &currentProfile = basic->GetCurrentProfile();

	const std::filesystem::path jsonFilePath = currentProfile.path / std::filesystem::u8path(jsonFile);

	OBSDataAutoRelease data = nullptr;

	if (!jsonFilePath.empty()) {
		BPtr<char> jsonData = os_quick_read_utf8_file(jsonFilePath.u8string().c_str());

		if (!!jsonData) {
			data = obs_data_create_from_json(jsonData);
		}
	}

	if (!data) {
		data = obs_data_create();
	}

	return data.Get();
}

// Loads the settings the settings dialog saved for this specific encoder
// (see EncoderJsonFileName), falling back to the pre-per-encoder shared
// file for profiles that predate the split.
//
// Reading the shared file unconditionally instead - which is what this did
// before - silently ignored everything the user saved: the dialog has
// written only per-encoder files since per-encoder storage was introduced,
// so the output kept streaming with whatever stale values the shared file
// still happened to hold.
static OBSData GetEncoderDataFromJsonFile(const char *base, const char *encoderId)
{
	const OBSBasic *basic = OBSBasic::Get();
	const OBSProfile &currentProfile = basic->GetCurrentProfile();

	OBSData data;
	if (encoderId && *encoderId) {
		const std::string perEncoder = EncoderJsonFileName(base, encoderId);
		const std::filesystem::path perEncoderPath =
			currentProfile.path / std::filesystem::u8path(perEncoder);

		if (std::filesystem::exists(perEncoderPath))
			data = GetDataFromJsonFile(perEncoder.c_str());
	}

	if (!data)
		data = GetDataFromJsonFile(LegacyEncoderJsonFileName(base).c_str());

	// The video settings dialog derives the selected encoder's bitrate from
	// the output resolution (see PPCDNVideoBitrateForResolution), but that
	// value only ever lived in the dialog's in-memory encoder settings.
	// Enforce it here as well so the publish follows the resolution even
	// when the per-encoder JSON still holds an older bitrate - for both
	// H264 and HEVC, since either can be the main Stream encoder. This also
	// sizes the H264 Simulcast ladder and the HEVC auto bitrate (50% of
	// the H264 main) from the same linked value.
	if (data && encoderId && *encoderId && strcmp(base, "streamEncoder") == 0) {
		const char *codec = obs_get_encoder_codec(encoderId);
		if (codec && (strcmp(codec, "h264") == 0 || strcmp(codec, "hevc") == 0)) {
			uint32_t cx = (uint32_t)config_get_uint(basic->Config(), "Video", "OutputCX");
			uint32_t cy = (uint32_t)config_get_uint(basic->Config(), "Video", "OutputCY");
			if (cx < 32 || cy < 32) {
				cx = video_output_get_width(obs_get_video());
				cy = video_output_get_height(obs_get_video());
			}

			const int linkedBitrate = PPCDNVideoBitrateForResolution(cx, cy);
			const int savedBitrate = (int)obs_data_get_int(data, "bitrate");
			if (linkedBitrate > 0 && savedBitrate != linkedBitrate) {
				blog(LOG_INFO, "[PPCDN] linked %s bitrate %d kbps for %ux%u (saved %d)", codec,
				     linkedBitrate, cx, cy, savedBitrate);
				obs_data_set_int(data, "bitrate", linkedBitrate);
			}

			// A 1-second GOP bounds viewer startup latency even when a
			// keyframe request is lost: the worst case is one GOP, not
			// two seconds. The bitrate cost is negligible at these
			// targets and this applies to the streaming ladder only
			// (recordEncoder is unaffected).
			const int savedKeyint = (int)obs_data_get_int(data, "keyint_sec");
			if (savedKeyint != 1) {
				blog(LOG_INFO, "[PPCDN] streaming keyframe interval %d -> 1s for fast startup",
				     savedKeyint);
				obs_data_set_int(data, "keyint_sec", 1);
			}
		}
	}

	return data;
}

static void ApplyEncoderDefaults(OBSData &settings, const obs_encoder_t *encoder)
{
	OBSData dataRet = obs_encoder_get_defaults(encoder);
	obs_data_release(dataRet);

	if (!!settings)
		obs_data_apply(dataRet, settings);
	settings = std::move(dataRet);
}

#define ADV_ARCHIVE_NAME "adv_archive_audio"

#ifdef __APPLE__
static void translate_macvth264_encoder(const char *&encoder)
{
	if (strcmp(encoder, "vt_h264_hw") == 0) {
		encoder = "com.apple.videotoolbox.videoencoder.h264.gva";
	} else if (strcmp(encoder, "vt_h264_sw") == 0) {
		encoder = "com.apple.videotoolbox.videoencoder.h264";
	}
}
#endif

AdvancedOutput::AdvancedOutput(OBSBasic *main_) : BasicOutputHandler(main_)
{
	const char *recType = config_get_string(main->Config(), "AdvOut", "RecType");
	const char *streamEncoder = config_get_string(main->Config(), "AdvOut", "Encoder");
	const char *streamAudioEncoder = config_get_string(main->Config(), "AdvOut", "AudioEncoder");
	// Streaming audio is fixed to the dual Opus+AAC combination; the settings
	// picker has a single entry. Ignore a legacy AAC-only/other saved value so
	// the transport always gets the Opus track it requires.
	{
		const char *codec = obs_get_encoder_codec(streamAudioEncoder);
		if (!codec || strcmp(codec, "opus") != 0)
			streamAudioEncoder = "ffmpeg_opus";
	}
	const char *recordEncoder = config_get_string(main->Config(), "AdvOut", "RecEncoder");
	const char *recAudioEncoder = config_get_string(main->Config(), "AdvOut", "RecAudioEncoder");
	const char *recFormat = config_get_string(main->Config(), "AdvOut", "RecFormat2");
#ifdef __APPLE__
	translate_macvth264_encoder(streamEncoder);
	translate_macvth264_encoder(recordEncoder);
#endif

	// With HEVC/H264 multitrack off, a custom SRT publish's codec follows the
	// Server URL (/hevc, /h264, or none = H264). Swap in the matching encoder
	// family so the whole streaming setup - the main encoder and the
	// Simulcast ladder - uses that codec. See urlPublishCodec.
	std::string urlStreamEncoder = EffectiveStreamEncoderId(streamEncoder);
	streamEncoder = urlStreamEncoder.c_str();

	ffmpegOutput = astrcmpi(recType, "FFmpeg") == 0;
	ffmpegRecording = ffmpegOutput && config_get_bool(main->Config(), "AdvOut", "FFOutputToFile");
	useStreamEncoder = astrcmpi(recordEncoder, "none") == 0;
	useStreamAudioEncoder = astrcmpi(recAudioEncoder, "none") == 0;

	OBSData streamEncSettings = GetEncoderDataFromJsonFile("streamEncoder", streamEncoder);
	OBSData recordEncSettings = GetEncoderDataFromJsonFile("recordEncoder", recordEncoder);

	if (ffmpegOutput) {
		fileOutput = obs_output_create("ffmpeg_output", "adv_ffmpeg_output", nullptr, nullptr);
		if (!fileOutput)
			throw "Failed to create recording FFmpeg output "
			      "(advanced output)";
	} else {
		bool useReplayBuffer = config_get_bool(main->Config(), "AdvOut", "RecRB");
		if (useReplayBuffer) {
			OBSDataAutoRelease hotkey;
			const char *str = config_get_string(main->Config(), "Hotkeys", "ReplayBuffer");
			if (str)
				hotkey = obs_data_create_from_json(str);
			else
				hotkey = nullptr;

			replayBuffer = obs_output_create("replay_buffer", Str("ReplayBuffer"), nullptr, hotkey);

			if (!replayBuffer)
				throw "Failed to create replay buffer output "
				      "(simple output)";

			signal_handler_t *signal = obs_output_get_signal_handler(replayBuffer);

			startReplayBuffer.Connect(signal, "start", OBSStartReplayBuffer, this);
			stopReplayBuffer.Connect(signal, "stop", OBSStopReplayBuffer, this);
			replayBufferStopping.Connect(signal, "stopping", OBSReplayBufferStopping, this);
			replayBufferSaved.Connect(signal, "saved", OBSReplayBufferSaved, this);
		}

		const char *mux = "ffmpeg_muxer";
		if (strcmp(recFormat, "hybrid_mp4") == 0)
			mux = "mp4_output";
		else if (strcmp(recFormat, "hybrid_mov") == 0)
			mux = "mov_output";

		fileOutput = obs_output_create(mux, "adv_file_output", nullptr, nullptr);
		if (!fileOutput)
			throw "Failed to create recording output "
			      "(advanced output)";

		if (!useStreamEncoder) {
			videoRecording = obs_video_encoder_create(recordEncoder, "advanced_video_recording",
								  recordEncSettings, nullptr);
			if (!videoRecording)
				throw "Failed to create recording video "
				      "encoder (advanced output)";
			obs_encoder_release(videoRecording);
		}
	}

	videoStreaming = obs_video_encoder_create(streamEncoder, "advanced_video_stream", streamEncSettings, nullptr);
	if (!videoStreaming)
		throw "Failed to create streaming video encoder "
		      "(advanced output)";
	obs_encoder_release(videoStreaming);

	// WHIP needs an H264 base track, but the user is free to pick HEVC (or
	// AV1) as the main stream encoder - so rather than overriding that
	// choice, add a dedicated H264 encoder alongside it. WHIPOutput picks
	// its base track by codec (see collectVideoLayers() in
	// whip-output.cpp), so this is what keeps the publish from failing with
	// "No H264 video encoder assigned".
	//
	// A single-codec transport (SRT/RTMP) with multitrack on needs one for
	// the same reason, on its own connection: the H264 half publishes the
	// Simulcast ladder alone, and WHIPSimulcastEncoders::Create() only
	// builds the scaled-down layers (slot 0 is by convention the main
	// encoder it reuses - see its SlotCount()). When the main encoder is
	// HEVC it goes to the companion output instead, so without a base here
	// the H264 connection publishes a ladder with no full-resolution layer
	// - mmx logs "contains 2 h264 video tracks" for a 3-layer config.
	const bool isWhipService = strcmp(obs_service_get_id(main->GetService()), "whip_custom") == 0;
	const char *streamCodec = obs_get_encoder_codec(streamEncoder);
	// An HEVC main encoder with multitrack off publishes the HEVC ladder on
	// its own /hevc path (WHIPOutput treats the HEVC layers as primary when
	// no H264 layer is attached), so it must NOT get an H264 base track.
	const bool hevcOnly = isWhipService && whipHevcEncoders == nullptr && streamCodec &&
			      strcmp(streamCodec, "hevc") == 0 &&
			      !config_get_bool(main->Config(), "Stream1", "WHIPHevcH264Multitrack");
	const bool needsWhipH264Base = (isWhipService && !hevcOnly) || whipHevcEncoders != nullptr;
	if (needsWhipH264Base) {
		if (!streamCodec || strcmp(streamCodec, "h264") != 0) {
			std::string h264EncoderId = ResolveWHIPH264EncoderId(streamEncoder);
			// Load H264-specific settings instead of reusing the HEVC
			// streamEncSettings: the H264 ladder's bitrate was configured
			// independently and would be silently overwritten otherwise.
			// Keep h264Settings alive until after obs_video_encoder_create
			// below - the OBSData smart pointer must outlive the raw pointer
			// assignment or the data is freed before the encoder sees it.
			OBSData h264Settings;
			if (whipHevcEncoders != nullptr)
				h264Settings = GetEncoderDataFromJsonFile("streamEncoder",
									    h264EncoderId.c_str());
			obs_data_t *h264BaseSettings = streamEncSettings;
			if (h264Settings)
				h264BaseSettings = h264Settings.Get();
			whipH264Base = obs_video_encoder_create(h264EncoderId.c_str(), "whip_h264_base",
								h264BaseSettings, nullptr);
			if (whipH264Base) {
				obs_encoder_release(whipH264Base);
				EnforceNoBFrames(whipH264Base);
				blog(LOG_INFO, "WHIP: added '%s' as the H264 base track for a '%s' stream encoder",
				     h264EncoderId.c_str(), streamEncoder);
			} else {
				blog(LOG_ERROR, "WHIP: failed to create the H264 base track encoder '%s'",
				     h264EncoderId.c_str());
			}
		}
	}

	uint32_t streamingWidth = 0;
	uint32_t streamingHeight = 0;
	GetStreamingOutputSize(streamingWidth, streamingHeight);

	if (whipSimulcastEncoders != nullptr) {
		// The Simulcast ladder normally follows whatever codec the user
		// picked as the stream encoder. With HEVC/H264 multitrack on,
		// the HEVC ladder is built separately below, so this one has to
		// stay H264 - otherwise picking HEVC as the stream encoder
		// produces two HEVC ladders and no H264 at all, which is both
		// double the encoding work and a publish no H264 player can
		// consume.
		std::string simulcastEncoder = streamEncoder;
		if (whipHevcEncoders != nullptr)
			simulcastEncoder = ResolveWHIPH264EncoderId(streamEncoder);

		OBSData simulcastSettings = streamEncSettings;
		if (whipHevcEncoders != nullptr) {
			OBSData h264Settings = GetEncoderDataFromJsonFile("streamEncoder", simulcastEncoder.c_str());
			if (h264Settings)
				simulcastSettings = h264Settings;
		}
		whipSimulcastEncoders->Create(simulcastEncoder.c_str(), simulcastSettings,
					      config_get_int(main->Config(), "AdvOut", "RescaleFilter"),
					      config_get_int(main->Config(), "Stream1", "WHIPSimulcastTotalLayers"),
					      streamingWidth, streamingHeight, main->Config());
	}
	if (whipHevcEncoders != nullptr) {
		std::string hevcEncoderId = ResolveWHIPHevcEncoderId(streamEncoder);
		if (hevcEncoderId.empty()) {
			blog(LOG_ERROR,
			     "HEVC/H264 multitrack is enabled but no HEVC encoder is available - HEVC WHIP session will fail to start");
		} else {
			// When the user's stream encoder is already HEVC, hand it to
			// the ladder as its base layer instead of letting the ladder
			// create a second full-resolution HEVC encoder. This avoids
			// two cases of a duplicate full-res HEVC track:
			//
			// WHIP (no hevcStreamOutput): both would go on streamOutput
			//   and collectVideoLayers() would count one layer too many.
			// SRT (hevcStreamOutput exists): the HEVC ladder goes on
			//   its own output so there is no slot collision, but
			//   encoding the same full-res frame twice wastes GPU.
			//
			// For SRT the ladder still needs its own main on the
			// companion output, so only pass existingMain for WHIP.
			const char *streamCodec = obs_get_encoder_codec(streamEncoder);
			const bool mainIsHevc = streamCodec && strcmp(streamCodec, "hevc") == 0;
			const bool useExistingMain = mainIsHevc && !StreamTransportIsSingleCodec(main->GetService());

			// The ladder's layer bitrates are derived from these settings.
			// When the main encoder is H264 (the usual multitrack case),
			// streamEncSettings is the H264 encoder's config and would size
			// the HEVC ladder off the H264 bitrate - both ladders then run at
			// e.g. 5 Mbps and the publish totals ~2x. Use the HEVC encoder's
			// own saved settings instead, the same way the H264 Simulcast
			// ladder above loads the H264 config. When the main IS HEVC,
			// streamEncSettings already is that config.
			OBSData hevcSettings;
			obs_data_t *hevcBaseSettings = streamEncSettings;
			if (!mainIsHevc) {
				hevcSettings = GetEncoderDataFromJsonFile("streamEncoder", hevcEncoderId.c_str());
				if (hevcSettings)
					hevcBaseSettings = hevcSettings.Get();
			}

			// HEVC auto bitrates are derived from the H264 main. When
			// the main itself is HEVC, use the saved H264 base config
			// (the ladder still publishes an independent H264 track)
			// and fall back to the HEVC main only if it is absent.
			int h264MainBitrate = 0;
			if (mainIsHevc) {
				std::string h264EncoderId = ResolveWHIPH264EncoderId(streamEncoder);
				OBSData h264Settings =
					GetEncoderDataFromJsonFile("streamEncoder", h264EncoderId.c_str());
				if (h264Settings)
					h264MainBitrate = (int)obs_data_get_int(h264Settings, "bitrate");
				if (h264MainBitrate <= 0 && streamEncSettings)
					h264MainBitrate = (int)obs_data_get_int(streamEncSettings, "bitrate");
			} else if (streamEncSettings) {
				h264MainBitrate = (int)obs_data_get_int(streamEncSettings, "bitrate");
			}

			whipHevcEncoders->Create(hevcEncoderId, hevcBaseSettings, h264MainBitrate,
						 config_get_int(main->Config(), "AdvOut", "RescaleFilter"),
						 config_get_int(main->Config(), "Stream1", "WHIPSimulcastTotalLayers"),
						 streamingWidth, streamingHeight, main->Config(),
						 useExistingMain ? videoStreaming : nullptr);
		}
	}

	const char *rate_control =
		obs_data_get_string(useStreamEncoder ? streamEncSettings : recordEncSettings, "rate_control");
	if (!rate_control)
		rate_control = "";
	usesBitrate = astrcmpi(rate_control, "CBR") == 0 || astrcmpi(rate_control, "VBR") == 0 ||
		      astrcmpi(rate_control, "ABR") == 0;

	for (int i = 0; i < MAX_AUDIO_MIXES; i++) {
		char name[19];
		snprintf(name, sizeof(name), "adv_record_audio_%d", i);

		recordTrack[i] = obs_audio_encoder_create(useStreamAudioEncoder ? streamAudioEncoder : recAudioEncoder,
							  name, nullptr, i, nullptr);

		if (!recordTrack[i]) {
			throw "Failed to create audio encoder "
			      "(advanced output)";
		}

		obs_encoder_release(recordTrack[i]);

		snprintf(name, sizeof(name), "adv_stream_audio_%d", i);
		streamTrack[i] = obs_audio_encoder_create(streamAudioEncoder, name, nullptr, i, nullptr);

		if (!streamTrack[i]) {
			throw "Failed to create streaming audio encoders "
			      "(advanced output)";
		}

		obs_encoder_release(streamTrack[i]);
	}

	std::string id;
	int streamTrackIndex = config_get_int(main->Config(), "AdvOut", "TrackIndex") - 1;
	streamAudioEnc =
		obs_audio_encoder_create(streamAudioEncoder, "adv_stream_audio", nullptr, streamTrackIndex, nullptr);
	if (!streamAudioEnc)
		throw "Failed to create streaming audio encoder "
		      "(advanced output)";
	const char *streamAudioCodec = obs_encoder_get_codec(streamAudioEnc);
	obs_encoder_release(streamAudioEnc);

	/* Streaming audio is always the ppobs dual-audio combination: Opus is the
	 * primary track and AAC is published alongside it. The settings UI exposes
	 * a single "ffmpeg opus + aac" entry, so the old DualAudioAACOpus toggle
	 * is gone. Dual audio still replaces the multi-track audio layout and is
	 * only valid for a single streaming audio mix. */
	const int multiTrackAudioMixes = config_get_int(main->Config(), "AdvOut", "StreamMultiTrackAudioMixes");
	const bool singleStreamAudioMix =
		multiTrackAudioMixes != 0 && (multiTrackAudioMixes & (multiTrackAudioMixes - 1)) == 0;

	if (streamAudioCodec && strcmp(streamAudioCodec, "opus") == 0 && singleStreamAudioMix) {
		const char *aac_id = GetSimpleAACEncoderForBitrate(128);
		if (aac_id) {
			streamAudioAACEnc = obs_audio_encoder_create(aac_id, "adv_stream_audio_aac", nullptr,
								    streamTrackIndex, nullptr);
			if (streamAudioAACEnc)
				obs_encoder_release(streamAudioAACEnc);
		}
		if (!streamAudioAACEnc)
			blog(LOG_WARNING, "Dual audio is enabled but no AAC encoder is available; "
					  "falling back to Opus only");
	}

	id = "";
	int vodTrack = config_get_int(main->Config(), "AdvOut", "VodTrackIndex") - 1;
	streamArchiveEnc = obs_audio_encoder_create(streamAudioEncoder, ADV_ARCHIVE_NAME, nullptr, vodTrack, nullptr);
	if (!streamArchiveEnc)
		throw "Failed to create archive audio encoder "
		      "(advanced output)";
	obs_encoder_release(streamArchiveEnc);

	startRecording.Connect(obs_output_get_signal_handler(fileOutput), "start", OBSStartRecording, this);
	stopRecording.Connect(obs_output_get_signal_handler(fileOutput), "stop", OBSStopRecording, this);
	recordStopping.Connect(obs_output_get_signal_handler(fileOutput), "stopping", OBSRecordStopping, this);
	recordFileChanged.Connect(obs_output_get_signal_handler(fileOutput), "file_changed", OBSRecordFileChanged,
				  this);
}

void AdvancedOutput::UpdateStreamSettings()
{
	bool applyServiceSettings = config_get_bool(main->Config(), "AdvOut", "ApplyServiceSettings");
	bool enforceBitrate = !config_get_bool(main->Config(), "Stream1", "IgnoreRecommended");
	bool dynBitrate = config_get_bool(main->Config(), "Output", "DynamicBitrate");
	// Same URL-driven codec selection as the constructor: apply the matching
	// encoder's saved settings to videoStreaming, not the configured
	// encoder's (which may be the other codec). See urlPublishCodec.
	std::string effectiveStreamEncoder = EffectiveStreamEncoderId(
		config_get_string(main->Config(), "AdvOut", "Encoder"));
	const char *streamEncoder = effectiveStreamEncoder.c_str();

	OBSData settings = GetEncoderDataFromJsonFile("streamEncoder", streamEncoder);
	ApplyEncoderDefaults(settings, videoStreaming);

	if (applyServiceSettings) {
		int bitrate = (int)obs_data_get_int(settings, "bitrate");
		int keyint_sec = (int)obs_data_get_int(settings, "keyint_sec");
		obs_service_apply_encoder_settings(main->GetService(), settings, nullptr);
		if (!enforceBitrate) {
			int maxVideoBitrate;
			int maxAudioBitrate;
			obs_service_get_max_bitrate(main->GetService(), &maxVideoBitrate, &maxAudioBitrate);

			std::string videoBitRateLogString = maxVideoBitrate > 0 ? std::to_string(maxVideoBitrate)
										: "None";
			std::string audioBitRateLogString = maxAudioBitrate > 0 ? std::to_string(maxAudioBitrate)
										: "None";

			blog(LOG_INFO,
			     "User is ignoring service bitrate limits.\n"
			     "Service Recommendations:\n"
			     "\tvideo bitrate: %s\n"
			     "\taudio bitrate: %s",
			     videoBitRateLogString.c_str(), audioBitRateLogString.c_str());

			obs_data_set_int(settings, "bitrate", bitrate);
		}

		int enforced_keyint_sec = (int)obs_data_get_int(settings, "keyint_sec");
		if (keyint_sec != 0 && keyint_sec < enforced_keyint_sec)
			obs_data_set_int(settings, "keyint_sec", keyint_sec);
	} else {
		blog(LOG_WARNING, "User is ignoring service settings.");
	}

	if (dynBitrate && strstr(streamEncoder, "nvenc") != nullptr)
		obs_data_set_bool(settings, "lookahead", false);

	video_t *video = obs_get_video();
	enum video_format format = video_output_get_format(video);

	switch (format) {
	case VIDEO_FORMAT_I420:
	case VIDEO_FORMAT_NV12:
	case VIDEO_FORMAT_I010:
	case VIDEO_FORMAT_P010:
		break;
	default:
		obs_encoder_set_preferred_video_format(videoStreaming, VIDEO_FORMAT_NV12);
	}

	obs_encoder_update(videoStreaming, settings);
	EnforceNoBFrames(videoStreaming);
	if (whipSimulcastEncoders != nullptr) {
		// With HEVC/H264 multitrack on and an HEVC stream encoder,
		// `settings` above is the HEVC encoder's configuration, but the
		// H264 Simulcast ladder was created from the separately-saved
		// H264 encoder config and sizes every scaled layer proportionally
		// to the H264 base's own bitrate (see SetupOutputs). Fetch that
		// config here too - feeding it the HEVC settings re-sizes each
		// scaled H264 layer off the HEVC main bitrate instead (e.g. a
		// 3.0M H264 base gets 0.67M/0.17M layers instead of 1.33M/0.33M),
		// so the H264 half silently runs well below its configured
		// bitrate and both the status bar and the wire total come out
		// low.
		OBSData simulcastSettings = settings;
		if (whipHevcEncoders != nullptr) {
			std::string h264EncoderId = ResolveWHIPH264EncoderId(streamEncoder);
			OBSData h264Settings = GetEncoderDataFromJsonFile("streamEncoder", h264EncoderId.c_str());
			if (h264Settings)
				simulcastSettings = h264Settings;
		}
		whipSimulcastEncoders->Update(simulcastSettings, obs_data_get_int(simulcastSettings, "bitrate"),
					      main->Config());
	}
	if (whipHevcEncoders != nullptr && whipHevcEncoders->HasMainEncoder()) {
		// Mirror the H264 branch above: when the main encoder is H264, the
		// HEVC ladder has its own encoder and must be updated from the HEVC
		// encoder's saved config, not from the H264 main's settings (which
		// would force the HEVC ladder to the H264 bitrate). Only when the
		// main itself is HEVC do the two share one config.
		const char *mainCodec = obs_encoder_get_codec(videoStreaming);
		const bool mainIsHevc = mainCodec && strcmp(mainCodec, "hevc") == 0;

		OBSData hevcSettings;
		obs_data_t *hevcUpdate = settings;
		if (!mainIsHevc) {
			std::string hevcEncoderId = ResolveWHIPHevcEncoderId(streamEncoder);
			hevcSettings = GetEncoderDataFromJsonFile("streamEncoder", hevcEncoderId.c_str());
			if (hevcSettings)
				hevcUpdate = hevcSettings.Get();
		}

		int h264MainBitrate = 0;
		if (mainIsHevc) {
			std::string h264EncoderId = ResolveWHIPH264EncoderId(streamEncoder);
			OBSData h264Settings = GetEncoderDataFromJsonFile("streamEncoder", h264EncoderId.c_str());
			if (h264Settings)
				h264MainBitrate = (int)obs_data_get_int(h264Settings, "bitrate");
			if (h264MainBitrate <= 0 && settings)
				h264MainBitrate = (int)obs_data_get_int(settings, "bitrate");
		} else if (settings) {
			h264MainBitrate = (int)obs_data_get_int(settings, "bitrate");
		}

		whipHevcEncoders->Update(hevcUpdate, h264MainBitrate, main->Config());
	}
}

inline void AdvancedOutput::UpdateRecordingSettings()
{
	const char *recordEncoder = config_get_string(main->Config(), "AdvOut", "RecEncoder");
	OBSData settings = GetEncoderDataFromJsonFile("recordEncoder", recordEncoder);
	obs_encoder_update(videoRecording, settings);
}

void AdvancedOutput::Update()
{
	UpdateStreamSettings();
	if (!useStreamEncoder && !ffmpegOutput)
		UpdateRecordingSettings();
	UpdateAudioSettings();
}

inline bool AdvancedOutput::allowsMultiTrack()
{
	const char *protocol = nullptr;
	obs_service_t *service_obj = main->GetService();
	protocol = obs_service_get_protocol(service_obj);
	if (!protocol)
		return false;
	return astrcmpi_n(protocol, SRT_PROTOCOL, strlen(SRT_PROTOCOL)) == 0 ||
	       astrcmpi_n(protocol, RIST_PROTOCOL, strlen(RIST_PROTOCOL)) == 0;
}

inline void AdvancedOutput::SetupStreaming()
{
	const char *rescaleRes = config_get_string(main->Config(), "AdvOut", "RescaleRes");
	int rescaleFilter = config_get_int(main->Config(), "AdvOut", "RescaleFilter");
	int multiTrackAudioMixes = config_get_int(main->Config(), "AdvOut", "StreamMultiTrackAudioMixes");
	unsigned int cx = 0;
	unsigned int cy = 0;
	int idx = 0;
	bool is_multitrack_output = allowsMultiTrack();

	if (rescaleFilter != OBS_SCALE_DISABLE && rescaleRes && *rescaleRes) {
		if (sscanf(rescaleRes, "%ux%u", &cx, &cy) != 2) {
			cx = 0;
			cy = 0;
		}
	}

	if (!is_multitrack_output) {
		obs_output_set_audio_encoder(streamOutput, streamAudioEnc, 0);
	} else {
		for (int i = 0; i < MAX_AUDIO_MIXES; i++) {
			if ((multiTrackAudioMixes & (1 << i)) != 0) {
				obs_output_set_audio_encoder(streamOutput, streamTrack[i], idx);
				idx++;
			}
		}
	}

	obs_encoder_set_scaled_size(videoStreaming, cx, cy);
	obs_encoder_set_gpu_scale_type(videoStreaming, (obs_scale_type)rescaleFilter);

	const char *id = obs_service_get_id(main->GetService());
	if (strcmp(id, "rtmp_custom") == 0) {
		OBSDataAutoRelease settings = obs_data_create();
		obs_service_apply_encoder_settings(main->GetService(), settings, nullptr);
		obs_encoder_update(videoStreaming, settings);
		EnforceNoBFrames(videoStreaming);
	}
}

inline void AdvancedOutput::SetupRecording()
{
	const char *path = config_get_string(main->Config(), "AdvOut", "RecFilePath");
	const char *mux = config_get_string(main->Config(), "AdvOut", "RecMuxerCustom");
	const char *rescaleRes = config_get_string(main->Config(), "AdvOut", "RecRescaleRes");
	int rescaleFilter = config_get_int(main->Config(), "AdvOut", "RecRescaleFilter");
	int tracks;

	const char *recFormat = config_get_string(main->Config(), "AdvOut", "RecFormat2");

	bool is_fragmented = strncmp(recFormat, "fragmented", 10) == 0;
	bool flv = strcmp(recFormat, "flv") == 0;

	if (flv)
		tracks = config_get_int(main->Config(), "AdvOut", "FLVTrack");
	else
		tracks = config_get_int(main->Config(), "AdvOut", "RecTracks");

	OBSDataAutoRelease settings = obs_data_create();
	unsigned int cx = 0;
	unsigned int cy = 0;
	int idx = 0;

	/* Hack to allow recordings without any audio tracks selected. It is no
	 * longer possible to select such a configuration in settings, but legacy
	 * configurations might still have this configured and we don't want to
	 * just break them. */
	if (tracks == 0)
		tracks = config_get_int(main->Config(), "AdvOut", "TrackIndex");

	if (useStreamEncoder) {
		obs_output_set_video_encoder(fileOutput, videoStreaming);
		if (replayBuffer)
			obs_output_set_video_encoder(replayBuffer, videoStreaming);
	} else {
		if (rescaleFilter != OBS_SCALE_DISABLE && rescaleRes && *rescaleRes) {
			if (sscanf(rescaleRes, "%ux%u", &cx, &cy) != 2) {
				cx = 0;
				cy = 0;
			}
		}

		obs_encoder_set_scaled_size(videoRecording, cx, cy);
		obs_encoder_set_gpu_scale_type(videoRecording, (obs_scale_type)rescaleFilter);
		obs_output_set_video_encoder(fileOutput, videoRecording);
		if (replayBuffer)
			obs_output_set_video_encoder(replayBuffer, videoRecording);
	}

	if (!flv) {
		for (int i = 0; i < MAX_AUDIO_MIXES; i++) {
			if ((tracks & (1 << i)) != 0) {
				obs_output_set_audio_encoder(fileOutput, recordTrack[i], idx);
				if (replayBuffer)
					obs_output_set_audio_encoder(replayBuffer, recordTrack[i], idx);
				idx++;
			}
		}
	} else if (flv && tracks != 0) {
		obs_output_set_audio_encoder(fileOutput, recordTrack[tracks - 1], idx);

		if (replayBuffer)
			obs_output_set_audio_encoder(replayBuffer, recordTrack[tracks - 1], idx);
	}

	// Use fragmented MOV/MP4 if user has not already specified custom movflags
	if (is_fragmented && (!mux || strstr(mux, "movflags") == NULL)) {
		string mux_frag = "movflags=frag_keyframe+empty_moov+delay_moov";
		if (mux) {
			mux_frag += " ";
			mux_frag += mux;
		}
		obs_data_set_string(settings, "muxer_settings", mux_frag.c_str());
	} else {
		if (is_fragmented)
			blog(LOG_WARNING, "User enabled fragmented recording, "
					  "but custom muxer settings contained movflags.");
		obs_data_set_string(settings, "muxer_settings", mux);
	}

	obs_data_set_string(settings, "path", path);
	obs_output_update(fileOutput, settings);
	if (replayBuffer)
		obs_output_update(replayBuffer, settings);
}

inline void AdvancedOutput::SetupFFmpeg()
{
	const char *url = config_get_string(main->Config(), "AdvOut", "FFURL");
	int vBitrate = config_get_int(main->Config(), "AdvOut", "FFVBitrate");
	int gopSize = config_get_int(main->Config(), "AdvOut", "FFVGOPSize");
	bool rescale = config_get_bool(main->Config(), "AdvOut", "FFRescale");
	const char *rescaleRes = config_get_string(main->Config(), "AdvOut", "FFRescaleRes");
	const char *formatName = config_get_string(main->Config(), "AdvOut", "FFFormat");
	const char *mimeType = config_get_string(main->Config(), "AdvOut", "FFFormatMimeType");
	const char *muxCustom = config_get_string(main->Config(), "AdvOut", "FFMCustom");
	const char *vEncoder = config_get_string(main->Config(), "AdvOut", "FFVEncoder");
	int vEncoderId = config_get_int(main->Config(), "AdvOut", "FFVEncoderId");
	const char *vEncCustom = config_get_string(main->Config(), "AdvOut", "FFVCustom");
	int aBitrate = config_get_int(main->Config(), "AdvOut", "FFABitrate");
	int aMixes = config_get_int(main->Config(), "AdvOut", "FFAudioMixes");
	const char *aEncoder = config_get_string(main->Config(), "AdvOut", "FFAEncoder");
	int aEncoderId = config_get_int(main->Config(), "AdvOut", "FFAEncoderId");
	const char *aEncCustom = config_get_string(main->Config(), "AdvOut", "FFACustom");

	OBSDataArrayAutoRelease audio_names = obs_data_array_create();

	for (size_t i = 0; i < MAX_AUDIO_MIXES; i++) {
		string cfg_name = "Track";
		cfg_name += to_string((int)i + 1);
		cfg_name += "Name";

		const char *audioName = config_get_string(main->Config(), "AdvOut", cfg_name.c_str());

		OBSDataAutoRelease item = obs_data_create();
		obs_data_set_string(item, "name", audioName);
		obs_data_array_push_back(audio_names, item);
	}

	OBSDataAutoRelease settings = obs_data_create();

	obs_data_set_array(settings, "audio_names", audio_names);
	obs_data_set_string(settings, "url", url);
	obs_data_set_string(settings, "format_name", formatName);
	obs_data_set_string(settings, "format_mime_type", mimeType);
	obs_data_set_string(settings, "muxer_settings", muxCustom);
	obs_data_set_int(settings, "gop_size", gopSize);
	obs_data_set_int(settings, "video_bitrate", vBitrate);
	obs_data_set_string(settings, "video_encoder", vEncoder);
	obs_data_set_int(settings, "video_encoder_id", vEncoderId);
	obs_data_set_string(settings, "video_settings", vEncCustom);
	obs_data_set_int(settings, "audio_bitrate", aBitrate);
	obs_data_set_string(settings, "audio_encoder", aEncoder);
	obs_data_set_int(settings, "audio_encoder_id", aEncoderId);
	obs_data_set_string(settings, "audio_settings", aEncCustom);

	if (rescale && rescaleRes && *rescaleRes) {
		int width;
		int height;
		int val = sscanf(rescaleRes, "%dx%d", &width, &height);

		if (val == 2 && width && height) {
			obs_data_set_int(settings, "scale_width", width);
			obs_data_set_int(settings, "scale_height", height);
		}
	}

	obs_output_set_mixers(fileOutput, aMixes);
	obs_output_set_media(fileOutput, obs_get_video(), obs_get_audio());
	obs_output_update(fileOutput, settings);
}

static inline void SetEncoderName(obs_encoder_t *encoder, const char *name, const char *defaultName)
{
	obs_encoder_set_name(encoder, (name && *name) ? name : defaultName);
}

inline void AdvancedOutput::UpdateAudioSettings()
{
	bool applyServiceSettings = config_get_bool(main->Config(), "AdvOut", "ApplyServiceSettings");
	bool enforceBitrate = !config_get_bool(main->Config(), "Stream1", "IgnoreRecommended");
	int streamTrackIndex = config_get_int(main->Config(), "AdvOut", "TrackIndex");
	int vodTrackIndex = config_get_int(main->Config(), "AdvOut", "VodTrackIndex");
	const char *audioEncoder = config_get_string(main->Config(), "AdvOut", "AudioEncoder");
	const char *recAudioEncoder = config_get_string(main->Config(), "AdvOut", "RecAudioEncoder");

	bool is_multitrack_output = allowsMultiTrack();

	OBSDataAutoRelease settings[MAX_AUDIO_MIXES];

	for (size_t i = 0; i < MAX_AUDIO_MIXES; i++) {
		string cfg_name = "Track";
		cfg_name += to_string((int)i + 1);
		cfg_name += "Name";
		const char *name = config_get_string(main->Config(), "AdvOut", cfg_name.c_str());

		string def_name = "Track";
		def_name += to_string((int)i + 1);
		SetEncoderName(recordTrack[i], name, def_name.c_str());
		SetEncoderName(streamTrack[i], name, def_name.c_str());
	}

	for (size_t i = 0; i < MAX_AUDIO_MIXES; i++) {
		int track = (int)(i + 1);
		settings[i] = obs_data_create();
		obs_data_set_int(settings[i], "bitrate", GetAudioBitrate(i, recAudioEncoder));

		obs_encoder_update(recordTrack[i], settings[i]);

		obs_data_set_int(settings[i], "bitrate", GetAudioBitrate(i, audioEncoder));

		if (!is_multitrack_output) {
			if (track == streamTrackIndex || track == vodTrackIndex) {
				if (applyServiceSettings) {
					int bitrate = (int)obs_data_get_int(settings[i], "bitrate");
					obs_service_apply_encoder_settings(main->GetService(), nullptr, settings[i]);

					if (!enforceBitrate)
						obs_data_set_int(settings[i], "bitrate", bitrate);
				}
			}

			if (track == streamTrackIndex)
				obs_encoder_update(streamAudioEnc, settings[i]);
			if (streamAudioAACEnc && track == streamTrackIndex)
				obs_encoder_update(streamAudioAACEnc, settings[i]);
			if (track == vodTrackIndex)
				obs_encoder_update(streamArchiveEnc, settings[i]);
		} else {
			obs_encoder_update(streamTrack[i], settings[i]);
		}
	}
}

void AdvancedOutput::SetupOutputs()
{
	obs_encoder_set_video(videoStreaming, obs_get_video());
	if (videoRecording)
		obs_encoder_set_video(videoRecording, obs_get_video());
	if (whipH264Base)
		obs_encoder_set_video(whipH264Base, obs_get_video());
	if (whipSimulcastEncoders != nullptr)
		whipSimulcastEncoders->SetVideo();
	if (whipHevcEncoders != nullptr)
		whipHevcEncoders->SetVideo();
	for (size_t i = 0; i < MAX_AUDIO_MIXES; i++) {
		obs_encoder_set_audio(streamTrack[i], obs_get_audio());
		obs_encoder_set_audio(recordTrack[i], obs_get_audio());
	}
	obs_encoder_set_audio(streamAudioEnc, obs_get_audio());
	if (streamAudioAACEnc)
		obs_encoder_set_audio(streamAudioAACEnc, obs_get_audio());
	obs_encoder_set_audio(streamArchiveEnc, obs_get_audio());

	SetupStreaming();

	if (ffmpegOutput)
		SetupFFmpeg();
	else
		SetupRecording();
}

int AdvancedOutput::GetAudioBitrate(size_t i, const char *id) const
{
	static const char *names[] = {
		"Track1Bitrate", "Track2Bitrate", "Track3Bitrate", "Track4Bitrate", "Track5Bitrate", "Track6Bitrate",
	};
	int bitrate = (int)config_get_uint(main->Config(), "AdvOut", names[i]);
	return FindClosestAvailableAudioBitrate(id, bitrate);
}

inline std::optional<size_t> AdvancedOutput::VodTrackMixerIdx(obs_service_t *service)
{
	int streamTrackIndex = config_get_int(main->Config(), "AdvOut", "TrackIndex");
	bool vodTrackEnabled = config_get_bool(main->Config(), "AdvOut", "VodTrackEnabled");
	int vodTrackIndex = config_get_int(main->Config(), "AdvOut", "VodTrackIndex");
	bool enableForCustomServer = config_get_bool(App()->GetUserConfig(), "General", "EnableCustomServerVodTrack");

	const char *id = obs_service_get_id(service);
	if (strcmp(id, "rtmp_custom") == 0) {
		vodTrackEnabled = enableForCustomServer ? vodTrackEnabled : false;
	} else {
		OBSDataAutoRelease settings = obs_service_get_settings(service);
		const char *service = obs_data_get_string(settings, "service");
		if (!ServiceSupportsVodTrack(service))
			vodTrackEnabled = false;
	}

	if (vodTrackEnabled && streamTrackIndex != vodTrackIndex)
		return {vodTrackIndex - 1};
	return std::nullopt;
}

inline void AdvancedOutput::SetupVodTrack(obs_service_t *service)
{
	/* Slot 1 is the AAC track of a dual-audio publish. */
	if (streamAudioAACEnc)
		return;

	if (VodTrackMixerIdx(service).has_value())
		obs_output_set_audio_encoder(streamOutput, streamArchiveEnc, 1);
	else
		clear_archive_encoder(streamOutput, ADV_ARCHIVE_NAME);
}

std::shared_future<void> AdvancedOutput::SetupStreaming(obs_service_t *service,
							SetupStreamingContinuation_t continuation)
{
	int multiTrackAudioMixes = config_get_int(main->Config(), "AdvOut", "StreamMultiTrackAudioMixes");

	bool is_multitrack_output = allowsMultiTrack();

	if (!useStreamEncoder || (!ffmpegOutput && !obs_output_active(fileOutput))) {
		UpdateStreamSettings();
	}

	UpdateAudioSettings();

	if (!Active())
		SetupOutputs();

	Auth *auth = main->GetAuth();
	if (auth)
		auth->OnStreamConfig();

	/* --------------------- */

	const char *type = GetStreamOutputType(service);
	if (!type) {
		continuation(false);
		return StartMultitrackVideoStreamingGuard::MakeReadyFuture();
	}

	const char *audio_encoder_id = config_get_string(main->Config(), "AdvOut", "AudioEncoder");
	int streamTrackIndex = config_get_int(main->Config(), "AdvOut", "TrackIndex") - 1;

	auto handle_multitrack_video_result = [this, type = std::string{type}, is_multitrack_output,
					       multiTrackAudioMixes](std::optional<bool> multitrackVideoResult) {
		if (multitrackVideoResult.has_value())
			return multitrackVideoResult.value();

		/* XXX: this is messy and disgusting and should be refactored */
		if (outputType != type) {
			streamDelayStarting.Disconnect();
			streamStopping.Disconnect();
			startStreaming.Disconnect();
			stopStreaming.Disconnect();

			streamOutput = obs_output_create(type.c_str(), "adv_stream", nullptr, nullptr);
			if (!streamOutput) {
				blog(LOG_WARNING, "Creation of stream output type '%s' failed!", type.c_str());
				return false;
			}

			obs_output_add_packet_callback(streamOutput, abs_ts_sei_inject, nullptr);

			streamDelayStarting.Connect(obs_output_get_signal_handler(streamOutput), "starting",
						    OBSStreamStarting, this);
			streamStopping.Connect(obs_output_get_signal_handler(streamOutput), "stopping",
					       OBSStreamStopping, this);

			startStreaming.Connect(obs_output_get_signal_handler(streamOutput), "start", OBSStartStreaming,
					       this);
			stopStreaming.Connect(obs_output_get_signal_handler(streamOutput), "stop", OBSStopStreaming,
					      this);

			outputType = type;
		}

		// Multitrack over a transport that carries one video codec per
		// connection needs a second publish for the HEVC ladder - see
		// BasicOutputHandler::hevcStreamOutput. WHIP negotiates both
		// codecs within one session and needs none of this.
		SetupCompanionStream(type.c_str(), obs_encoder_get_codec(videoStreaming));

		// Single-codec transport (SRT/RTMP) with HEVC/H264 multitrack
		// publishes the HEVC half on a separate output (hevcStreamOutput).
		// The main streamOutput must only carry H264 encoders - putting
		// the HEVC main encoder there alongside H264 simulcast layers
		// makes the MPEG-TS muxer reject the mix ("encoder 1 is 'h264',
		// expected 'hevc'").
		const char *streamCodec = obs_encoder_get_codec(videoStreaming);
		const bool hevcOnSeparateOutput = hevcStreamOutput != nullptr && streamCodec &&
						  strcmp(streamCodec, "hevc") == 0;
		if (!hevcOnSeparateOutput) {
			obs_output_set_video_encoder(streamOutput, videoStreaming);
		}
		if (whipSimulcastEncoders != nullptr) {
			whipSimulcastEncoders->SetStreamOutput(streamOutput);
		}
		if (whipHevcEncoders != nullptr && whipHevcEncoders->HasMainEncoder()) {
			if (hevcStreamOutput) {
				// Single-codec transport: the HEVC ladder goes on
				// its own output/connection, starting at slot 0
				// since it shares nothing with the H264 one.
				whipHevcEncoders->SetStreamOutput(hevcStreamOutput, 0);
				SetStreamingAudioEncoders(hevcStreamOutput, streamAudioEnc,
							  streamAudioAACEnc, type.c_str());
			} else {
				// HEVC's ladder starts right after H264's own slots (main +
				// its Simulcast layers) - see collectVideoLayers() in
				// whip-output.cpp, which tells the two codecs' layers apart
				// purely by obs_encoder_get_codec(), not by slot range.
				//
				// The boundary has to come from how many slots the H264 side
				// actually filled, not from WHIPSimulcastTotalLayers: when the
				// stream encoder is HEVC, slot 0 holds that HEVC encoder rather
				// than an H264 one, so the config value overshoots and leaves a
				// hole. collectVideoLayers() stops at the first empty slot, so a
				// hole drops every track past it.
				uint32_t h264SlotCount = whipSimulcastEncoders
								 ? (uint32_t)whipSimulcastEncoders->SlotCount()
								 : 1;
				whipHevcEncoders->SetStreamOutput(streamOutput, h264SlotCount);
			}
		}
		if (whipH264Base) {
			uint32_t baseSlot;
			if (hevcOnSeparateOutput) {
				// Single-codec transport: this output carries the H264
				// half alone, and slot 0 is free because the (HEVC) main
				// encoder went to the companion output above. The ladder
				// occupies slots 1..N by convention
				// (WHIPSimulcastEncoders::SetStreamOutput), so slot 0 is
				// both where the full-resolution base belongs and the only
				// slot that keeps the ladder gap-free.
				baseSlot = 0;
			} else {
				// Placed after the Simulcast/HEVC ladders so it cannot
				// overwrite one of their slots, but immediately after them
				// rather than at the end of the slot array:
				// collectVideoLayers() breaks at the first empty slot, so
				// parking this at MAX_OUTPUT_VIDEO_ENCODERS-1 hid it behind
				// a gap and the publish lost its H264 base track.
				baseSlot = 1;
				if (whipSimulcastEncoders != nullptr)
					baseSlot = (uint32_t)whipSimulcastEncoders->SlotCount();
				if (whipHevcEncoders != nullptr && whipHevcEncoders->HasMainEncoder())
					baseSlot += (uint32_t)whipHevcEncoders->SlotsUsed();
			}
			if (baseSlot < MAX_OUTPUT_VIDEO_ENCODERS)
				obs_output_set_video_encoder2(streamOutput, whipH264Base, baseSlot);
			else
				blog(LOG_ERROR, "WHIP: no encoder slot left for the H264 base track");
		}
		if (!is_multitrack_output || streamAudioAACEnc) {
			SetStreamingAudioEncoders(streamOutput, streamAudioEnc, streamAudioAACEnc, type.c_str());
		} else {
			int idx = 0;
			for (int i = 0; i < MAX_AUDIO_MIXES; i++) {
				if ((multiTrackAudioMixes & (1 << i)) != 0) {
					obs_output_set_audio_encoder(streamOutput, streamTrack[i], idx);
					idx++;
				}
			}
		}

		return true;
	};

	return SetupMultitrackVideo(service, audio_encoder_id, static_cast<size_t>(streamTrackIndex),
				    VodTrackMixerIdx(service), [=](std::optional<bool> res) {
					    continuation(handle_multitrack_video_result(res));
				    });
}

bool AdvancedOutput::StartStreaming(obs_service_t *service)
{
	// A codec-pinned publish path is only enforced by the server once the
	// stream's codec becomes visible to it, which for SRT is after the
	// connection is up - OBS would otherwise see a working connection drop
	// and retry forever, with no local explanation. Fail here instead.
	const char *serverURL = obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_SERVER_URL);
	if (std::string err = CheckPublishCodecMatchesURL(
		    serverURL ? serverURL : "",
		    obs_encoder_get_codec(videoStreaming),
		    whipHevcEncoders != nullptr, StreamTransportIsSingleCodec(service));
	    !err.empty()) {
		lastError = err;
		blog(LOG_ERROR, "%s", err.c_str());
		return false;
	}

	// With multitrack on a single-codec transport this publish carries the
	// H264 half, and publishes to its own /h264 path rather than the
	// configured one (see SetupCompanionStream).
	obs_output_set_service(streamOutput, PrimaryPublishService(service));

	bool reconnect = config_get_bool(main->Config(), "Output", "Reconnect");
	int retryDelay = config_get_int(main->Config(), "Output", "RetryDelay");
	int maxRetries = config_get_int(main->Config(), "Output", "MaxRetries");
	int whipDisconnectGraceSec = config_get_int(main->Config(), "Output", "WhipDisconnectGraceSec");
	int whipReconnectBackoffSec = config_get_int(main->Config(), "Output", "WhipReconnectBackoffSec");
	bool useDelay = config_get_bool(main->Config(), "Output", "DelayEnable");
	int delaySec = config_get_int(main->Config(), "Output", "DelaySec");
	bool preserveDelay = config_get_bool(main->Config(), "Output", "DelayPreserve");
	const char *bindIP = config_get_string(main->Config(), "Output", "BindIP");
	const char *ipFamily = config_get_string(main->Config(), "Output", "IPFamily");
#ifdef _WIN32
	bool enableNewSocketLoop = config_get_bool(main->Config(), "Output", "NewSocketLoopEnable");
	bool enableLowLatencyMode = config_get_bool(main->Config(), "Output", "LowLatencyEnable");
#endif
	bool enableDynBitrate = config_get_bool(main->Config(), "Output", "DynamicBitrate");

	if (multitrackVideo && multitrackVideoActive &&
	    !multitrackVideo->HandleIncompatibleSettings(main, main->Config(), service, enableDynBitrate)) {
		multitrackVideoActive = false;
		return false;
	}

	bool is_rtmp = false;
	bool is_whip = false;
	obs_service_t *service_obj = main->GetService();
	const char *protocol = obs_service_get_protocol(service_obj);
	if (protocol) {
		if (astrcmpi_n(protocol, RTMP_PROTOCOL, strlen(RTMP_PROTOCOL)) == 0)
			is_rtmp = true;
		else if (astrcmpi(protocol, "WHIP") == 0)
			is_whip = true;
	}

	// HEVC-only WHIP publish (HEVC encoder with multitrack off) has no H264
	// layer, so P2P (H264-only) cannot be offered; keep the output from
	// arming a probe/signaling session that would have no video to send.
	const char *streamCodec = videoStreaming ? obs_encoder_get_codec(videoStreaming) : nullptr;
	const bool hevcOnly = is_whip && streamCodec && strcmp(streamCodec, "hevc") == 0 &&
			      !config_get_bool(main->Config(), "Stream1", "WHIPHevcH264Multitrack");

	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_string(settings, "bind_ip", bindIP);
	obs_data_set_string(settings, "ip_family", ipFamily);
#ifdef _WIN32
	obs_data_set_bool(settings, "new_socket_loop_enabled", enableNewSocketLoop);
	obs_data_set_bool(settings, "low_latency_mode_enabled", enableLowLatencyMode);
#endif
	obs_data_set_bool(settings, "dyn_bitrate", enableDynBitrate);
	obs_data_set_bool(settings, "ppcdn_p2p_enabled", P2PStreamingEnabled() && !hevcOnly);
	obs_data_set_int(settings, "ppcdn_p2p_max_sessions", P2PStreamingMaxSessions());
	obs_data_set_int(settings, "whip_disconnect_grace_sec", whipDisconnectGraceSec);
	obs_data_set_int(settings, "whip_reconnect_backoff_sec", whipReconnectBackoffSec);
	// WHIPOutput::multitrackEnabled() reads this output-private setting
	// (see whip-output.cpp), not Stream1.WHIPHevcH264Multitrack directly -
	// it has to be forwarded here, the same as the two settings above,
	// or the HEVC session never gets enabled even when the checkbox is on
	// and whipHevcEncoders already built the HEVC encoder ladder.
	obs_data_set_bool(settings, "whip_hevc_h264_multitrack",
			  config_get_bool(main->Config(), "Stream1", "WHIPHevcH264Multitrack"));

	auto streamOutput = StreamingOutput(); // shadowing is sort of bad, but also convenient

	obs_output_update(streamOutput, settings);

	if (!reconnect)
		maxRetries = 0;

	obs_output_set_delay(streamOutput, useDelay ? delaySec : 0, preserveDelay ? OBS_OUTPUT_DELAY_PRESERVE : 0);

	// WHIPOutput applies its configured linear backoff immediately before
	// signaling a reconnect. Do not overwrite that per-attempt delay with
	// the generic exponential RetryDelay on the next StartStreaming call.
	obs_output_set_reconnect_settings(streamOutput, maxRetries, is_whip ? 0 : retryDelay);
	if (is_rtmp) {
		SetupVodTrack(service);
	}

	// Video encoder initialization below (obs_output_start ->
	// obs_output_initialize_encoders) synchronously opens GPU-backed encoder
	// sessions (e.g. QSV texture-sharing encoders sharing a single D3D11
	// device across the main encoder and all WHIP simulcast layers). If a
	// video settings change (resolution, simulcast layer count, etc.) was
	// just applied, the graphics thread may still have pending work from
	// that change queued up. obs_queue_task with wait=true blocks until an
	// empty task has run on the graphics thread, so encoder creation always
	// starts from a settled GPU/graphics state instead of racing it.
	obs_queue_task(
		OBS_TASK_GRAPHICS, [](void *) {}, nullptr, true);

	// Same hard limits as WHIP for every transport (SRT/ERTMP included).
	std::string limitError;
	if (!CheckStreamLimits(limitError)) {
		lastError = limitError;
		blog(LOG_ERROR, "%s", limitError.c_str());
		return false;
	}

	// Strong-consistency start (design 禮4.1): the HEVC publish goes up
	// first, so a failure there costs nothing visible. If the H264 half
	// then fails, the HEVC half is torn back down rather than left
	// publishing a stream no H264 player can use.
	if (!StartCompanionStream())
		return false;

	obs_output_set_video_encoder_fallback(streamOutput,
					      !multitrackVideoActive && IsPPCDNEncoderFallbackService(service));
	if (obs_output_start(streamOutput)) {
		if (multitrackVideo && multitrackVideoActive)
			multitrackVideo->StartedStreaming();
		// SRT (and any non-WHIP) publish joins the P2P mesh via a companion
		// output sharing the same (bf=0) H264 + audio encoders; no-op for WHIP.
		StartP2PCompanion(videoStreaming, streamAudioEnc);
		// Optional H264-only crop publish (Settings > Video > General).
		StartCropOutput(service, videoStreaming, streamAudioEnc);
		return true;
	}

	StopCompanionStream(true);

	if (multitrackVideo && multitrackVideoActive)
		multitrackVideoActive = false;

	const char *error = obs_output_get_last_error(streamOutput);
	bool hasLastError = error && *error;
	if (hasLastError)
		lastError = error;
	else
		lastError = string();

	const char *type = obs_output_get_id(streamOutput);
	blog(LOG_WARNING, "Stream output type '%s' failed to start!%s%s", type, hasLastError ? "  Last Error: " : "",
	     hasLastError ? error : "");
	return false;
}

bool AdvancedOutput::StartRecording()
{
	const char *path;
	const char *recFormat;
	const char *filenameFormat;
	bool noSpace = false;
	bool overwriteIfExists = false;
	bool splitFile;
	const char *splitFileType;
	int splitFileTime;
	int splitFileSize;

	if (!useStreamEncoder) {
		if (!ffmpegOutput) {
			UpdateRecordingSettings();
		}
	} else if (!obs_output_active(StreamingOutput())) {
		UpdateStreamSettings();
	}

	UpdateAudioSettings();

	if (!Active())
		SetupOutputs();

	if (!ffmpegOutput || ffmpegRecording) {
		path = config_get_string(main->Config(), "AdvOut", ffmpegRecording ? "FFFilePath" : "RecFilePath");
		recFormat = config_get_string(main->Config(), "AdvOut", ffmpegRecording ? "FFExtension" : "RecFormat2");
		filenameFormat = config_get_string(main->Config(), "Output", "FilenameFormatting");
		overwriteIfExists = config_get_bool(main->Config(), "Output", "OverwriteIfExists");
		noSpace = config_get_bool(main->Config(), "AdvOut",
					  ffmpegRecording ? "FFFileNameWithoutSpace" : "RecFileNameWithoutSpace");
		splitFile = config_get_bool(main->Config(), "AdvOut", "RecSplitFile");

		string strPath = GetRecordingFilename(path, recFormat, noSpace, overwriteIfExists, filenameFormat,
						      ffmpegRecording);

		OBSDataAutoRelease settings = obs_data_create();
		obs_data_set_string(settings, ffmpegRecording ? "url" : "path", strPath.c_str());

		if (splitFile) {
			splitFileType = config_get_string(main->Config(), "AdvOut", "RecSplitFileType");
			splitFileTime = (astrcmpi(splitFileType, "Time") == 0)
						? config_get_int(main->Config(), "AdvOut", "RecSplitFileTime")
						: 0;
			splitFileSize = (astrcmpi(splitFileType, "Size") == 0)
						? config_get_int(main->Config(), "AdvOut", "RecSplitFileSize")
						: 0;
			string ext = GetFormatExt(recFormat);
			obs_data_set_string(settings, "directory", path);
			obs_data_set_string(settings, "format", filenameFormat);
			obs_data_set_string(settings, "extension", ext.c_str());
			obs_data_set_bool(settings, "allow_spaces", !noSpace);
			obs_data_set_bool(settings, "allow_overwrite", overwriteIfExists);
			obs_data_set_bool(settings, "split_file", true);
			obs_data_set_int(settings, "max_time_sec", splitFileTime * 60);
			obs_data_set_int(settings, "max_size_mb", splitFileSize);
		}

		obs_output_update(fileOutput, settings);
	}

	if (!obs_output_start(fileOutput)) {
		QString error_reason;
		const char *error = obs_output_get_last_error(fileOutput);
		if (error)
			error_reason = QT_UTF8(error);
		else
			error_reason = QTStr("Output.StartFailedGeneric");
		QMessageBox::critical(main, QTStr("Output.StartRecordingFailed"), error_reason);
		return false;
	}

	return true;
}

bool AdvancedOutput::StartReplayBuffer()
{
	const char *path;
	const char *recFormat;
	const char *filenameFormat;
	bool noSpace = false;
	bool overwriteIfExists = false;
	const char *rbPrefix;
	const char *rbSuffix;
	int rbTime;
	int rbSize;

	if (!useStreamEncoder) {
		if (!ffmpegOutput)
			UpdateRecordingSettings();
	} else if (!obs_output_active(StreamingOutput())) {
		UpdateStreamSettings();
	}

	UpdateAudioSettings();

	if (!Active())
		SetupOutputs();

	if (!ffmpegOutput || ffmpegRecording) {
		path = config_get_string(main->Config(), "AdvOut", ffmpegRecording ? "FFFilePath" : "RecFilePath");
		recFormat = config_get_string(main->Config(), "AdvOut", ffmpegRecording ? "FFExtension" : "RecFormat2");
		filenameFormat = config_get_string(main->Config(), "Output", "FilenameFormatting");
		overwriteIfExists = config_get_bool(main->Config(), "Output", "OverwriteIfExists");
		noSpace = config_get_bool(main->Config(), "AdvOut",
					  ffmpegRecording ? "FFFileNameWithoutSpace" : "RecFileNameWithoutSpace");
		rbPrefix = config_get_string(main->Config(), "SimpleOutput", "RecRBPrefix");
		rbSuffix = config_get_string(main->Config(), "SimpleOutput", "RecRBSuffix");
		rbTime = config_get_int(main->Config(), "AdvOut", "RecRBTime");
		rbSize = config_get_int(main->Config(), "AdvOut", "RecRBSize");

		string f = GetFormatString(filenameFormat, rbPrefix, rbSuffix);
		string ext = GetFormatExt(recFormat);

		OBSDataAutoRelease settings = obs_data_create();

		obs_data_set_string(settings, "directory", path);
		obs_data_set_string(settings, "format", f.c_str());
		obs_data_set_string(settings, "extension", ext.c_str());
		obs_data_set_bool(settings, "allow_spaces", !noSpace);
		obs_data_set_int(settings, "max_time_sec", rbTime);
		obs_data_set_int(settings, "max_size_mb", usesBitrate ? 0 : rbSize);

		obs_output_update(replayBuffer, settings);
	}

	if (!obs_output_start(replayBuffer)) {
		QString error_reason;
		const char *error = obs_output_get_last_error(replayBuffer);
		if (error)
			error_reason = QT_UTF8(error);
		else
			error_reason = QTStr("Output.StartFailedGeneric");
		QMessageBox::critical(main, QTStr("Output.StartReplayFailed"), error_reason);
		return false;
	}

	return true;
}

void AdvancedOutput::StopStreaming(bool force)
{
	StopCompanionStream(force);
	StopCropOutput(force);

	auto output = StreamingOutput();
	if (force && output)
		obs_output_force_stop(output);
	else if (multitrackVideo && multitrackVideoActive)
		multitrackVideo->StopStreaming();
	else
		obs_output_stop(output);
}

void AdvancedOutput::StopRecording(bool force)
{
	if (force)
		obs_output_force_stop(fileOutput);
	else
		obs_output_stop(fileOutput);
}

void AdvancedOutput::StopReplayBuffer(bool force)
{
	if (force)
		obs_output_force_stop(replayBuffer);
	else
		obs_output_stop(replayBuffer);
}

bool AdvancedOutput::StreamingActive() const
{
	return obs_output_active(StreamingOutput());
}

bool AdvancedOutput::RecordingActive() const
{
	return obs_output_active(fileOutput);
}

bool AdvancedOutput::ReplayBufferActive() const
{
	return obs_output_active(replayBuffer);
}
