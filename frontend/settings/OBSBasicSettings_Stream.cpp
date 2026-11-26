#include "OBSBasicSettings.hpp"

#ifdef YOUTUBE_ENABLED
#include <docks/YouTubeAppDock.hpp>
#endif
#include <oauth/OAuth.hpp>
#ifdef YOUTUBE_ENABLED
#include <utility/YoutubeApiWrappers.hpp>
#endif
#include <widgets/OBSBasic.hpp>
#include <utility/PPCDNPublishEndpoint.hpp>
#include <utility/platform.hpp>
#include <utility/WHIPSimulcastEncoders.hpp>
#include <push-stream-limits.hpp>

#include <properties-view.hpp>
#include <qt-wrappers.hpp>

#include <QCheckBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QSpinBox>
#include <QUuid>

#include <algorithm>

static const QUuid &CustomServerUUID()
{
	static const QUuid uuid = QUuid::fromString(QT_UTF8("{241da255-70f2-4bbb-bef7-509695bf8e65}"));
	return uuid;
}

static int WHIPHevcLinkedBitrate(int h264Bitrate);

// The WHIP "Server" field the user fills in already spells out the stream
// name as a path segment (e.g. "http://host:8889/live/table-view/whip" ->
// stream "table-view", the segment right before the trailing "/whip") - so
// PPCenter's stream name is derived from it instead of asking the user to
// type the same thing twice into a separate field. Falls back to the last
// segment if there's only one (covers a server URL with no leading
// namespace, e.g. ".../table-view"); returns empty if the path has nothing
// usable (e.g. just "/whip" with nothing in front of it), which surfaces as
// ppcenter_resolve_publish()'s existing "stream name is required" error
// rather than silently sending a wrong value.
static QString ParseWHIPStreamNameFromServerUrl(const QString &server)
{
	QStringList segments = QUrl(server.trimmed()).path().split('/', Qt::SkipEmptyParts);
	if (segments.isEmpty())
		return QString();
	if (segments.size() == 1)
		return segments.last().compare("whip", Qt::CaseInsensitive) == 0 ? QString() : segments.last();
	return segments.at(segments.size() - 2);
}

struct QCef;
struct QCefCookieManager;

extern QCef *cef;
extern QCefCookieManager *panel_cookies;
extern bool cef_js_avail;

enum class ListOpt : int {
	ShowAll = 1,
	SRT,
	Custom,
	WHIP,
	ERTMP,
	ERTSP,
};

enum class Section : int {
	Connect,
	StreamKey,
};

bool OBSBasicSettings::IsCustomService() const
{
	return ui->service->currentData().toInt() == (int)ListOpt::Custom;
}

inline bool OBSBasicSettings::IsWHIP() const
{
	return ui->service->currentData().toInt() == (int)ListOpt::WHIP;
}

inline bool OBSBasicSettings::IsSRT() const
{
	return ui->service->currentData().toInt() == (int)ListOpt::SRT;
}

// ERTMP is Enhanced RTMP multitrack - OBS Enhanced Broadcasting's one-RTMP-
// connection ABR ladder (see docs/design/
// rtmp-ertmp-multitrack-simulcast-design.zh-CN.md). Like SRT, it's really
// just "自定义/Custom" with a particular URL convention and default
// template; the three are otherwise identical rtmp_custom services (see
// IsRTMPCustomFamily). Unlike SRT, its Server URL scheme (rtmp://) is
// indistinguishable from a plain Custom rtmp:// URL, so - unlike SRT's
// srt://-prefix sniff in LoadStream1Settings - round-tripping which one was
// selected needs its own persisted "is_ertmp" marker in the service
// settings (see SaveStream1Settings/LoadStream1Settings).
inline bool OBSBasicSettings::IsERTMP() const
{
	return ui->service->currentData().toInt() == (int)ListOpt::ERTMP;
}

// ERTSP (Enhanced RTSP) is the fourth "rtmp_custom" family member: an
// rtsp:// publish, told apart from Custom the same way SRT is - by its
// rtsp:// Server URL prefix, no marker needed (see LoadStream1Settings).
// Unlike SRT/ERTMP it never carries a Simulcast/multitrack ladder (see
// IsWHIPSimulcast below and AllowsMultiTrack, which only matches "srt"/
// "rist") and has no P2P/degrade companion - a single plain connection,
// mirroring a non-multitrack Custom publish.
inline bool OBSBasicSettings::IsERTSP() const
{
	return ui->service->currentData().toInt() == (int)ListOpt::ERTSP;
}

// IsRTMPCustomFamily groups the four ListOpt entries that are all, under
// the hood, the same "rtmp_custom" service/output (see SaveStream1Settings'
// service_id selection) - differing only in default URL template and
// Simulcast-ladder presentation, never in what gets created. Used
// throughout this file wherever Custom-or-SRT was previously checked, since
// ERTMP/ERTSP always belong in that same bucket.
bool OBSBasicSettings::IsRTMPCustomFamily() const
{
	return IsCustomService() || IsERTMP() || IsSRT() || IsERTSP();
}

// ERTSP never offers a Simulcast ladder (no multitrack, no dual H264/HEVC
// companion - see the ERTSP cross-repo plan's confirmed scope), so it's
// excluded here even though it's otherwise a full IsRTMPCustomFamily
// member; every other family member (WHIP/SRT/Custom/ERTMP) is unaffected.
bool OBSBasicSettings::IsWHIPSimulcast() const
{
	return (IsWHIP() || IsRTMPCustomFamily()) && !IsERTSP();
}

void OBSBasicSettings::UpdateWHIPSimulcastControls()
{
	const bool simulcast = IsWHIPSimulcast();
	ui->whipSimulcastGroupBox->setVisible(simulcast);
	ui->whipSimulcastGroupBox->setEnabled(simulcast);

	// Publishing both HEVC and H264 caps the shared ladder at 3 layers;
	// a single-codec ladder (H264-only or HEVC-only) may use 4.
	const int maxLayers = ui->whipHevcH264Multitrack->isChecked() ? 3 : 4;
	ui->whipSimulcastTotalLayers->setMaximum(maxLayers);
	if (ui->whipSimulcastTotalLayers->value() > maxLayers)
		ui->whipSimulcastTotalLayers->setValue(maxLayers);
}

void OBSBasicSettings::InitStreamPage()
{
	ui->connectAccount2->setVisible(false);
	ui->disconnectAccount->setVisible(false);
	ui->bandwidthTestEnable->setVisible(false);

	ui->twitchAddonDropdown->setVisible(false);
	ui->twitchAddonLabel->setVisible(false);

	ui->connectedAccountLabel->setVisible(false);
	ui->connectedAccountText->setVisible(false);

	int vertSpacing = ui->topStreamLayout->verticalSpacing();

	QMargins m = ui->topStreamLayout->contentsMargins();
	m.setBottom(vertSpacing / 2);
	ui->topStreamLayout->setContentsMargins(m);

	m = ui->loginPageLayout->contentsMargins();
	m.setTop(vertSpacing / 2);
	ui->loginPageLayout->setContentsMargins(m);

	m = ui->streamkeyPageLayout->contentsMargins();
	m.setTop(vertSpacing / 2);
	ui->streamkeyPageLayout->setContentsMargins(m);

	LoadServices(false);

	ui->twitchAddonDropdown->addItem(QTStr("Basic.Settings.Stream.TTVAddon.None"));
	ui->twitchAddonDropdown->addItem(QTStr("Basic.Settings.Stream.TTVAddon.BTTV"));
	ui->twitchAddonDropdown->addItem(QTStr("Basic.Settings.Stream.TTVAddon.FFZ"));
	ui->twitchAddonDropdown->addItem(QTStr("Basic.Settings.Stream.TTVAddon.Both"));

	connect(ui->ignoreRecommended, &QCheckBox::clicked, this, &OBSBasicSettings::DisplayEnforceWarning);
	connect(ui->ignoreRecommended, &QCheckBox::toggled, this, &OBSBasicSettings::UpdateResFPSLimits);

	connect(ui->enableMultitrackVideo, &QCheckBox::toggled, this, &OBSBasicSettings::UpdateMultitrackVideo);
	connect(ui->multitrackVideoMaximumAggregateBitrateAuto, &QCheckBox::toggled, this,
		&OBSBasicSettings::UpdateMultitrackVideo);
	connect(ui->multitrackVideoMaximumVideoTracksAuto, &QCheckBox::toggled, this,
		&OBSBasicSettings::UpdateMultitrackVideo);
	connect(ui->multitrackVideoConfigOverrideEnable, &QCheckBox::toggled, this,
		&OBSBasicSettings::UpdateMultitrackVideo);

	// Rebuild the per-layer resolution/bitrate rows whenever the layer
	// count spinbox changes, so the row count always matches it live
	// (not just after re-opening Settings) - see
	// RebuildWHIPSimulcastLayerRows.
	connect(ui->whipSimulcastTotalLayers, &QSpinBox::valueChanged, this,
		&OBSBasicSettings::RebuildWHIPSimulcastLayerRows);
	connect(ui->whipHevcH264Multitrack, &QCheckBox::toggled, this, [this](bool) {
		UpdateWHIPSimulcastControls();
		UpdateWHIPHevcBitrateControls();
		RefreshWHIPHevcBitrateDefaults();
	});
	connect(ui->whipHevcBitrateAuto, &QCheckBox::toggled, this, [this](bool checked) {
		UpdateWHIPHevcBitrateControls();
		if (checked)
			ui->whipHevcBitrate->setValue(WHIPHevcLinkedBitrate(WHIPMainStreamBitrate()));
	});
}

void OBSBasicSettings::LoadStream1Settings()
{
	bool ignoreRecommended = config_get_bool(main->Config(), "Stream1", "IgnoreRecommended");
	int whipSimulcastTotalLayers = config_get_int(main->Config(), "Stream1", "WHIPSimulcastTotalLayers");
	bool whipHevcH264Multitrack = config_get_bool(main->Config(), "Stream1", "WHIPHevcH264Multitrack");

	obs_service_t *service_obj = main->GetService();
	const char *type = obs_service_get_type(service_obj);
	bool is_rtmp_custom = (strcmp(type, "rtmp_custom") == 0);
	bool is_rtmp_common = (strcmp(type, "rtmp_common") == 0);
	bool is_whip = (strcmp(type, "whip_custom") == 0);

	loading = true;

	OBSDataAutoRelease settings = obs_service_get_settings(service_obj);

	const char *service = obs_data_get_string(settings, "service");
	const char *server = obs_data_get_string(settings, "server");
	const char *key = obs_data_get_string(settings, "key");
	bool use_custom_server = obs_data_get_bool(settings, "using_custom_server");
	protocol = QT_UTF8(obs_service_get_protocol(service_obj));
	const char *bearer_token = obs_data_get_string(settings, "bearer_token");

	if (is_rtmp_custom || is_whip)
		ui->customServer->setText(server);

	// Seed every service type's remembered endpoint/key from its own
	// persisted config first (see SaveStream1Settings). obs_service_t
	// only ever holds the one currently-*active* service, so without
	// this, whichever service isn't active right now would have nothing
	// to restore - this is what lets switching the Service dropdown
	// bring back each one's last-used values even across closing and
	// reopening Settings, or actually applying a different service in
	// between, not just while flipping the dropdown within one already-
	// open dialog (that part alone was last time's incomplete fix).
	customServiceEndpoint = QT_UTF8(config_get_string(main->Config(), "Stream1", "CustomServerEndpoint"));
	customServiceKey = QT_UTF8(config_get_string(main->Config(), "Stream1", "CustomServerKey"));
	customServiceUseAuth = config_get_bool(main->Config(), "Stream1", "CustomUseAuth");
	customServiceUsername = QT_UTF8(config_get_string(main->Config(), "Stream1", "CustomUsername"));
	customServicePassword = QT_UTF8(config_get_string(main->Config(), "Stream1", "CustomPassword"));
	srtServiceEndpoint = QT_UTF8(config_get_string(main->Config(), "Stream1", "SRTServerEndpoint"));
	srtServiceKey = QT_UTF8(config_get_string(main->Config(), "Stream1", "SRTServerKey"));
	ertmpServiceEndpoint = QT_UTF8(config_get_string(main->Config(), "Stream1", "ERTMPServerEndpoint"));
	ertmpServiceKey = QT_UTF8(config_get_string(main->Config(), "Stream1", "ERTMPServerKey"));
	ertspServiceEndpoint = QT_UTF8(config_get_string(main->Config(), "Stream1", "ERTSPServerEndpoint"));
	ertspServiceKey = QT_UTF8(config_get_string(main->Config(), "Stream1", "ERTSPServerKey"));
	whipServiceEndpoint = QT_UTF8(config_get_string(main->Config(), "Stream1", "WHIPServerEndpoint"));
	whipServiceKey = QT_UTF8(config_get_string(main->Config(), "Stream1", "WHIPBearerToken"));

	if (is_rtmp_custom) {
		// The actually-active service is the authoritative source for
		// its own values, overriding the persisted shadow copy above
		// in case they've ever drifted apart. SRT, ERTMP and Custom
		// each have their own slot (see SwapStreamDestinationField).
		bool is_ertmp_active = obs_data_get_bool(settings, "is_ertmp");
		bool is_srt_active = server && strncmp(server, "srt://", 6) == 0;
		bool is_ertsp_active = server && strncmp(server, "rtsp://", 7) == 0;
		if (is_ertmp_active) {
			ertmpServiceEndpoint = QT_UTF8(server);
			ertmpServiceKey = QT_UTF8(key);
			lastStreamDestinationField = StreamDestinationField::ERTMP;
		} else if (is_srt_active) {
			srtServiceEndpoint = QT_UTF8(server);
			srtServiceKey = QT_UTF8(key);
			lastStreamDestinationField = StreamDestinationField::SRT;
		} else if (is_ertsp_active) {
			ertspServiceEndpoint = QT_UTF8(server);
			ertspServiceKey = QT_UTF8(key);
			lastStreamDestinationField = StreamDestinationField::ERTSP;
		} else {
			customServiceEndpoint = QT_UTF8(server);
			customServiceKey = QT_UTF8(key);
			lastStreamDestinationField = StreamDestinationField::Custom;
		}
	} else if (is_whip) {
		whipServiceEndpoint = QT_UTF8(server);
		whipServiceKey = QT_UTF8(bearer_token);
		lastStreamDestinationField = StreamDestinationField::WHIP;
	} else {
		lastStreamDestinationField = StreamDestinationField::Common;
	}

	if (is_rtmp_custom) {
		// SRT, ERTMP, ERTSP and Custom all use rtmp_custom as the service
		// type. SRT and ERTSP are told apart by their srt:// / rtsp://
		// server URL prefix; ERTMP's server URL (rtmp://) looks exactly
		// like a plain Custom one, so it instead carries its own
		// "is_ertmp" marker (see SaveStream1Settings) - checked first
		// since a URL-prefix sniff can't distinguish it.
		{
			int idx = ui->service->findData(
				obs_data_get_bool(settings, "is_ertmp")
					? (int)ListOpt::ERTMP
					: (server && strncmp(server, "srt://", 6) == 0)
						  ? (int)ListOpt::SRT
						  : (server && strncmp(server, "rtsp://", 7) == 0)
							    ? (int)ListOpt::ERTSP
							    : (int)ListOpt::Custom);
			ui->service->setCurrentIndex(idx >= 0 ? idx : 0);
		}
		lastServiceIdx = ui->service->currentIndex();
		lastCustomServer = ui->customServer->text();

		bool use_auth = obs_data_get_bool(settings, "use_auth");
		const char *username = obs_data_get_string(settings, "username");
		const char *password = obs_data_get_string(settings, "password");
		ui->authUsername->setText(QT_UTF8(username));
		ui->authPw->setText(QT_UTF8(password));
		ui->useAuth->setChecked(use_auth);
	} else {
		int idx = ui->service->findText(service);
		if (idx == -1) {
			// ppobs only ships SRT / WHIP / ERTMP; a saved rtmp_common
			// service (Twitch, YouTube, ...) is no longer offered, so
			// fall back to the first entry (SRT) instead of re-adding
			// the removed platform.
			idx = 0;
		}
		ui->service->setCurrentIndex(idx);
		lastServiceIdx = idx;

		bool bw_test = obs_data_get_bool(settings, "bwtest");
		ui->bandwidthTestEnable->setChecked(bw_test);

		idx = config_get_int(main->Config(), "Twitch", "AddonChoice");
		ui->twitchAddonDropdown->setCurrentIndex(idx);
	}

	ui->enableMultitrackVideo->setChecked(config_get_bool(main->Config(), "Stream1", "EnableMultitrackVideo"));

	ui->multitrackVideoMaximumAggregateBitrateAuto->setChecked(
		config_get_bool(main->Config(), "Stream1", "MultitrackVideoMaximumAggregateBitrateAuto"));
	if (config_has_user_value(main->Config(), "Stream1", "MultitrackVideoMaximumAggregateBitrate")) {
		ui->multitrackVideoMaximumAggregateBitrate->setValue(
			config_get_int(main->Config(), "Stream1", "MultitrackVideoMaximumAggregateBitrate"));
	}

	ui->multitrackVideoMaximumVideoTracksAuto->setChecked(
		config_get_bool(main->Config(), "Stream1", "MultitrackVideoMaximumVideoTracksAuto"));
	if (config_has_user_value(main->Config(), "Stream1", "MultitrackVideoMaximumVideoTracks"))
		ui->multitrackVideoMaximumVideoTracks->setValue(
			config_get_int(main->Config(), "Stream1", "MultitrackVideoMaximumVideoTracks"));

	ui->multitrackVideoStreamDumpEnable->setChecked(
		config_get_bool(main->Config(), "Stream1", "MultitrackVideoStreamDumpEnabled"));

	ui->multitrackVideoConfigOverrideEnable->setChecked(
		config_get_bool(main->Config(), "Stream1", "MultitrackVideoConfigOverrideEnabled"));
	if (config_has_user_value(main->Config(), "Stream1", "MultitrackVideoConfigOverride"))
		ui->multitrackVideoConfigOverride->setPlainText(
			DeserializeConfigText(
				config_get_string(main->Config(), "Stream1", "MultitrackVideoConfigOverride"))
				.c_str());

	ui->multitrackVideoAdditionalCanvas->clear();
	ui->multitrackVideoAdditionalCanvas->addItem(QTStr("None"));
	for (const auto &canvas : main->GetCanvases()) {
		if (obs_canvas_get_flags(canvas) & EPHEMERAL)
			continue;

		ui->multitrackVideoAdditionalCanvas->addItem(obs_canvas_get_name(canvas), obs_canvas_get_uuid(canvas));
	}

	if (config_has_user_value(main->Config(), "Stream1", "MultitrackExtraCanvas")) {
		/* Currently we only support one canvas, so the value will just be one UUID. */
		const std::string_view uuid = config_get_string(main->Config(), "Stream1", "MultitrackExtraCanvas");
		if (!uuid.empty()) {
			int idx = ui->multitrackVideoAdditionalCanvas->findData(uuid.data());
			ui->multitrackVideoAdditionalCanvas->setCurrentIndex(idx);
		}
	}

	UpdateServerList();

	if (is_rtmp_common) {
		int idx = -1;
		if (use_custom_server) {
			idx = ui->server->findData(CustomServerUUID());
		} else {
			idx = ui->server->findData(QString::fromUtf8(server));
		}

		if (idx == -1) {
			if (server && *server)
				ui->server->insertItem(0, server, server);
			idx = 0;
		}
		ui->server->setCurrentIndex(idx);
	}

	if (use_custom_server)
		ui->serviceCustomServer->setText(server);

	if (is_whip) {
		ui->key->setText(bearer_token);
	} else {
		ui->key->setText(key);
	}

	if (is_whip || is_rtmp_custom) {
		ui->ppcenterGroupBox->show();

		ui->ppcenterUrl->setText(QT_UTF8(obs_data_get_string(settings, "ppcenter_url")));
		ui->ppcenterAppId->setText(QT_UTF8(obs_data_get_string(settings, "ppcenter_appid")));
		ui->ppcenterSecret->setText(QT_UTF8(obs_data_get_string(settings, "ppcenter_secret")));

		// Empty by default rather than a required choice - "auto" (let
		// the ppcenter server pick a region) is filled in explicitly so
		// the PPCenter field-completeness check (see
		// UIValidation::PPCenterFieldsConfirmation) doesn't block
		// streaming just because the user never touched this field.
		QString region = QT_UTF8(obs_data_get_string(settings, "ppcenter_region"));
		if (region.trimmed().isEmpty())
			region = QStringLiteral("auto");
		ui->ppcenterRegion->setText(region);
	} else {
		ui->ppcenterGroupBox->hide();
	}
	UpdateWHIPSimulcastControls();

	ServiceChanged(true);

	UpdateKeyLink();
	UpdateMoreInfoLink();
	UpdateVodTrackSetting();
	UpdateServiceRecommendations();
	UpdateMultitrackVideo();

	bool streamActive = obs_frontend_streaming_active();
	ui->streamPage->setEnabled(!streamActive);

	ui->ignoreRecommended->setChecked(ignoreRecommended);
	ui->globalEnhanceEnable->setChecked(config_get_bool(main->Config(), "Stream1", "GlobalEnhance"));
	ui->whipSimulcastTotalLayers->setValue(whipSimulcastTotalLayers);
	ui->whipHevcH264Multitrack->setChecked(whipHevcH264Multitrack);
	UpdateWHIPSimulcastControls();
	RebuildWHIPSimulcastLayerRows();
	LoadWHIPHevcBitrateControls();

	loading = false;

	QMetaObject::invokeMethod(this, "UpdateResFPSLimits", Qt::QueuedConnection);
}

#define SRT_PROTOCOL "srt"
#define RIST_PROTOCOL "rist"

bool OBSBasicSettings::AllowsMultiTrack(const char *protocol)
{
	return astrcmpi_n(protocol, SRT_PROTOCOL, strlen(SRT_PROTOCOL)) == 0 ||
	       astrcmpi_n(protocol, RIST_PROTOCOL, strlen(RIST_PROTOCOL)) == 0;
}

void OBSBasicSettings::SwapMultiTrack(const char *protocol)
{
	if (protocol) {
		if (AllowsMultiTrack(protocol)) {
			ui->advStreamTrackWidget->setCurrentWidget(ui->streamMultiTracks);
		} else {
			ui->advStreamTrackWidget->setCurrentWidget(ui->streamSingleTracks);
		}
	}
}

void OBSBasicSettings::SaveStream1Settings()
{
	bool customServer = IsRTMPCustomFamily();
	bool whip = IsWHIP();

	// An empty SRT/ERTMP Server URL is filled with the PPCenter template that
	// asks for the Origin address at stream start
	// (utility/PPCDNPublishEndpoint.hpp) rather than saved as an unusable
	// empty/loose URL.
	QString customEndpoint = ui->customServer->text().trimmed();
	if (IsSRT() && customEndpoint.isEmpty()) {
		customEndpoint = PPCDN_SRT_DEFAULT_PUBLISH_URL;
		ui->customServer->setText(customEndpoint);
	} else if (IsERTMP() && customEndpoint.isEmpty()) {
		customEndpoint = PPCDN_ERTMP_DEFAULT_PUBLISH_URL;
		ui->customServer->setText(customEndpoint);
	} else if (IsERTSP() && customEndpoint.isEmpty()) {
		customEndpoint = PPCDN_ERTSP_DEFAULT_PUBLISH_URL;
		ui->customServer->setText(customEndpoint);
	}

	// Persist this service type's own endpoint/key (and Custom's auth
	// fields) independently of which service ends up active below - see
	// LoadStream1Settings. obs_service_t/SetService further down replaces
	// the *one* active service wholesale, so without this, applying WHIP
	// after having applied Custom (or vice versa) would silently lose
	// whichever one just stopped being active instead of merely switching
	// away from it.
	if (IsSRT()) {
		config_set_string(main->Config(), "Stream1", "SRTServerEndpoint", QT_TO_UTF8(customEndpoint));
		config_set_string(main->Config(), "Stream1", "SRTServerKey", QT_TO_UTF8(ui->key->text()));
	} else if (IsERTMP()) {
		config_set_string(main->Config(), "Stream1", "ERTMPServerEndpoint", QT_TO_UTF8(customEndpoint));
		config_set_string(main->Config(), "Stream1", "ERTMPServerKey", QT_TO_UTF8(ui->key->text()));
	} else if (IsERTSP()) {
		config_set_string(main->Config(), "Stream1", "ERTSPServerEndpoint", QT_TO_UTF8(customEndpoint));
		config_set_string(main->Config(), "Stream1", "ERTSPServerKey", QT_TO_UTF8(ui->key->text()));
	} else if (IsCustomService()) {
		config_set_string(main->Config(), "Stream1", "CustomServerEndpoint", QT_TO_UTF8(customEndpoint));
		config_set_string(main->Config(), "Stream1", "CustomServerKey", QT_TO_UTF8(ui->key->text()));
		config_set_bool(main->Config(), "Stream1", "CustomUseAuth", ui->useAuth->isChecked());
		config_set_string(main->Config(), "Stream1", "CustomUsername", QT_TO_UTF8(ui->authUsername->text()));
		config_set_string(main->Config(), "Stream1", "CustomPassword", QT_TO_UTF8(ui->authPw->text()));
	} else if (whip) {
		config_set_string(main->Config(), "Stream1", "WHIPServerEndpoint",
				   QT_TO_UTF8(ui->customServer->text().trimmed()));
		config_set_string(main->Config(), "Stream1", "WHIPBearerToken", QT_TO_UTF8(ui->key->text()));
	}

	const char *service_id = "rtmp_common";

	if (customServer) {
		service_id = "rtmp_custom";
	} else if (whip) {
		service_id = "whip_custom";
	}

	obs_service_t *oldService = main->GetService();
	OBSDataAutoRelease hotkeyData = obs_hotkeys_save_service(oldService);

	OBSDataAutoRelease settings = obs_data_create();

	if (!customServer && !whip) {
		obs_data_set_string(settings, "service", QT_TO_UTF8(ui->service->currentText()));
		obs_data_set_string(settings, "protocol", QT_TO_UTF8(protocol));
		if (ui->server->currentData() == CustomServerUUID()) {
			obs_data_set_bool(settings, "using_custom_server", true);

			obs_data_set_string(settings, "server", QT_TO_UTF8(ui->serviceCustomServer->text()));
		} else {
			obs_data_set_string(settings, "server", QT_TO_UTF8(ui->server->currentData().toString()));
		}
	} else {
		obs_data_set_string(settings, "server", QT_TO_UTF8(customEndpoint));
		bool use_auth = IsCustomService() && ui->useAuth->isChecked();
		obs_data_set_bool(settings, "use_auth", use_auth);
		if (use_auth) {
			obs_data_set_string(settings, "username", QT_TO_UTF8(ui->authUsername->text()));
			obs_data_set_string(settings, "password", QT_TO_UTF8(ui->authPw->text()));
		}
		// ERTMP's Server URL scheme (rtmp://) is indistinguishable from a
		// plain Custom rtmp:// URL - unlike SRT, which LoadStream1Settings
		// tells apart by its srt:// prefix - so this marker is the only way
		// to round-trip which one was selected. See IsERTMP's comment.
		if (IsERTMP())
			obs_data_set_bool(settings, "is_ertmp", true);
	}

	if (!!auth && strcmp(auth->service(), "Twitch") == 0) {
		bool choiceExists = config_has_user_value(main->Config(), "Twitch", "AddonChoice");
		int currentChoice = config_get_int(main->Config(), "Twitch", "AddonChoice");
		int newChoice = ui->twitchAddonDropdown->currentIndex();

		config_set_int(main->Config(), "Twitch", "AddonChoice", newChoice);

		if (choiceExists && currentChoice != newChoice)
			forceAuthReload = true;

		obs_data_set_bool(settings, "bwtest", ui->bandwidthTestEnable->isChecked());
	} else {
		obs_data_set_bool(settings, "bwtest", false);
	}

	if (whip) {
		obs_data_set_string(settings, "service", "WHIP");
		obs_data_set_string(settings, "bearer_token", QT_TO_UTF8(ui->key->text()));

		// Quality scoring is mandatory for every transport. Keep the legacy
		// service field true so older plugin code cannot disable it.
		obs_data_set_bool(settings, "quality_score", true);
	} else {
		obs_data_set_string(settings, "key", QT_TO_UTF8(ui->key->text()));
	}

	// PPCenter fields are saved for both WHIP and Custom+SRT services.
	if (whip || customServer) {
		obs_data_set_bool(settings, "ppcenter_enabled", true);
		obs_data_set_string(settings, "ppcenter_url", QT_TO_UTF8(ui->ppcenterUrl->text().trimmed()));
		obs_data_set_string(settings, "ppcenter_appid", QT_TO_UTF8(ui->ppcenterAppId->text().trimmed()));
		obs_data_set_string(settings, "ppcenter_secret", QT_TO_UTF8(ui->ppcenterSecret->text()));
		obs_data_set_string(settings, "ppcenter_stream",
				    QT_TO_UTF8(ParseWHIPStreamNameFromServerUrl(customEndpoint)));
		obs_data_set_string(settings, "ppcenter_region", QT_TO_UTF8(ui->ppcenterRegion->text().trimmed()));
	}

	OBSServiceAutoRelease newService = obs_service_create(service_id, "default_service", settings, hotkeyData);

	if (!newService)
		return;

	main->SetService(newService);
	main->SaveService();
	main->auth = auth;
	if (!!main->auth) {
		main->auth->LoadUI();
		main->SetBroadcastFlowEnabled(main->auth->broadcastFlow());
	} else {
		main->SetBroadcastFlowEnabled(false);
	}

	SaveCheckBox(ui->ignoreRecommended, "Stream1", "IgnoreRecommended");
	SaveCheckBox(ui->globalEnhanceEnable, "Stream1", "GlobalEnhance");
	main->ApplyGlobalEnhanceSetting();

	auto oldWHIPSimulcastTotalLayers = config_get_int(main->Config(), "Stream1", "WHIPSimulcastTotalLayers");
	SaveSpinBox(ui->whipSimulcastTotalLayers, "Stream1", "WHIPSimulcastTotalLayers");

	// See docs/design/whip-hevc-h264-multitrack-simulcast-design.zh-CN.md
	// §4.1 - read by WHIPOutput::Init() (via the output's own settings,
	// not the service's, mirroring whip_disconnect_grace_sec) to decide
	// whether to publish a second HEVC WHIP session alongside H264.
	auto oldWHIPHevcH264Multitrack = config_get_bool(main->Config(), "Stream1", "WHIPHevcH264Multitrack");
	SaveCheckBox(ui->whipHevcH264Multitrack, "Stream1", "WHIPHevcH264Multitrack");

	// Main HEVC bitrate: auto means "50% of the H264 main", so only a
	// manual value is persisted and only a manual/auto toggle counts as
	// a user change (the auto value itself follows the H264 bitrate).
	const bool hevcMainAuto = ui->whipHevcBitrateAuto->isChecked();
	const bool oldHevcMainAuto =
		!config_has_user_value(main->Config(), "Stream1", "WHIPHevcBitrateAuto") ||
		config_get_bool(main->Config(), "Stream1", "WHIPHevcBitrateAuto");
	const int oldHevcMainBitrate = (int)config_get_int(main->Config(), "Stream1", "WHIPHevcBitrateKbps");
	const bool hevcMainBitrateChanged =
		oldHevcMainAuto != hevcMainAuto ||
		(!hevcMainAuto && oldHevcMainBitrate != ui->whipHevcBitrate->value());

	config_set_bool(main->Config(), "Stream1", "WHIPHevcBitrateAuto", hevcMainAuto);
	if (hevcMainAuto) {
		config_remove_value(main->Config(), "Stream1", "WHIPHevcBitrateKbps");
	} else {
		config_set_int(main->Config(), "Stream1", "WHIPHevcBitrateKbps",
			       ui->whipHevcBitrate->value());
	}

	// Per-layer resolution/bitrate (see RebuildWHIPSimulcastLayerRows and
	// WHIPSimulcastEncoders.hpp, which reads these same keys back at
	// stream start). Config section/key naming mirrors WHIPSimulcastTotalLayers
	// above: "WHIPSimulcastLayer<N>Width/Height/BitrateKbps", N starting
	// at 1 (layer 0 is always the main Stream encoder's own output, see
	// WHIPSimulcastEncoders.hpp).
	//
	// Width/height are only meaningful (and only saved as the user's
	// explicit choice) when FollowMain is unchecked for that row -
	// otherwise they're just the disabled, greyed-out live-computed
	// values shown in the UI, not something the user asked to lock in.
	bool whipLayerSettingsChanged = false;
	for (size_t i = 0; i < whipSimulcastLayerRows.size(); i++) {
		const auto &row = whipSimulcastLayerRows[i];
		std::string prefix = "WHIPSimulcastLayer" + std::to_string(i + 1);

		bool followMain = row.followMain->isChecked();
		const bool smallSpec = ppobs_push_limits::IsSmallSpec(row.width->value(), row.height->value());
		auto oldFollowMain = config_get_bool(main->Config(), "Stream1", (prefix + "FollowMain").c_str());
		auto oldWidth = config_get_int(main->Config(), "Stream1", (prefix + "Width").c_str());
		auto oldHeight = config_get_int(main->Config(), "Stream1", (prefix + "Height").c_str());
		auto oldBitrate = config_get_int(main->Config(), "Stream1", (prefix + "BitrateKbps").c_str());
		const bool hevcAuto = row.hevcAuto->isChecked();
		const bool oldHevcAuto =
			!config_has_user_value(main->Config(), "Stream1",
					       (prefix + "HevcBitrateAuto").c_str()) ||
			config_get_bool(main->Config(), "Stream1", (prefix + "HevcBitrateAuto").c_str());
		const int oldHevcBitrate =
			(int)config_get_int(main->Config(), "Stream1", (prefix + "HevcBitrateKbps").c_str());

		if (oldFollowMain != followMain ||
		    (!followMain && (oldWidth != row.width->value() || oldHeight != row.height->value() ||
				     oldBitrate != row.bitrate->value())) ||
		    oldHevcAuto != hevcAuto ||
		    (!hevcAuto && oldHevcBitrate != row.hevcBitrate->value()))
			whipLayerSettingsChanged = true;

		config_set_bool(main->Config(), "Stream1", (prefix + "FollowMain").c_str(), followMain);

		// Width/Height/BitrateKbps must only ever be written while
		// they're the user's own explicit choice (FollowMain
		// unchecked) - saving them unconditionally here, even while
		// following, would leave a "user value" behind that
		// GetWHIPSimulcastLayerConfig()/RebuildWHIPSimulcastLayerRows()
		// would then read back as a locked-in override on the *next*
		// load, freezing this row at whatever the main output's
		// resolution/bitrate happened to be at this Apply instead of
		// live-tracking it as FollowMain promises.
		if (followMain) {
			config_remove_value(main->Config(), "Stream1", (prefix + "Width").c_str());
			config_remove_value(main->Config(), "Stream1", (prefix + "Height").c_str());
			config_remove_value(main->Config(), "Stream1", (prefix + "BitrateKbps").c_str());
		} else {
			config_set_int(main->Config(), "Stream1", (prefix + "Width").c_str(), row.width->value());
			config_set_int(main->Config(), "Stream1", (prefix + "Height").c_str(), row.height->value());
			config_set_int(main->Config(), "Stream1", (prefix + "BitrateKbps").c_str(),
					smallSpec ? (int)ppobs_push_limits::kSmallSpecBitrateKbps
						  : row.bitrate->value());
		}

		// Same auto/manual split for the HEVC bitrate: an auto value is
		// recomputed from this row's H264 bitrate at runtime, so only
		// manual values are written. Small-spec tiers are pinned to 186
		// kbps for HEVC too.
		if (smallSpec) {
			config_set_bool(main->Config(), "Stream1", (prefix + "HevcBitrateAuto").c_str(), false);
			config_set_int(main->Config(), "Stream1", (prefix + "HevcBitrateKbps").c_str(),
				       (int)ppobs_push_limits::kSmallSpecBitrateKbps);
		} else {
			config_set_bool(main->Config(), "Stream1", (prefix + "HevcBitrateAuto").c_str(),
					hevcAuto);
			if (hevcAuto) {
				config_remove_value(main->Config(), "Stream1",
						    (prefix + "HevcBitrateKbps").c_str());
			} else {
				config_set_int(main->Config(), "Stream1",
					       (prefix + "HevcBitrateKbps").c_str(),
					       row.hevcBitrate->value());
			}
		}
	}

	auto oldMultitrackVideoSetting = config_get_bool(main->Config(), "Stream1", "EnableMultitrackVideo");

	if (!IsRTMPCustomFamily()) {
		OBSDataAutoRelease settings = obs_data_create();
		obs_data_set_string(settings, "service", QT_TO_UTF8(ui->service->currentText()));
		OBSServiceAutoRelease temp_service =
			obs_service_create_private("rtmp_common", "auto config query service", settings);
		settings = obs_service_get_settings(temp_service);
		auto available = obs_data_has_user_value(settings, "multitrack_video_configuration_url");

		if (available) {
			SaveCheckBox(ui->enableMultitrackVideo, "Stream1", "EnableMultitrackVideo");
		} else {
			config_remove_value(main->Config(), "Stream1", "EnableMultitrackVideo");
		}
	} else {
		SaveCheckBox(ui->enableMultitrackVideo, "Stream1", "EnableMultitrackVideo");
	}
	SaveCheckBox(ui->multitrackVideoMaximumAggregateBitrateAuto, "Stream1",
		     "MultitrackVideoMaximumAggregateBitrateAuto");
	SaveSpinBox(ui->multitrackVideoMaximumAggregateBitrate, "Stream1", "MultitrackVideoMaximumAggregateBitrate");
	SaveCheckBox(ui->multitrackVideoMaximumVideoTracksAuto, "Stream1", "MultitrackVideoMaximumVideoTracksAuto");
	SaveSpinBox(ui->multitrackVideoMaximumVideoTracks, "Stream1", "MultitrackVideoMaximumVideoTracks");
	SaveCheckBox(ui->multitrackVideoStreamDumpEnable, "Stream1", "MultitrackVideoStreamDumpEnabled");
	SaveCheckBox(ui->multitrackVideoConfigOverrideEnable, "Stream1", "MultitrackVideoConfigOverrideEnabled");
	SaveText(ui->multitrackVideoConfigOverride, "Stream1", "MultitrackVideoConfigOverride");
	SaveComboData(ui->multitrackVideoAdditionalCanvas, "Stream1", "MultitrackExtraCanvas");

	if (oldMultitrackVideoSetting != ui->enableMultitrackVideo->isChecked() ||
	    oldWHIPSimulcastTotalLayers != ui->whipSimulcastTotalLayers->value() || whipLayerSettingsChanged ||
	    oldWHIPHevcH264Multitrack != ui->whipHevcH264Multitrack->isChecked() ||
	    hevcMainBitrateChanged)
		main->ResetOutputs();

	SwapMultiTrack(QT_TO_UTF8(protocol));
}

static int WHIPHevcLinkedBitrate(int h264Bitrate)
{
	return h264Bitrate > 0 ? std::max(1, h264Bitrate / 2) : 1;
}

// The main H264 bitrate the Simulcast/HEVC bitrate defaults are derived
// from. Simple output stores it in its own spinbox; Advanced output keeps
// it in the active stream encoder's properties.
int OBSBasicSettings::WHIPMainStreamBitrate() const
{
	bool simpleOutputMode = (ui->outputMode->currentIndex() == 0);
	int mainBitrate = simpleOutputMode
				  ? ui->simpleOutputVBitrate->value()
				  : (streamEncoderProps
					     ? (int)obs_data_get_int(streamEncoderProps->GetSettings(), "bitrate")
					     : 0);
	return mainBitrate > 0 ? mainBitrate : 2500;
}

// RebuildWHIPSimulcastLayerRows tears down and recreates one settings row
// per WHIP Simulcast layer beyond the first (layer 0 is always the main
// Stream encoder's own, unscaled output - see WHIPSimulcastEncoders.hpp),
// so the row count always matches ui->whipSimulcastTotalLayers's current
// value. Called on load and whenever that spinbox changes (see
// InitStreamPage's connect()).
//
// Existing values are preserved across a rebuild triggered by unrelated
// UI activity (e.g. re-opening Settings) since they're re-read from
// config each time; only the *row count* changes, not what's already
// been typed into rows that still exist afterward - Qt's setValue below
// simply reassigns the same numbers back for rows 1..min(old,new).
void OBSBasicSettings::RebuildWHIPSimulcastLayerRows()
{
	// tear down previous rows unconditionally - simplest way to keep
	// row widgets, their config-key indices (row i -> "...Layer<i+1>..."),
	// and the spinbox count all in sync, rather than trying to patch an
	// existing set of rows in place.
	for (auto &row : whipSimulcastLayerRows)
		delete row.rowWidget; // deletes the child width/height/bitrate spinboxes too
	whipSimulcastLayerRows.clear();

	int totalLayers = ui->whipSimulcastTotalLayers->value();
	if (totalLayers <= 1)
		return;

	// Matches WHIPSimulcastEncoders::Create()'s fallback formula (see
	// WHIPSimulcastEncoders.hpp) - used only to prefill a row the first
	// time it's created (no saved config value yet), so a user who
	// never touches these fields gets the same ladder the encoders
	// themselves would fall back to. 4K/2K outputs use PPCDN's fixed
	// resolution ladder (see GetPPCDNSimulcastLayerSize); other bases keep
	// the older even step-down. Bitrate is proportional to each layer's
	// resulting pixel-area ratio against the main output (see
	// WHIPSimulcastProportionalBitrate()).
	uint32_t outputWidth, outputHeight;
	GetWHIPSimulcastMainResolution(outputWidth, outputHeight);

	// mainBitrate must reflect whichever output mode is actually active -
	// see WHIPMainStreamBitrate().
	int mainBitrate = WHIPMainStreamBitrate();

	for (int layer = 1; layer < totalLayers; layer++) {
		std::string prefix = "WHIPSimulcastLayer" + std::to_string(layer);

		uint32_t defaultWidth, defaultHeight;
		if (!GetPPCDNSimulcastLayerSize(outputWidth, outputHeight, layer, totalLayers, defaultWidth,
						defaultHeight)) {
			defaultWidth = (outputWidth / totalLayers) * (totalLayers - layer);
			defaultWidth -= defaultWidth % 2;
			defaultHeight = (outputHeight / totalLayers) * (totalLayers - layer);
			defaultHeight -= defaultHeight % 2;
		}
		int defaultBitrate = (int)WHIPSimulcastProportionalBitrate(mainBitrate, outputWidth, outputHeight,
									    defaultWidth, defaultHeight);

		// Absence of a saved value (row never touched, or config
		// predates this option) defaults to following the main
		// output's resolution - see WHIPSimulcastLayer::followMain
		// in WHIPSimulcastEncoders.hpp for the matching read-side
		// default.
		bool followMain = !config_has_user_value(main->Config(), "Stream1", (prefix + "FollowMain").c_str()) ||
				  config_get_bool(main->Config(), "Stream1", (prefix + "FollowMain").c_str());

		auto *rowWidget = new QWidget(ui->whipSimulcastLayersContainer);
		auto *rowLayout = new QHBoxLayout(rowWidget);
		rowLayout->setContentsMargins(0, 0, 0, 0);

		auto *label = new QLabel(QTStr("Basic.Settings.Stream.WHIPSimulcastLayer").arg(layer), rowWidget);
		label->setMinimumWidth(170);
		rowLayout->addWidget(label);

		auto *followMainCheck = new QCheckBox(QTStr("Basic.Settings.Stream.WHIPSimulcastLayer.FollowMain"),
						      rowWidget);
		followMainCheck->setChecked(followMain);
		rowLayout->addWidget(followMainCheck);

		// While following, width/height/bitrate always show the live-
		// computed default regardless of what (if anything) is saved -
		// only an explicit, unchecked-FollowMain customization should
		// ever read back a saved value here (SaveStream1Settings()
		// only ever *writes* one in that case too, but this stays
		// defensive against configs saved before that was true).
		auto *width = new QSpinBox(rowWidget);
		width->setRange(2, 7680);
		width->setSingleStep(2);
		width->setSuffix(" px");
		width->setValue(!followMain && config_has_user_value(main->Config(), "Stream1", (prefix + "Width").c_str())
					 ? config_get_int(main->Config(), "Stream1", (prefix + "Width").c_str())
					 : defaultWidth);
		width->setEnabled(!followMain);
		rowLayout->addWidget(width);

		auto *xLabel = new QLabel("x", rowWidget);
		rowLayout->addWidget(xLabel);

		auto *height = new QSpinBox(rowWidget);
		height->setRange(2, 7680);
		height->setSingleStep(2);
		height->setSuffix(" px");
		height->setValue(!followMain &&
					  config_has_user_value(main->Config(), "Stream1", (prefix + "Height").c_str())
				  ? config_get_int(main->Config(), "Stream1", (prefix + "Height").c_str())
				  : defaultHeight);
		height->setEnabled(!followMain);
		rowLayout->addWidget(height);

		auto *bitrate = new QSpinBox(rowWidget);
		bitrate->setRange(1, 1000000);
		bitrate->setSingleStep(50);
		bitrate->setSuffix(" Kbps");
		bitrate->setValue(!followMain && config_has_user_value(main->Config(), "Stream1",
									 (prefix + "BitrateKbps").c_str())
					   ? config_get_int(main->Config(), "Stream1", (prefix + "BitrateKbps").c_str())
					   : defaultBitrate);
		bitrate->setEnabled(!followMain);
		rowLayout->addWidget(bitrate);

		bool hevcAuto = !config_has_user_value(main->Config(), "Stream1",
						      (prefix + "HevcBitrateAuto").c_str()) ||
				config_get_bool(main->Config(), "Stream1", (prefix + "HevcBitrateAuto").c_str());
		auto *hevcAutoCheck = new QCheckBox(QTStr("Basic.Settings.Stream.WHIPSimulcastLayer.HevcAuto"),
						    rowWidget);
		hevcAutoCheck->setChecked(hevcAuto);
		hevcAutoCheck->setEnabled(ui->whipHevcH264Multitrack->isChecked());
		rowLayout->addWidget(hevcAutoCheck);

		auto *hevcBitrate = new QSpinBox(rowWidget);
		hevcBitrate->setRange(1, 1000000);
		hevcBitrate->setSingleStep(50);
		hevcBitrate->setSuffix(" Kbps");
		const bool haveSavedHevcBitrate =
			config_has_user_value(main->Config(), "Stream1", (prefix + "HevcBitrateKbps").c_str());
		hevcBitrate->setValue(!hevcAuto && haveSavedHevcBitrate
					      ? config_get_int(main->Config(), "Stream1",
							       (prefix + "HevcBitrateKbps").c_str())
					      : WHIPHevcLinkedBitrate(bitrate->value()));
		hevcBitrate->setEnabled(hevcAutoCheck->isEnabled() && !hevcAuto);

		// ppobs operator rule: small-spec tiers (long side <= 640, e.g.
		// 640x360 / 360x640) are fixed at 186 kbps for both H264 and HEVC.
		if (ppobs_push_limits::IsSmallSpec(width->value(), height->value())) {
			bitrate->setValue(ppobs_push_limits::kSmallSpecBitrateKbps);
			bitrate->setEnabled(false);
			hevcAutoCheck->setChecked(false);
			hevcAutoCheck->setEnabled(false);
			hevcBitrate->setValue(ppobs_push_limits::kSmallSpecBitrateKbps);
			hevcBitrate->setEnabled(false);
		}
		rowLayout->addWidget(hevcBitrate);

		size_t layerIdx = whipSimulcastLayerRows.size();
		connect(followMainCheck, &QCheckBox::toggled, this,
			[this, layerIdx](bool checked) { WHIPSimulcastLayerFollowMainToggled(layerIdx, checked); });
		connect(hevcAutoCheck, &QCheckBox::toggled, this, [this, layerIdx](bool checked) {
			if (layerIdx >= whipSimulcastLayerRows.size())
				return;
			auto &row = whipSimulcastLayerRows[layerIdx];
			row.hevcBitrate->setEnabled(!checked && ui->whipHevcH264Multitrack->isChecked());
			if (checked)
				row.hevcBitrate->setValue(WHIPHevcLinkedBitrate(row.bitrate->value()));
		});
		connect(bitrate, &QSpinBox::valueChanged, this, [this, layerIdx](int value) {
			if (layerIdx >= whipSimulcastLayerRows.size())
				return;
			auto &row = whipSimulcastLayerRows[layerIdx];
			if (row.hevcAuto->isChecked())
				row.hevcBitrate->setValue(WHIPHevcLinkedBitrate(value));
		});

		// Keep the small-spec 186 kbps lock in sync as the user edits the
		// layer resolution (e.g. turning a 720p row into 360p).
		auto smallSpecClamp = [this, layerIdx]() {
			if (layerIdx >= whipSimulcastLayerRows.size())
				return;
			auto &r = whipSimulcastLayerRows[layerIdx];
			const bool small =
				ppobs_push_limits::IsSmallSpec(r.width->value(), r.height->value());
			if (small) {
				r.bitrate->setValue(ppobs_push_limits::kSmallSpecBitrateKbps);
				r.hevcBitrate->setValue(ppobs_push_limits::kSmallSpecBitrateKbps);
			}
			r.bitrate->setEnabled(!small && !r.followMain->isChecked());
			r.hevcAuto->setEnabled(!small && ui->whipHevcH264Multitrack->isChecked());
			r.hevcBitrate->setEnabled(!small && ui->whipHevcH264Multitrack->isChecked() &&
						  !r.hevcAuto->isChecked());
		};
		connect(width, &QSpinBox::valueChanged, this, [smallSpecClamp](int) { smallSpecClamp(); });
		connect(height, &QSpinBox::valueChanged, this, [smallSpecClamp](int) { smallSpecClamp(); });

		HookWidget(followMainCheck, &QCheckBox::toggled, &OBSBasicSettings::Stream1Changed);
		HookWidget(width, &QSpinBox::valueChanged, &OBSBasicSettings::Stream1Changed);
		HookWidget(height, &QSpinBox::valueChanged, &OBSBasicSettings::Stream1Changed);
		HookWidget(bitrate, &QSpinBox::valueChanged, &OBSBasicSettings::Stream1Changed);
		HookWidget(hevcAutoCheck, &QCheckBox::toggled, &OBSBasicSettings::Stream1Changed);
		HookWidget(hevcBitrate, &QSpinBox::valueChanged, &OBSBasicSettings::Stream1Changed);

		ui->whipSimulcastLayersContainerLayout->addWidget(rowWidget);
		whipSimulcastLayerRows.push_back(
			{rowWidget, followMainCheck, width, height, bitrate, hevcAutoCheck, hevcBitrate});
	}
}

// Recomputes and displays layer layerIdx's live default width/height/bitrate
// against the main output's *current* resolution/bitrate, the same formula
// RebuildWHIPSimulcastLayerRows() prefills a fresh row with. Does *not*
// touch the FollowMain checkbox or any other row - callers decide which
// rows are following and thus eligible to be refreshed this way.
void OBSBasicSettings::RefreshWHIPSimulcastLayerDefault(size_t layerIdx)
{
	if (layerIdx >= whipSimulcastLayerRows.size())
		return;

	const auto &row = whipSimulcastLayerRows[layerIdx];

	int totalLayers = ui->whipSimulcastTotalLayers->value();
	// row i was pushed for "layer" = i+1 in RebuildWHIPSimulcastLayerRows's
	// loop, whose formula's multiplier is (totalLayers - layer).
	int layer = static_cast<int>(layerIdx) + 1;
	int multiplier = totalLayers - layer;
	uint32_t outputWidth, outputHeight;
	GetWHIPSimulcastMainResolution(outputWidth, outputHeight);

	uint32_t defaultWidth, defaultHeight;
	if (!GetPPCDNSimulcastLayerSize(outputWidth, outputHeight, layer, totalLayers, defaultWidth,
					defaultHeight)) {
		defaultWidth = (outputWidth / totalLayers) * multiplier;
		defaultWidth -= defaultWidth % 2;
		defaultHeight = (outputHeight / totalLayers) * multiplier;
		defaultHeight -= defaultHeight % 2;
	}

	// Same mode-aware mainBitrate source as RebuildWHIPSimulcastLayerRows()
	// - see WHIPMainStreamBitrate().
	int mainBitrate = WHIPMainStreamBitrate();

	row.width->setValue(defaultWidth);
	row.height->setValue(defaultHeight);
	row.bitrate->setValue((int)WHIPSimulcastProportionalBitrate(mainBitrate, outputWidth, outputHeight,
								      defaultWidth, defaultHeight));
	if (row.hevcAuto->isChecked())
		row.hevcBitrate->setValue(WHIPHevcLinkedBitrate(row.bitrate->value()));

	if (ppobs_push_limits::IsSmallSpec(row.width->value(), row.height->value())) {
		row.bitrate->setValue(ppobs_push_limits::kSmallSpecBitrateKbps);
		row.hevcBitrate->setValue(ppobs_push_limits::kSmallSpecBitrateKbps);
	}
}

// Refreshes every row still following the main output in place - unlike
// RebuildWHIPSimulcastLayerRows(), this never tears down/recreates the row
// widgets, so it never re-reads FollowMain (or a custom row's width/height/
// bitrate) back from saved config. That distinction matters because those
// checkbox/spinbox states can be *unsaved* UI-only edits at the point this
// runs (e.g. the user just checked Follow Main but hasn't clicked Apply
// yet) - rebuilding from config would silently discard them. Safe to call
// whenever the main output's resolution/bitrate may have changed (entering
// the Stream page, or right after Apply/OK resets video - see call sites).
void OBSBasicSettings::RefreshWHIPSimulcastFollowingLayers()
{
	for (size_t i = 0; i < whipSimulcastLayerRows.size(); i++) {
		if (whipSimulcastLayerRows[i].followMain->isChecked())
			RefreshWHIPSimulcastLayerDefault(i);
	}
}

// Enables/disables a layer row's width/height/bitrate spinboxes when its
// "Follow Main" checkbox is toggled, and - when re-checking it - snaps all
// three back to the live default against the main output's *current*
// resolution/bitrate (rather than leaving stale locked-in values sitting in
// the now-disabled fields), matching what WHIPSimulcastEncoders::Create()
// would compute for this slot. SaveStream1Settings() only persists these
// fields at all while unchecked, so this is also what keeps a
// still-checked row live instead of freezing at whatever it last showed.
void OBSBasicSettings::WHIPSimulcastLayerFollowMainToggled(size_t layerIdx, bool checked)
{
	if (layerIdx >= whipSimulcastLayerRows.size())
		return;

	const auto &row = whipSimulcastLayerRows[layerIdx];
	row.width->setEnabled(!checked);
	row.height->setEnabled(!checked);
	row.bitrate->setEnabled(!checked);

	if (checked)
		RefreshWHIPSimulcastLayerDefault(layerIdx);
}

// Loads the main HEVC bitrate controls once when the Stream page opens.
// Missing auto/value keys mean auto (50% of H264), matching
// WHIPHevcBitrateOverride()'s read-side default.
void OBSBasicSettings::LoadWHIPHevcBitrateControls()
{
	const bool automatic = !config_has_user_value(main->Config(), "Stream1", "WHIPHevcBitrateAuto") ||
			       config_get_bool(main->Config(), "Stream1", "WHIPHevcBitrateAuto");
	ui->whipHevcBitrateAuto->setChecked(automatic);

	const bool haveSaved = config_has_user_value(main->Config(), "Stream1", "WHIPHevcBitrateKbps");
	const int saved = haveSaved ? (int)config_get_int(main->Config(), "Stream1", "WHIPHevcBitrateKbps") : 0;
	ui->whipHevcBitrate->setValue(!automatic && saved > 0 ? saved
							      : WHIPHevcLinkedBitrate(WHIPMainStreamBitrate()));
	UpdateWHIPHevcBitrateControls();
}

// Mirrors the H264 main / per-layer fields into every HEVC field still in
// auto mode. Manual (auto unchecked) HEVC values are deliberately left
// alone so a user override survives later H264 bitrate edits.
void OBSBasicSettings::RefreshWHIPHevcBitrateDefaults()
{
	if (ui->whipHevcBitrateAuto->isChecked())
		ui->whipHevcBitrate->setValue(WHIPHevcLinkedBitrate(WHIPMainStreamBitrate()));

	for (auto &row : whipSimulcastLayerRows) {
		if (ppobs_push_limits::IsSmallSpec(row.width->value(), row.height->value())) {
			row.hevcBitrate->setValue(ppobs_push_limits::kSmallSpecBitrateKbps);
		} else if (row.hevcAuto->isChecked()) {
			row.hevcBitrate->setValue(WHIPHevcLinkedBitrate(row.bitrate->value()));
		}
	}
}

// The HEVC fields only make sense when multitrack is on; within that, the
// bitrate spinbox is editable only after unchecking its auto checkbox.
void OBSBasicSettings::UpdateWHIPHevcBitrateControls()
{
	const bool multitrack = ui->whipHevcH264Multitrack->isChecked();
	ui->whipHevcBitrateAuto->setEnabled(multitrack);
	ui->whipHevcBitrate->setEnabled(multitrack && !ui->whipHevcBitrateAuto->isChecked());

	for (auto &row : whipSimulcastLayerRows) {
		row.hevcAuto->setEnabled(multitrack);
		row.hevcBitrate->setEnabled(multitrack && !row.hevcAuto->isChecked());
	}
}

void OBSBasicSettings::UpdateMoreInfoLink()
{
	if (IsRTMPCustomFamily() || IsWHIP()) {
		ui->moreInfoButton->hide();
		return;
	}

	QString serviceName = ui->service->currentText();
	obs_properties_t *props = obs_get_service_properties("rtmp_common");
	obs_property_t *services = obs_properties_get(props, "service");

	OBSDataAutoRelease settings = obs_data_create();

	obs_data_set_string(settings, "service", QT_TO_UTF8(serviceName));
	obs_property_modified(services, settings);

	const char *more_info_link = obs_data_get_string(settings, "more_info_link");

	if (!more_info_link || (*more_info_link == '\0')) {
		ui->moreInfoButton->hide();
	} else {
		ui->moreInfoButton->setTargetUrl(QUrl(more_info_link));
		ui->moreInfoButton->show();
	}
	obs_properties_destroy(props);
}

void OBSBasicSettings::UpdateKeyLink()
{
	QString serviceName = ui->service->currentText();
	QString customServer = ui->customServer->text().trimmed();
	QString streamKeyLink;

	obs_properties_t *props = obs_get_service_properties("rtmp_common");
	obs_property_t *services = obs_properties_get(props, "service");

	OBSDataAutoRelease settings = obs_data_create();

	obs_data_set_string(settings, "service", QT_TO_UTF8(serviceName));
	obs_property_modified(services, settings);

	streamKeyLink = obs_data_get_string(settings, "stream_key_link");

	if (customServer.contains("fbcdn.net") && IsCustomService()) {
		streamKeyLink = "https://www.facebook.com/live/producer?ref=OBS";
	}

	if (serviceName == "Dacast") {
		ui->streamKeyLabel->setText(QTStr("Basic.AutoConfig.StreamPage.EncoderKey"));
		ui->streamKeyLabel->setToolTip("");
	} else if (IsWHIP()) {
		ui->streamKeyLabel->setText(QTStr("Basic.AutoConfig.StreamPage.BearerToken"));
		ui->streamKeyLabel->setToolTip("");
	} else if (!IsRTMPCustomFamily()) {
		ui->streamKeyLabel->setText(QTStr("Basic.AutoConfig.StreamPage.StreamKey"));
		ui->streamKeyLabel->setToolTip("");
	} else {
		/* add tooltips for stream key, user, password fields */
		QString file = !App()->IsThemeDark() ? ":/res/images/help.svg" : ":/res/images/help_light.svg";
		QString lStr = "<html>%1 <img src='%2' style=' \
				vertical-align: bottom;  \
				' /></html>";

		ui->streamKeyLabel->setText(lStr.arg(QTStr("Basic.AutoConfig.StreamPage.StreamKey"), file));
		ui->streamKeyLabel->setToolTip(QTStr("Basic.AutoConfig.StreamPage.StreamKey.ToolTip"));

		ui->authUsernameLabel->setText(lStr.arg(QTStr("Basic.Settings.Stream.Custom.Username"), file));
		ui->authUsernameLabel->setToolTip(QTStr("Basic.Settings.Stream.Custom.Username.ToolTip"));

		ui->authPwLabel->setText(lStr.arg(QTStr("Basic.Settings.Stream.Custom.Password"), file));
		ui->authPwLabel->setToolTip(QTStr("Basic.Settings.Stream.Custom.Password.ToolTip"));
	}

	if (QString(streamKeyLink).isNull() || QString(streamKeyLink).isEmpty()) {
		ui->getStreamKeyButton->hide();
	} else {
		ui->getStreamKeyButton->setTargetUrl(QUrl(streamKeyLink));
		ui->getStreamKeyButton->show();
	}
	obs_properties_destroy(props);
}

void OBSBasicSettings::LoadServices(bool showAll)
{
	/* ppobs only offers the PPCDN live transports - SRT, WHIP and ERTMP.
	 * Every rtmp_common service (Twitch, YouTube, ...), the generic
	 * "Custom" entry, ERTSP, and the "Show all" expander are intentionally
	 * filtered out. showAll is kept for signature compatibility but no
	 * longer has anything to reveal. */
	(void)showAll;

	ui->service->blockSignals(true);
	ui->service->clear();

	/* Inserted back-to-front so the final order is SRT, WHIP, ERTMP.
	 * ERTMP needs no obs_is_output_protocol_registered gate (it's the base
	 * RTMP output, always built in); WHIP is an optional plugin. */
	ui->service->insertItem(0, QTStr("ERTMP"), QVariant((int)ListOpt::ERTMP));
	if (obs_is_output_protocol_registered("WHIP")) {
		ui->service->insertItem(0, QTStr("WHIP"), QVariant((int)ListOpt::WHIP));
	}
	ui->service->insertItem(0, QTStr("SRT"), QVariant((int)ListOpt::SRT));

	if (!lastService.isEmpty()) {
		int idx = ui->service->findText(lastService);
		if (idx != -1)
			ui->service->setCurrentIndex(idx);
	}

	ui->service->blockSignals(false);
}

static inline bool is_auth_service(const std::string &service)
{
	return Auth::AuthType(service) != Auth::Type::None;
}

static inline bool is_external_oauth(const std::string &service)
{
	return Auth::External(service);
}

static void reset_service_ui_fields(Ui::OBSBasicSettings *ui, std::string &service, bool loading)
{
	bool external_oauth = is_external_oauth(service);
	if (external_oauth) {
		ui->streamKeyWidget->setVisible(false);
		ui->streamKeyLabel->setVisible(false);
		ui->connectAccount2->setVisible(true);
		ui->useStreamKeyAdv->setVisible(true);
		ui->streamStackWidget->setCurrentIndex((int)Section::StreamKey);
	} else if (cef) {
		QString key = ui->key->text();
		bool can_auth = is_auth_service(service);
		int page = can_auth && (!loading || key.isEmpty()) ? (int)Section::Connect : (int)Section::StreamKey;

		ui->streamStackWidget->setCurrentIndex(page);
		ui->streamKeyWidget->setVisible(true);
		ui->streamKeyLabel->setVisible(true);
		ui->connectAccount2->setVisible(can_auth);
		ui->useStreamKeyAdv->setVisible(false);
	} else {
		ui->connectAccount2->setVisible(false);
		ui->useStreamKeyAdv->setVisible(false);
		ui->streamStackWidget->setCurrentIndex((int)Section::StreamKey);
	}

	ui->connectedAccountLabel->setVisible(false);
	ui->connectedAccountText->setVisible(false);
	ui->disconnectAccount->setVisible(false);
}

#ifdef YOUTUBE_ENABLED
static void get_yt_ch_title(Ui::OBSBasicSettings *ui)
{
	const char *name = config_get_string(OBSBasic::Get()->Config(), "YouTube", "ChannelName");
	if (name) {
		ui->connectedAccountText->setText(name);
	} else {
		// if we still not changed the service page
		if (IsYouTubeService(QT_TO_UTF8(ui->service->currentText()))) {
			ui->connectedAccountText->setText(QTStr("Auth.LoadingChannel.Error"));
		}
	}
}
#endif

void OBSBasicSettings::SwapStreamDestinationField()
{
	switch (lastStreamDestinationField) {
	case StreamDestinationField::Custom:
		customServiceEndpoint = ui->customServer->text();
		customServiceKey = ui->key->text();
		customServiceUseAuth = ui->useAuth->isChecked();
		customServiceUsername = ui->authUsername->text();
		customServicePassword = ui->authPw->text();
		break;
	case StreamDestinationField::SRT:
		srtServiceEndpoint = ui->customServer->text();
		srtServiceKey = ui->key->text();
		break;
	case StreamDestinationField::ERTMP:
		ertmpServiceEndpoint = ui->customServer->text();
		ertmpServiceKey = ui->key->text();
		break;
	case StreamDestinationField::ERTSP:
		ertspServiceEndpoint = ui->customServer->text();
		ertspServiceKey = ui->key->text();
		break;
	case StreamDestinationField::WHIP:
		whipServiceEndpoint = ui->customServer->text();
		whipServiceKey = ui->key->text();
		break;
	case StreamDestinationField::Common:
		break;
	}

	// SRT, ERTMP, ERTSP and Custom are all "rtmp_custom" services (see
	// IsRTMPCustomFamily) but each keeps its own endpoint/key slot, so
	// switching between them must not carry one's values onto another.
	if (IsSRT()) {
		ui->customServer->setText(srtServiceEndpoint);
		ui->key->setText(srtServiceKey);
		lastStreamDestinationField = StreamDestinationField::SRT;
	} else if (IsERTMP()) {
		ui->customServer->setText(ertmpServiceEndpoint);
		ui->key->setText(ertmpServiceKey);
		lastStreamDestinationField = StreamDestinationField::ERTMP;
	} else if (IsERTSP()) {
		ui->customServer->setText(ertspServiceEndpoint);
		ui->key->setText(ertspServiceKey);
		lastStreamDestinationField = StreamDestinationField::ERTSP;
	} else if (IsCustomService()) {
		ui->customServer->setText(customServiceEndpoint);
		ui->key->setText(customServiceKey);
		ui->useAuth->setChecked(customServiceUseAuth);
		ui->authUsername->setText(customServiceUsername);
		ui->authPw->setText(customServicePassword);
		lastStreamDestinationField = StreamDestinationField::Custom;
	} else if (IsWHIP()) {
		ui->customServer->setText(whipServiceEndpoint);
		ui->key->setText(whipServiceKey);
		lastStreamDestinationField = StreamDestinationField::WHIP;
	} else {
		lastStreamDestinationField = StreamDestinationField::Common;
	}
}

void OBSBasicSettings::UseStreamKeyAdvClicked()
{
	ui->streamKeyWidget->setVisible(true);
	ui->streamKeyLabel->setVisible(true);
	ui->useStreamKeyAdv->setVisible(false);
}

void OBSBasicSettings::on_service_currentIndexChanged(int idx)
{
	if (ui->service->currentData().toInt() == (int)ListOpt::ShowAll) {
		LoadServices(true);
		ui->service->showPopup();
		return;
	}

	SwapStreamDestinationField();
	ServiceChanged();

	UpdateMoreInfoLink();
	UpdateServerList();
	UpdateKeyLink();
	UpdateServiceRecommendations();

	UpdateVodTrackSetting();

	protocol = FindProtocol();
	UpdateAdvNetworkGroup();
	UpdateMultitrackVideo();

	if (ServiceSupportsCodecCheck() && UpdateResFPSLimits()) {
		lastServiceIdx = idx;
		if (IsRTMPCustomFamily())
			lastCustomServer = ui->customServer->text();
	}

	if (!IsRTMPCustomFamily()) {
		ui->advStreamTrackWidget->setCurrentWidget(ui->streamSingleTracks);
	} else {
		SwapMultiTrack(QT_TO_UTF8(protocol));
	}

	if (IsWHIP() || IsRTMPCustomFamily()) {
		ui->ppcenterGroupBox->show();
	} else {
		ui->ppcenterGroupBox->hide();
	}
	UpdateWHIPSimulcastControls();
}

void OBSBasicSettings::on_customServer_textChanged(const QString &)
{
	UpdateKeyLink();

	protocol = FindProtocol();
	UpdateAdvNetworkGroup();
	UpdateMultitrackVideo();

	if (ServiceSupportsCodecCheck())
		lastCustomServer = ui->customServer->text();

	SwapMultiTrack(QT_TO_UTF8(protocol));
	UpdateWHIPSimulcastControls();
}

void OBSBasicSettings::UpdateP2PAvailability()
{
	// P2P is only allowed for WHIP publishes (SRT/ERTMP no longer start the P2P
	// companion). The saved values are left untouched; the controls are just
	// greyed out with a note so a non-WHIP user is not misled.
	const bool allowed = IsWHIP();
	const bool enabled = ui->ppcdnP2PEnabled->isChecked();

	ui->ppcdnP2PEnabled->setEnabled(allowed);
	ui->ppcdnP2PMaxSessionsLabel->setEnabled(allowed && enabled);
	ui->ppcdnP2PMaxSessions->setEnabled(allowed && enabled);

	QString description = QTStr("Basic.Settings.Advanced.P2P.Description");
	if (!allowed)
		description += QStringLiteral("\n") + QTStr("Basic.Settings.Advanced.P2P.WHIPOnly");
	ui->ppcdnP2PDescription->setText(description);
}

void OBSBasicSettings::ServiceChanged(bool resetFields)
{
	UpdateP2PAvailability();

	std::string service = QT_TO_UTF8(ui->service->currentText());
	bool custom = IsRTMPCustomFamily();
	bool whip = IsWHIP();
	// Only the generic Custom service exposes the "use authentication"
	// checkbox; SRT/ERTMP/ERTSP (and WHIP) never use it.
	bool show_auth = IsCustomService();

	ui->disconnectAccount->setVisible(false);
	ui->bandwidthTestEnable->setVisible(false);
	ui->twitchAddonDropdown->setVisible(false);
	ui->twitchAddonLabel->setVisible(false);

	if (resetFields || lastService != service.c_str()) {
		reset_service_ui_fields(ui.get(), service, loading);

		ui->enableMultitrackVideo->setChecked(
			config_get_bool(main->Config(), "Stream1", "EnableMultitrackVideo"));
		UpdateMultitrackVideo();
	}

	ui->useAuth->setVisible(show_auth);
	ui->authUsernameLabel->setVisible(show_auth);
	ui->authUsername->setVisible(show_auth);
	ui->authPwLabel->setVisible(show_auth);
	ui->authPwWidget->setVisible(show_auth);

	if (custom || whip) {
		ui->destinationLayout->insertRow(1, ui->serverLabel, ui->serverStackedWidget);

		ui->serverStackedWidget->setCurrentIndex(1);
		ui->serverStackedWidget->setVisible(true);
		ui->serverLabel->setVisible(true);
		on_useAuth_toggled();
	} else {
		ui->serverStackedWidget->setCurrentIndex(0);
	}

	auth.reset();

	if (!main->auth) {
		return;
	}

	auto system_auth_service = main->auth->service();
	bool service_check = service.find(system_auth_service) != std::string::npos;
#ifdef YOUTUBE_ENABLED
	service_check = service_check ? service_check
				      : IsYouTubeService(system_auth_service) && IsYouTubeService(service);
#endif
	if (service_check) {
		auth = main->auth;
		OnAuthConnected();
	}
}

QString OBSBasicSettings::FindProtocol()
{
	if (IsSRT())
		return QString("SRT");

	if (IsERTSP())
		return QString("RTSP");

	if (IsERTMP())
		return QString("RTMP");

	if (IsCustomService()) {
		if (ui->customServer->text().isEmpty())
			return QString("RTMP");

		QString server = ui->customServer->text();

		if (obs_is_output_protocol_registered("RTMPS") && server.startsWith("rtmps://"))
			return QString("RTMPS");

		if (server.startsWith("srt://"))
			return QString("SRT");

		if (server.startsWith("rist://"))
			return QString("RIST");

	} else {
		obs_properties_t *props = obs_get_service_properties("rtmp_common");
		obs_property_t *services = obs_properties_get(props, "service");

		OBSDataAutoRelease settings = obs_data_create();

		obs_data_set_string(settings, "service", QT_TO_UTF8(ui->service->currentText()));
		obs_property_modified(services, settings);

		obs_properties_destroy(props);

		const char *protocol = obs_data_get_string(settings, "protocol");
		if (protocol && *protocol)
			return QT_UTF8(protocol);
	}

	return QString("RTMP");
}

void OBSBasicSettings::UpdateServerList()
{
	QString serviceName = ui->service->currentText();

	lastService = serviceName;

	obs_properties_t *props = obs_get_service_properties("rtmp_common");
	obs_property_t *services = obs_properties_get(props, "service");

	OBSDataAutoRelease settings = obs_data_create();

	obs_data_set_string(settings, "service", QT_TO_UTF8(serviceName));
	obs_property_modified(services, settings);

	obs_property_t *servers = obs_properties_get(props, "server");

	ui->server->clear();

	size_t servers_count = obs_property_list_item_count(servers);
	for (size_t i = 0; i < servers_count; i++) {
		const char *name = obs_property_list_item_name(servers, i);
		const char *server = obs_property_list_item_string(servers, i);
		ui->server->addItem(name, server);
	}

	if (serviceName == "Twitch" || serviceName == "Amazon IVS") {
		ui->server->addItem(QTStr("Basic.Settings.Stream.SpecifyCustomServer"), CustomServerUUID());
	}

	obs_properties_destroy(props);
}

void OBSBasicSettings::on_show_clicked()
{
	if (ui->key->echoMode() == QLineEdit::Password) {
		ui->key->setEchoMode(QLineEdit::Normal);
		ui->show->setText(QTStr("Hide"));
	} else {
		ui->key->setEchoMode(QLineEdit::Password);
		ui->show->setText(QTStr("Show"));
	}
}

void OBSBasicSettings::on_authPwShow_clicked()
{
	if (ui->authPw->echoMode() == QLineEdit::Password) {
		ui->authPw->setEchoMode(QLineEdit::Normal);
		ui->authPwShow->setText(QTStr("Hide"));
	} else {
		ui->authPw->setEchoMode(QLineEdit::Password);
		ui->authPwShow->setText(QTStr("Show"));
	}
}

OBSService OBSBasicSettings::SpawnTempService()
{
	bool custom = IsRTMPCustomFamily();
	bool whip = IsWHIP();
	const char *service_id = "rtmp_common";

	if (custom) {
		service_id = "rtmp_custom";
	} else if (whip) {
		service_id = "whip_custom";
	}

	OBSDataAutoRelease settings = obs_data_create();

	if (!custom && !whip) {
		obs_data_set_string(settings, "service", QT_TO_UTF8(ui->service->currentText()));
		obs_data_set_string(settings, "server", QT_TO_UTF8(ui->server->currentData().toString()));
	} else {
		obs_data_set_string(settings, "server", QT_TO_UTF8(ui->customServer->text().trimmed()));
	}

	if (whip)
		obs_data_set_string(settings, "bearer_token", QT_TO_UTF8(ui->key->text()));
	else
		obs_data_set_string(settings, "key", QT_TO_UTF8(ui->key->text()));

	OBSServiceAutoRelease newService = obs_service_create(service_id, "temp_service", settings, nullptr);
	return newService.Get();
}

void OBSBasicSettings::OnOAuthStreamKeyConnected()
{
	OAuthStreamKey *a = reinterpret_cast<OAuthStreamKey *>(auth.get());

	if (a) {
		bool validKey = !a->key().empty();

		if (validKey)
			ui->key->setText(QT_UTF8(a->key().c_str()));

		ui->streamKeyWidget->setVisible(false);
		ui->streamKeyLabel->setVisible(false);
		ui->connectAccount2->setVisible(false);
		ui->disconnectAccount->setVisible(true);
		ui->useStreamKeyAdv->setVisible(false);

		ui->connectedAccountLabel->setVisible(false);
		ui->connectedAccountText->setVisible(false);

		if (strcmp(a->service(), "Twitch") == 0) {
			ui->bandwidthTestEnable->setVisible(true);
			ui->twitchAddonLabel->setVisible(true);
			ui->twitchAddonDropdown->setVisible(true);
		} else {
			ui->bandwidthTestEnable->setChecked(false);
		}
#ifdef YOUTUBE_ENABLED
		if (IsYouTubeService(a->service())) {
			ui->key->clear();

			ui->connectedAccountLabel->setVisible(true);
			ui->connectedAccountText->setVisible(true);

			ui->connectedAccountText->setText(QTStr("Auth.LoadingChannel.Title"));

			get_yt_ch_title(ui.get());
		}
#endif
	}

	ui->streamStackWidget->setCurrentIndex((int)Section::StreamKey);
}

void OBSBasicSettings::OnAuthConnected()
{
	std::string service = QT_TO_UTF8(ui->service->currentText());
	Auth::Type type = Auth::AuthType(service);

	if (type == Auth::Type::OAuth_StreamKey || type == Auth::Type::OAuth_LinkedAccount) {
		OnOAuthStreamKeyConnected();
	}

	if (!loading) {
		stream1Changed = true;
		EnableApplyButton(true);
	}
}

void OBSBasicSettings::on_connectAccount_clicked()
{
	std::string service = QT_TO_UTF8(ui->service->currentText());

	OAuth::DeleteCookies(service);

	auth = OAuthStreamKey::Login(this, service);
	if (!!auth) {
		OnAuthConnected();
#ifdef YOUTUBE_ENABLED
		if (cef_js_avail && IsYouTubeService(service)) {
			if (!main->GetYouTubeAppDock()) {
				main->NewYouTubeAppDock();
			}
			main->GetYouTubeAppDock()->AccountConnected();
		}
#endif

		ui->useStreamKeyAdv->setVisible(false);
	}
}

#define DISCONNECT_COMFIRM_TITLE "Basic.AutoConfig.StreamPage.DisconnectAccount.Confirm.Title"
#define DISCONNECT_COMFIRM_TEXT "Basic.AutoConfig.StreamPage.DisconnectAccount.Confirm.Text"

void OBSBasicSettings::on_disconnectAccount_clicked()
{
	QMessageBox::StandardButton button;

	button = OBSMessageBox::question(this, QTStr(DISCONNECT_COMFIRM_TITLE), QTStr(DISCONNECT_COMFIRM_TEXT));

	if (button == QMessageBox::No) {
		return;
	}

	main->auth.reset();
	auth.reset();
	main->SetBroadcastFlowEnabled(false);

	std::string service = QT_TO_UTF8(ui->service->currentText());

#ifdef BROWSER_AVAILABLE
	OAuth::DeleteCookies(service);
#endif

	ui->bandwidthTestEnable->setChecked(false);

	reset_service_ui_fields(ui.get(), service, loading);

	ui->bandwidthTestEnable->setVisible(false);
	ui->twitchAddonDropdown->setVisible(false);
	ui->twitchAddonLabel->setVisible(false);
	ui->key->setText("");

	ui->connectedAccountLabel->setVisible(false);
	ui->connectedAccountText->setVisible(false);

#ifdef YOUTUBE_ENABLED
	if (cef_js_avail && IsYouTubeService(service)) {
		if (!main->GetYouTubeAppDock()) {
			main->NewYouTubeAppDock();
		}
		main->GetYouTubeAppDock()->AccountDisconnected();
		main->GetYouTubeAppDock()->Update();
	}
#endif
}

void OBSBasicSettings::on_useStreamKey_clicked()
{
	ui->streamStackWidget->setCurrentIndex((int)Section::StreamKey);
}

void OBSBasicSettings::on_useAuth_toggled()
{
	if (!IsCustomService())
		return;

	bool use_auth = ui->useAuth->isChecked();

	ui->authUsernameLabel->setVisible(use_auth);
	ui->authUsername->setVisible(use_auth);
	ui->authPwLabel->setVisible(use_auth);
	ui->authPwWidget->setVisible(use_auth);
}

bool OBSBasicSettings::IsCustomServer()
{
	return ui->server->currentData() == QVariant{CustomServerUUID()};
}

void OBSBasicSettings::on_server_currentIndexChanged(int /*index*/)
{
	auto server_is_custom = IsCustomServer();

	ui->serviceCustomServerLabel->setVisible(server_is_custom);
	ui->serviceCustomServer->setVisible(server_is_custom);
}

void OBSBasicSettings::UpdateVodTrackSetting()
{
	bool enableForCustomServer = config_get_bool(App()->GetUserConfig(), "General", "EnableCustomServerVodTrack");
	bool enableVodTrack = ui->service->currentText() == "Twitch";
	bool wasEnabled = !!vodTrackCheckbox;

	if (enableForCustomServer && IsCustomService())
		enableVodTrack = true;

	if (enableVodTrack == wasEnabled)
		return;

	if (!enableVodTrack) {
		delete vodTrackCheckbox;
		delete vodTrackContainer;
		delete simpleVodTrack;
		return;
	}

	/* -------------------------------------- */
	/* simple output mode vod track widgets   */

	bool simpleAdv = ui->simpleOutAdvanced->isChecked();
	bool vodTrackEnabled = config_get_bool(main->Config(), "SimpleOutput", "VodTrackEnabled");

	simpleVodTrack = new QCheckBox(this);
	simpleVodTrack->setText(QTStr("Basic.Settings.Output.Simple.TwitchVodTrack"));
	simpleVodTrack->setVisible(simpleAdv);
	simpleVodTrack->setChecked(vodTrackEnabled);

	int pos;
	ui->simpleStreamingLayout->getWidgetPosition(ui->simpleOutAdvanced, &pos, nullptr);
	ui->simpleStreamingLayout->insertRow(pos + 1, nullptr, simpleVodTrack);

	HookWidget(simpleVodTrack.data(), &QCheckBox::clicked, &OBSBasicSettings::OutputsChanged);
	connect(ui->simpleOutAdvanced, &QCheckBox::toggled, simpleVodTrack.data(), &QCheckBox::setVisible);

	/* -------------------------------------- */
	/* advanced output mode vod track widgets */

	vodTrackCheckbox = new QCheckBox(this);
	vodTrackCheckbox->setText(QTStr("Basic.Settings.Output.Adv.TwitchVodTrack"));
	vodTrackCheckbox->setLayoutDirection(Qt::RightToLeft);

	vodTrackContainer = new QWidget(this);
	QHBoxLayout *vodTrackLayout = new QHBoxLayout();
	for (int i = 0; i < MAX_AUDIO_MIXES; i++) {
		vodTrack[i] = new QRadioButton(QString::number(i + 1));
		vodTrackLayout->addWidget(vodTrack[i]);

		HookWidget(vodTrack[i].data(), &QRadioButton::clicked, &OBSBasicSettings::OutputsChanged);
	}

	HookWidget(vodTrackCheckbox.data(), &QCheckBox::clicked, &OBSBasicSettings::OutputsChanged);

	vodTrackLayout->addStretch();
	vodTrackLayout->setContentsMargins(0, 0, 0, 0);

	vodTrackContainer->setLayout(vodTrackLayout);

	ui->advOutTopLayout->insertRow(2, vodTrackCheckbox, vodTrackContainer);

	vodTrackEnabled = config_get_bool(main->Config(), "AdvOut", "VodTrackEnabled");
	vodTrackCheckbox->setChecked(vodTrackEnabled);
	vodTrackContainer->setEnabled(vodTrackEnabled);

	connect(vodTrackCheckbox, &QCheckBox::clicked, vodTrackContainer, &QWidget::setEnabled);

	int trackIndex = config_get_int(main->Config(), "AdvOut", "VodTrackIndex");
	for (int i = 0; i < MAX_AUDIO_MIXES; i++) {
		vodTrack[i]->setChecked((i + 1) == trackIndex);
	}
}

OBSService OBSBasicSettings::GetStream1Service()
{
	return stream1Changed ? SpawnTempService() : OBSService(main->GetService());
}

void OBSBasicSettings::UpdateServiceRecommendations()
{
	bool customServer = IsRTMPCustomFamily();
	ui->ignoreRecommended->setVisible(!customServer);
	ui->enforceSettingsLabel->setVisible(!customServer);

	OBSService service = GetStream1Service();

	int vbitrate, abitrate;
	BPtr<obs_service_resolution> res_list;
	size_t res_count;
	int fps;

	obs_service_get_max_bitrate(service, &vbitrate, &abitrate);
	obs_service_get_supported_resolutions(service, &res_list, &res_count);
	obs_service_get_max_fps(service, &fps);

	QString text;

#define ENFORCE_TEXT(x) QTStr("Basic.Settings.Stream.Recommended." x)
	if (vbitrate)
		text += ENFORCE_TEXT("MaxVideoBitrate").arg(QString::number(vbitrate));
	if (abitrate) {
		if (!text.isEmpty())
			text += "<br>";
		text += ENFORCE_TEXT("MaxAudioBitrate").arg(QString::number(abitrate));
	}
	if (res_count) {
		if (!text.isEmpty())
			text += "<br>";

		obs_service_resolution best_res = {};
		int best_res_pixels = 0;

		for (size_t i = 0; i < res_count; i++) {
			obs_service_resolution res = res_list[i];
			int res_pixels = res.cx + res.cy;
			if (res_pixels > best_res_pixels) {
				best_res = res;
				best_res_pixels = res_pixels;
			}
		}

		QString res_str = QString("%1x%2").arg(QString::number(best_res.cx), QString::number(best_res.cy));
		text += ENFORCE_TEXT("MaxResolution").arg(res_str);
	}
	if (fps) {
		if (!text.isEmpty())
			text += "<br>";

		text += ENFORCE_TEXT("MaxFPS").arg(QString::number(fps));
	}
#undef ENFORCE_TEXT

#ifdef YOUTUBE_ENABLED
	if (IsYouTubeService(QT_TO_UTF8(ui->service->currentText()))) {
		if (!text.isEmpty())
			text += "<br><br>";

		text += "<a href=\"https://www.youtube.com/t/terms\">"
			"YouTube Terms of Service</a><br>"
			"<a href=\"http://www.google.com/policies/privacy\">"
			"Google Privacy Policy</a><br>"
			"<a href=\"https://security.google.com/settings/security/permissions\">"
			"Google Third-Party Permissions</a>";
	}
#endif
	ui->enforceSettingsLabel->setText(text);
}

void OBSBasicSettings::DisplayEnforceWarning(bool checked)
{
	if (IsRTMPCustomFamily())
		return;

	if (!checked) {
		SimpleRecordingEncoderChanged();
		return;
	}

	QMessageBox::StandardButton button;

#define ENFORCE_WARNING(x) QTStr("Basic.Settings.Stream.IgnoreRecommended.Warn." x)

	button = OBSMessageBox::question(this, ENFORCE_WARNING("Title"), ENFORCE_WARNING("Text"));
#undef ENFORCE_WARNING

	if (button == QMessageBox::No) {
		QMetaObject::invokeMethod(ui->ignoreRecommended, "setChecked", Qt::QueuedConnection,
					  Q_ARG(bool, false));
		return;
	}

	SimpleRecordingEncoderChanged();
}

bool OBSBasicSettings::ResFPSValid(obs_service_resolution *res_list, size_t res_count, int max_fps)
{
	if (!res_count && !max_fps)
		return true;

	if (res_count) {
		QString res = ui->outputResolution->currentText();
		bool found_res = false;

		int cx, cy;
		if (sscanf(QT_TO_UTF8(res), "%dx%d", &cx, &cy) != 2)
			return false;

		for (size_t i = 0; i < res_count; i++) {
			if (res_list[i].cx == cx && res_list[i].cy == cy) {
				found_res = true;
				break;
			}
		}

		if (!found_res)
			return false;
	}

	if (max_fps) {
		int fpsType = ui->fpsType->currentIndex();
		if (fpsType != 0)
			return false;

		std::string fps_str = QT_TO_UTF8(ui->fpsCommon->currentText());
		float fps;
		sscanf(fps_str.c_str(), "%f", &fps);
		if (fps > (float)max_fps)
			return false;
	}

	return true;
}

extern void set_closest_res(int &cx, int &cy, struct obs_service_resolution *res_list, size_t count);

/* Checks for and updates the resolution and FPS limits of a service, if any.
 *
 * If the service has a resolution and/or FPS limit, this will enforce those
 * limitations in the UI itself, preventing the user from selecting a
 * resolution or FPS that's not supported.
 *
 * This is an unpleasant thing to have to do to users, but there is no other
 * way to ensure that a service's restricted resolution/framerate values are
 * properly enforced, otherwise users will just be confused when things aren't
 * working correctly. The user can turn it off if they're partner (or if they
 * want to risk getting in trouble with their service) by selecting the "Ignore
 * recommended settings" option in the stream section of settings.
 *
 * This only affects services that have a resolution and/or framerate limit, of
 * which as of this writing, and hopefully for the foreseeable future, there is
 * only one.
 */
bool OBSBasicSettings::UpdateResFPSLimits()
{
	if (loading)
		return false;

	int idx = ui->service->currentIndex();
	if (idx == -1)
		return false;

	bool ignoreRecommended = ui->ignoreRecommended->isChecked();
	BPtr<obs_service_resolution> res_list;
	size_t res_count = 0;
	int max_fps = 0;

	if (!IsRTMPCustomFamily() && !ignoreRecommended) {
		OBSService service = GetStream1Service();
		obs_service_get_supported_resolutions(service, &res_list, &res_count);
		obs_service_get_max_fps(service, &max_fps);
	}

	/* ------------------------------------ */
	/* Check for enforced res/FPS           */

	QString res = ui->outputResolution->currentText();
	QString fps_str;
	int cx = 0, cy = 0;
	double max_fpsd = (double)max_fps;
	int closest_fps_index = -1;
	double fpsd;

	sscanf(QT_TO_UTF8(res), "%dx%d", &cx, &cy);

	if (res_count)
		set_closest_res(cx, cy, res_list, res_count);

	if (max_fps) {
		int fpsType = ui->fpsType->currentIndex();

		if (fpsType == 1) { //Integer
			fpsd = (double)ui->fpsInteger->value();
		} else if (fpsType == 2) { //Fractional
			fpsd = (double)ui->fpsNumerator->value() / (double)ui->fpsDenominator->value();
		} else { //Common
			sscanf(QT_TO_UTF8(ui->fpsCommon->currentText()), "%lf", &fpsd);
		}

		double closest_diff = 1000000000000.0;

		for (int i = 0; i < ui->fpsCommon->count(); i++) {
			double com_fpsd;
			sscanf(QT_TO_UTF8(ui->fpsCommon->itemText(i)), "%lf", &com_fpsd);

			if (com_fpsd > max_fpsd) {
				continue;
			}

			double diff = fabs(com_fpsd - fpsd);
			if (diff < closest_diff) {
				closest_diff = diff;
				closest_fps_index = i;
				fps_str = ui->fpsCommon->itemText(i);
			}
		}
	}

	QString res_str = QString("%1x%2").arg(QString::number(cx), QString::number(cy));

	/* ------------------------------------ */
	/* Display message box if res/FPS bad   */

	bool valid = ResFPSValid(res_list, res_count, max_fps);

	if (!valid) {
		/* if the user was already on facebook with an incompatible
		 * resolution, assume it's an upgrade */
		if (lastServiceIdx == -1 && lastIgnoreRecommended == -1) {
			ui->ignoreRecommended->setChecked(true);
			ui->ignoreRecommended->setProperty("changed", true);
			stream1Changed = true;
			EnableApplyButton(true);
			return UpdateResFPSLimits();
		}

		QMessageBox::StandardButton button;

#define WARNING_VAL(x) QTStr("Basic.Settings.Output.Warn.EnforceResolutionFPS." x)

		QString str;
		if (res_count)
			str += WARNING_VAL("Resolution").arg(res_str);
		if (max_fps) {
			if (!str.isEmpty())
				str += "\n";
			str += WARNING_VAL("FPS").arg(fps_str);
		}

		button = OBSMessageBox::question(this, WARNING_VAL("Title"), WARNING_VAL("Msg").arg(str));
#undef WARNING_VAL

		if (button == QMessageBox::No) {
			if (idx != lastServiceIdx)
				QMetaObject::invokeMethod(ui->service, "setCurrentIndex", Qt::QueuedConnection,
							  Q_ARG(int, lastServiceIdx));
			else
				QMetaObject::invokeMethod(ui->ignoreRecommended, "setChecked", Qt::QueuedConnection,
							  Q_ARG(bool, true));
			return false;
		}
	}

	/* ------------------------------------ */
	/* Update widgets/values if switching   */
	/* to/from enforced resolution/FPS      */

	ui->outputResolution->blockSignals(true);
	if (res_count) {
		ui->outputResolution->clear();
		ui->outputResolution->setEditable(false);
		HookWidget(ui->outputResolution, &QComboBox::currentIndexChanged,
			   &OBSBasicSettings::VideoChangedResolution);

		int new_res_index = -1;

		for (size_t i = 0; i < res_count; i++) {
			obs_service_resolution val = res_list[i];
			QString str = QString("%1x%2").arg(QString::number(val.cx), QString::number(val.cy));
			ui->outputResolution->addItem(str);

			if (val.cx == cx && val.cy == cy)
				new_res_index = (int)i;
		}

		ui->outputResolution->setCurrentIndex(new_res_index);
		if (!valid) {
			ui->outputResolution->setProperty("changed", true);
			videoChanged = true;
			EnableApplyButton(true);
		}
	} else {
		QString baseRes = ui->baseResolution->currentText();
		int baseCX, baseCY;
		sscanf(QT_TO_UTF8(baseRes), "%dx%d", &baseCX, &baseCY);

		if (!ui->outputResolution->isEditable()) {
			RecreateOutputResolutionWidget();
			ui->outputResolution->blockSignals(true);
			ResetDownscales((uint32_t)baseCX, (uint32_t)baseCY, true);
			ui->outputResolution->setCurrentText(res);
		}
	}
	ui->outputResolution->blockSignals(false);

	if (max_fps) {
		for (int i = 0; i < ui->fpsCommon->count(); i++) {
			double com_fpsd;
			sscanf(QT_TO_UTF8(ui->fpsCommon->itemText(i)), "%lf", &com_fpsd);

			if (com_fpsd > max_fpsd) {
				SetComboItemEnabled(ui->fpsCommon, i, false);
				continue;
			}
		}

		ui->fpsType->setCurrentIndex(0);
		ui->fpsCommon->setCurrentIndex(closest_fps_index);
		if (!valid) {
			ui->fpsType->setProperty("changed", true);
			ui->fpsCommon->setProperty("changed", true);
			videoChanged = true;
			EnableApplyButton(true);
		}
	} else {
		for (int i = 0; i < ui->fpsCommon->count(); i++)
			SetComboItemEnabled(ui->fpsCommon, i, true);
	}

	SetComboItemEnabled(ui->fpsType, 1, !max_fps);
	SetComboItemEnabled(ui->fpsType, 2, !max_fps);

	/* ------------------------------------ */

	lastIgnoreRecommended = (int)ignoreRecommended;

	return true;
}

static bool service_supports_codec(const char **codecs, const char *codec)
{
	if (!codecs)
		return true;

	while (*codecs) {
		if (strcmp(*codecs, codec) == 0)
			return true;
		codecs++;
	}

	return false;
}

extern bool EncoderAvailable(const char *encoder);
extern const char *get_simple_output_encoder(const char *name);

static inline bool service_supports_encoder(const char **codecs, const char *encoder)
{
	if (!EncoderAvailable(encoder))
		return false;

	const char *codec = obs_get_encoder_codec(encoder);
	return service_supports_codec(codecs, codec);
}

static bool return_first_id(void *data, const char *id)
{
	const char **output = (const char **)data;

	*output = id;
	return false;
}

bool OBSBasicSettings::ServiceAndVCodecCompatible()
{
	bool simple = (ui->outputMode->currentIndex() == 0);
	bool ret;

	const char *codec;

	if (simple) {
		QString encoder = ui->simpleOutStrEncoder->currentData().toString();
		const char *id = get_simple_output_encoder(QT_TO_UTF8(encoder));
		codec = obs_get_encoder_codec(id);
	} else {
		QString encoder = ui->advOutEncoder->currentData().toString();
		codec = obs_get_encoder_codec(QT_TO_UTF8(encoder));
	}

	OBSService service = SpawnTempService();
	const char **codecs = obs_service_get_supported_video_codecs(service);

	if (!codecs || IsRTMPCustomFamily()) {
		const char *output;
		char **output_codecs;

		obs_enum_output_types_with_protocol(QT_TO_UTF8(protocol), &output, return_first_id);

		output_codecs = strlist_split(obs_get_output_supported_video_codecs(output), ';', false);

		ret = service_supports_codec((const char **)output_codecs, codec);

		strlist_free(output_codecs);
	} else {
		ret = service_supports_codec(codecs, codec);
	}

	return ret;
}

bool OBSBasicSettings::ServiceAndACodecCompatible()
{
	bool simple = (ui->outputMode->currentIndex() == 0);
	bool ret;

	QString codec;

	if (simple) {
		codec = ui->simpleOutStrAEncoder->currentData().toString();
	} else {
		QString encoder = ui->advOutAEncoder->currentData().toString();
		codec = obs_get_encoder_codec(QT_TO_UTF8(encoder));
	}

	// Custom services do not impose a protocol-specific audio codec. Preserve
	// the encoder selected by the user for custom WHIP, SRT, RIST, or RTMP.
	if (IsRTMPCustomFamily())
		return true;

	OBSService service = SpawnTempService();
	const char **codecs = obs_service_get_supported_audio_codecs(service);

	if (!codecs) {
		const char *output;
		char **output_codecs;

		obs_enum_output_types_with_protocol(QT_TO_UTF8(protocol), &output, return_first_id);
		output_codecs = strlist_split(obs_get_output_supported_audio_codecs(output), ';', false);

		ret = service_supports_codec((const char **)output_codecs, QT_TO_UTF8(codec));

		strlist_free(output_codecs);
	} else {
		ret = service_supports_codec(codecs, QT_TO_UTF8(codec));
	}

	return ret;
}

/* we really need a way to find fallbacks in a less hardcoded way. maybe. */
static QString get_adv_fallback(const QString &enc)
{
	if (enc == "obs_nvenc_hevc_tex" || enc == "obs_nvenc_av1_tex" || enc == "jim_hevc_nvenc" ||
	    enc == "jim_av1_nvenc")
		return "obs_nvenc_h264_tex";
	if (enc == "h265_texture_amf" || enc == "av1_texture_amf")
		return "h264_texture_amf";
	if (enc == "com.apple.videotoolbox.videoencoder.ave.hevc")
		return "com.apple.videotoolbox.videoencoder.ave.avc";
	if (enc == "obs_qsv11_av1")
		return "obs_qsv11";
	return "obs_x264";
}

static QString get_adv_audio_fallback(const QString &enc)
{
	const char *codec = obs_get_encoder_codec(QT_TO_UTF8(enc));

	if (codec && strcmp(codec, "aac") == 0)
		return "ffmpeg_opus";

	QString aac_default = "ffmpeg_aac";
	if (EncoderAvailable("CoreAudio_AAC"))
		aac_default = "CoreAudio_AAC";
	else if (EncoderAvailable("libfdk_aac"))
		aac_default = "libfdk_aac";

	return aac_default;
}

static QString get_simple_fallback(const QString &enc)
{
	if (enc == SIMPLE_ENCODER_NVENC_HEVC || enc == SIMPLE_ENCODER_NVENC_AV1)
		return SIMPLE_ENCODER_NVENC;
	if (enc == SIMPLE_ENCODER_AMD_HEVC || enc == SIMPLE_ENCODER_AMD_AV1)
		return SIMPLE_ENCODER_AMD;
	if (enc == SIMPLE_ENCODER_APPLE_HEVC)
		return SIMPLE_ENCODER_APPLE_H264;
	if (enc == SIMPLE_ENCODER_QSV_AV1)
		return SIMPLE_ENCODER_QSV;
	return SIMPLE_ENCODER_X264;
}

bool OBSBasicSettings::ServiceSupportsCodecCheck()
{
	if (loading)
		return false;

	bool vcodec_compat = ServiceAndVCodecCompatible();
	bool acodec_compat = ServiceAndACodecCompatible();

	if (vcodec_compat && acodec_compat) {
		if (lastServiceIdx != ui->service->currentIndex() || IsRTMPCustomFamily())
			ResetEncoders(true);
		return true;
	}

	QString service = ui->service->currentText();
	QString cur_video_name;
	QString fb_video_name;
	QString cur_audio_name;
	QString fb_audio_name;
	bool simple = (ui->outputMode->currentIndex() == 0);

	/* ------------------------------------------------- */
	/* get current codec                                 */

	if (simple) {
		QString cur_enc = ui->simpleOutStrEncoder->currentData().toString();
		QString fb_enc = get_simple_fallback(cur_enc);

		int cur_idx = ui->simpleOutStrEncoder->findData(cur_enc);
		int fb_idx = ui->simpleOutStrEncoder->findData(fb_enc);

		cur_video_name = ui->simpleOutStrEncoder->itemText(cur_idx);
		fb_video_name = ui->simpleOutStrEncoder->itemText(fb_idx);

		cur_enc = ui->simpleOutStrAEncoder->currentData().toString();
		fb_enc = (cur_enc == "opus") ? "aac" : "opus";

		cur_audio_name = ui->simpleOutStrAEncoder->itemText(ui->simpleOutStrAEncoder->findData(cur_enc));
		fb_audio_name = (cur_enc == "opus") ? QTStr("Basic.Settings.Output.Simple.Codec.AAC")
						    : QTStr("Basic.Settings.Output.Simple.Codec.Opus");
	} else {
		QString cur_enc = ui->advOutEncoder->currentData().toString();
		QString fb_enc = get_adv_fallback(cur_enc);

		cur_video_name = obs_encoder_get_display_name(QT_TO_UTF8(cur_enc));
		fb_video_name = obs_encoder_get_display_name(QT_TO_UTF8(fb_enc));

		cur_enc = ui->advOutAEncoder->currentData().toString();
		fb_enc = get_adv_audio_fallback(cur_enc);

		cur_audio_name = obs_encoder_get_display_name(QT_TO_UTF8(cur_enc));
		fb_audio_name = obs_encoder_get_display_name(QT_TO_UTF8(fb_enc));
	}

#define WARNING_VAL(x) QTStr("Basic.Settings.Output.Warn.ServiceCodecCompatibility." x)

	QString msg = WARNING_VAL("Msg").arg(service, vcodec_compat ? cur_audio_name : cur_video_name,
					     vcodec_compat ? fb_audio_name : fb_video_name);
	if (!vcodec_compat && !acodec_compat)
		msg = WARNING_VAL("Msg2").arg(service, cur_video_name, cur_audio_name, fb_video_name, fb_audio_name);

	auto button = OBSMessageBox::question(this, WARNING_VAL("Title"), msg);
#undef WARNING_VAL

	if (button == QMessageBox::No) {
		if ((IsRTMPCustomFamily()) && lastServiceIdx == ui->service->currentIndex())
			QMetaObject::invokeMethod(ui->customServer, "setText", Qt::QueuedConnection,
						  Q_ARG(QString, lastCustomServer));
		else
			QMetaObject::invokeMethod(ui->service, "setCurrentIndex", Qt::QueuedConnection,
						  Q_ARG(int, lastServiceIdx));
		return false;
	}

	ResetEncoders(true);
	return true;
}

#define TEXT_USE_STREAM_ENC QTStr("Basic.Settings.Output.Adv.Recording.UseStreamEncoder")

void OBSBasicSettings::ResetEncoders(bool streamOnly)
{
	QString lastAdvVideoEnc = ui->advOutEncoder->currentData().toString();
	QString lastVideoEnc = ui->simpleOutStrEncoder->currentData().toString();
	OBSService service = SpawnTempService();
	const char **vcodecs = obs_service_get_supported_video_codecs(service);
	const char **acodecs = obs_service_get_supported_audio_codecs(service);
	const char *type;
	BPtr<char *> output_vcodecs;
	BPtr<char *> output_acodecs;
	size_t idx = 0;
	// Streaming audio is a single fixed choice: the ppobs dual-audio encoder
	// (Opus primary + AAC published alongside). Captured here so both the
	// simple and advanced pickers get one identical item.
	QString ppcdnOpusType;

	if (!vcodecs || IsRTMPCustomFamily()) {
		const char *output;

		obs_enum_output_types_with_protocol(QT_TO_UTF8(protocol), &output, return_first_id);
		output_vcodecs = strlist_split(obs_get_output_supported_video_codecs(output), ';', false);
		vcodecs = (const char **)output_vcodecs.Get();
	}

	if (!acodecs && !IsRTMPCustomFamily()) {
		const char *output;

		obs_enum_output_types_with_protocol(QT_TO_UTF8(protocol), &output, return_first_id);
		output_acodecs = strlist_split(obs_get_output_supported_audio_codecs(output), ';', false);
		acodecs = (const char **)output_acodecs.Get();
	}

	/* SRT / WHIP / ERTMP deliver audio over a live transport we only support
	 * with Opus, so restrict the *stream* audio codec to Opus and filter every
	 * other codec (AAC, ...) out of the picker. Recording encoders keep the
	 * full list - they write a local file, not the live service. */
	static const char *opusOnlyAcodecs[] = {"opus", nullptr};
	const char **streamAcodecs = acodecs;
	if (IsSRT() || IsWHIP() || IsERTMP())
		streamAcodecs = opusOnlyAcodecs;

	QSignalBlocker s1(ui->simpleOutStrEncoder);
	QSignalBlocker s2(ui->advOutEncoder);
	QSignalBlocker s3(ui->simpleOutStrAEncoder);
	QSignalBlocker s4(ui->advOutAEncoder);

	/* ------------------------------------------------- */
	/* clear encoder lists                               */

	ui->simpleOutStrEncoder->clear();
	ui->advOutEncoder->clear();
	ui->simpleOutStrAEncoder->clear();
	ui->advOutAEncoder->clear();

	if (!streamOnly) {
		ui->advOutRecEncoder->clear();
		ui->advOutRecAEncoder->clear();
	}

	/* ------------------------------------------------- */
	/* load advanced stream/recording encoders           */

	while (obs_enum_encoder_types(idx++, &type)) {
		const char *name = obs_encoder_get_display_name(type);
		const char *codec = obs_get_encoder_codec(type);
		uint32_t caps = obs_get_encoder_caps(type);

		QString qName = QT_UTF8(name);
		QString qType = QT_UTF8(type);

		if (obs_get_encoder_type(type) == OBS_ENCODER_VIDEO) {
			if ((caps & ENCODER_HIDE_FLAGS) != 0)
				continue;

			if (service_supports_codec(vcodecs, codec))
				ui->advOutEncoder->addItem(qName, qType);
			if (!streamOnly)
				ui->advOutRecEncoder->addItem(qName, qType);
		}

		if (obs_get_encoder_type(type) == OBS_ENCODER_AUDIO) {
			// Streaming audio is always the dual Opus+AAC encoder; remember
			// the registered Opus type for the single picker entry. The
			// recording pickers keep the full list.
			if (ppcdnOpusType.isEmpty() && service_supports_codec(streamAcodecs, codec) &&
			    codec && strcmp(codec, "opus") == 0)
				ppcdnOpusType = qType;
			if (!streamOnly)
				ui->advOutRecAEncoder->addItem(qName, qType);
		}
	}

	if (ppcdnOpusType.isEmpty())
		ppcdnOpusType = "ffmpeg_opus";
	ui->advOutAEncoder->addItem("ffmpeg opus + aac", ppcdnOpusType);

	ui->advOutEncoder->model()->sort(0);
	ui->advOutAEncoder->model()->sort(0);

	if (!streamOnly) {
		ui->advOutRecEncoder->model()->sort(0);
		ui->advOutRecEncoder->insertItem(0, TEXT_USE_STREAM_ENC, "none");
		ui->advOutRecAEncoder->model()->sort(0);
		ui->advOutRecAEncoder->insertItem(0, TEXT_USE_STREAM_ENC, "none");
	}

	/* ------------------------------------------------- */
	/* load simple stream encoders                       */

#define ENCODER_STR(str) QTStr("Basic.Settings.Output.Simple.Encoder." str)

	ui->simpleOutStrEncoder->addItem(ENCODER_STR("Software"), QString(SIMPLE_ENCODER_X264));
#ifdef _WIN32
	if (service_supports_encoder(vcodecs, "obs_qsv11"))
		ui->simpleOutStrEncoder->addItem(ENCODER_STR("Hardware.QSV.H264"), QString(SIMPLE_ENCODER_QSV));
	if (service_supports_encoder(vcodecs, "obs_qsv11_av1"))
		ui->simpleOutStrEncoder->addItem(ENCODER_STR("Hardware.QSV.AV1"), QString(SIMPLE_ENCODER_QSV_AV1));
#endif
	if (service_supports_encoder(vcodecs, "ffmpeg_nvenc"))
		ui->simpleOutStrEncoder->addItem(ENCODER_STR("Hardware.NVENC.H264"), QString(SIMPLE_ENCODER_NVENC));
	if (service_supports_encoder(vcodecs, "obs_nvenc_av1_tex"))
		ui->simpleOutStrEncoder->addItem(ENCODER_STR("Hardware.NVENC.AV1"), QString(SIMPLE_ENCODER_NVENC_AV1));
#ifdef ENABLE_HEVC
	if (service_supports_encoder(vcodecs, "h265_texture_amf"))
		ui->simpleOutStrEncoder->addItem(ENCODER_STR("Hardware.AMD.HEVC"), QString(SIMPLE_ENCODER_AMD_HEVC));
	if (service_supports_encoder(vcodecs, "ffmpeg_hevc_nvenc"))
		ui->simpleOutStrEncoder->addItem(ENCODER_STR("Hardware.NVENC.HEVC"),
						 QString(SIMPLE_ENCODER_NVENC_HEVC));
#endif
	if (service_supports_encoder(vcodecs, "h264_texture_amf"))
		ui->simpleOutStrEncoder->addItem(ENCODER_STR("Hardware.AMD.H264"), QString(SIMPLE_ENCODER_AMD));
	if (service_supports_encoder(vcodecs, "av1_texture_amf"))
		ui->simpleOutStrEncoder->addItem(ENCODER_STR("Hardware.AMD.AV1"), QString(SIMPLE_ENCODER_AMD_AV1));
/* Preprocessor guard required for the macOS version check */
#ifdef __APPLE__
	if (service_supports_encoder(vcodecs, "com.apple.videotoolbox.videoencoder.ave.avc")
#ifndef __aarch64__
	    && os_get_emulation_status() == true
#endif
	) {
		if (__builtin_available(macOS 13.0, *)) {
			ui->simpleOutStrEncoder->addItem(ENCODER_STR("Hardware.Apple.H264"),
							 QString(SIMPLE_ENCODER_APPLE_H264));
		}
	}
#ifdef ENABLE_HEVC
	if (service_supports_encoder(vcodecs, "com.apple.videotoolbox.videoencoder.ave.hevc")
#ifndef __aarch64__
	    && os_get_emulation_status() == true
#endif
	) {
		if (__builtin_available(macOS 13.0, *)) {
			ui->simpleOutStrEncoder->addItem(ENCODER_STR("Hardware.Apple.HEVC"),
							 QString(SIMPLE_ENCODER_APPLE_HEVC));
		}
	}
#endif
#endif
	ui->simpleOutStrAEncoder->addItem("ffmpeg opus + aac", "opus");
#undef ENCODER_STR

	/* ------------------------------------------------- */
	/* Find fallback encoders                            */

	if (!lastAdvVideoEnc.isEmpty()) {
		int idx = ui->advOutEncoder->findData(lastAdvVideoEnc);
		if (idx == -1) {
			lastAdvVideoEnc = get_adv_fallback(lastAdvVideoEnc);
			ui->advOutEncoder->setProperty("changed", QVariant(true));
			OutputsChanged();
		}

		idx = ui->advOutEncoder->findData(lastAdvVideoEnc);
		s2.unblock();
		ui->advOutEncoder->setCurrentIndex(idx);
	}

	// Streaming audio has exactly one choice (dual Opus+AAC).
	if (ui->advOutAEncoder->count() > 0) {
		s4.unblock();
		ui->advOutAEncoder->setCurrentIndex(0);
	}

	if (!lastVideoEnc.isEmpty()) {
		int idx = ui->simpleOutStrEncoder->findData(lastVideoEnc);
		if (idx == -1) {
			lastVideoEnc = get_simple_fallback(lastVideoEnc);
			ui->simpleOutStrEncoder->setProperty("changed", QVariant(true));
			OutputsChanged();
		}

		idx = ui->simpleOutStrEncoder->findData(lastVideoEnc);
		s1.unblock();
		ui->simpleOutStrEncoder->setCurrentIndex(idx);
	}

	// Streaming audio has exactly one choice (dual Opus+AAC).
	if (ui->simpleOutStrAEncoder->count() > 0) {
		s3.unblock();
		ui->simpleOutStrAEncoder->setCurrentIndex(0);
	}
}
