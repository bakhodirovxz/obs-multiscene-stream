/*
obs-multiscene-stream
Copyright (C) 2026 obs-multiscene-stream contributors

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

#include "virtual-output.hpp"

#include "key-protect.hpp"
#include "logger.hpp"

#include <obs-module.h>
#include <plugin-support.h>

#include <QDateTime>
#include <QMetaObject>
#include <QThreadPool>
#include <QUrl>

#include <algorithm>
#include <cstring>

static QString mtext(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

// Server URL safe for logs and reports: scheme://host[:port]/app only. Some
// users paste the full ingest URL including the key into the server field,
// so everything after the first path segment is masked (SEC-2).
static QString safe_server(const std::string &server)
{
	QUrl url(QString::fromStdString(server));
	if (!url.isValid() || url.host().isEmpty())
		return QStringLiteral("(not a valid URL)");
	QString out = url.scheme() + QStringLiteral("://") + url.host();
	if (url.port() > 0)
		out += QLatin1Char(':') + QString::number(url.port());
	QStringList parts = url.path().split(QLatin1Char('/'), Qt::SkipEmptyParts);
	if (!parts.isEmpty())
		out += QLatin1Char('/') + parts.front();
	if (parts.size() > 1 || url.hasQuery())
		out += QStringLiteral("/***");
	return out;
}

static const char *state_name(VirtualOutput::State state)
{
	switch (state) {
	case VirtualOutput::State::Idle:
		return "Idle";
	case VirtualOutput::State::Connecting:
		return "Connecting";
	case VirtualOutput::State::Live:
		return "Live";
	case VirtualOutput::State::Reconnecting:
		return "Reconnecting";
	case VirtualOutput::State::Error:
		return "Error";
	}
	return "?";
}

static QString code_name(int code)
{
	switch (code) {
	case OBS_OUTPUT_SUCCESS:
		return QStringLiteral("OBS_OUTPUT_SUCCESS (0)");
	case OBS_OUTPUT_BAD_PATH:
		return QStringLiteral("OBS_OUTPUT_BAD_PATH (-1)");
	case OBS_OUTPUT_CONNECT_FAILED:
		return QStringLiteral("OBS_OUTPUT_CONNECT_FAILED (-2)");
	case OBS_OUTPUT_INVALID_STREAM:
		return QStringLiteral("OBS_OUTPUT_INVALID_STREAM (-3)");
	case OBS_OUTPUT_ERROR:
		return QStringLiteral("OBS_OUTPUT_ERROR (-4)");
	case OBS_OUTPUT_DISCONNECTED:
		return QStringLiteral("OBS_OUTPUT_DISCONNECTED (-5)");
	case OBS_OUTPUT_UNSUPPORTED:
		return QStringLiteral("OBS_OUTPUT_UNSUPPORTED (-6)");
	case OBS_OUTPUT_NO_SPACE:
		return QStringLiteral("OBS_OUTPUT_NO_SPACE (-7)");
	case OBS_OUTPUT_ENCODE_ERROR:
		return QStringLiteral("OBS_OUTPUT_ENCODE_ERROR (-8)");
	default:
		return QStringLiteral("unknown (%1)").arg(code);
	}
}

static QString stop_code_hint(int code)
{
	switch (code) {
	case OBS_OUTPUT_BAD_PATH:
		return QStringLiteral(
			"The server rejected the stream path. Check the server URL (e.g. "
			"rtmps://a.rtmps.youtube.com:443/live2) and that the stream key belongs to that service.");
	case OBS_OUTPUT_CONNECT_FAILED:
		return QStringLiteral(
			"No connection could be opened. Check the internet connection, firewall/antivirus, and "
			"the server address and port. rtmps:// needs outbound port 443, rtmp:// needs 1935.");
	case OBS_OUTPUT_INVALID_STREAM:
		return QStringLiteral(
			"The server refused the stream key. Make sure the key is correct and not expired/reset, "
			"and that live streaming is enabled for the channel.");
	case OBS_OUTPUT_DISCONNECTED:
		return QStringLiteral(
			"The connection dropped and all automatic reconnect attempts failed. Check network "
			"stability and upload bandwidth (sum of all stream bitrates); lower the bitrate if needed.");
	case OBS_OUTPUT_UNSUPPORTED:
		return QStringLiteral("The server or output does not accept this format. Use H.264 video with AAC "
				      "audio for RTMP.");
	case OBS_OUTPUT_NO_SPACE:
		return QStringLiteral("The disk is full.");
	case OBS_OUTPUT_ENCODE_ERROR:
		return QStringLiteral(
			"The video encoder failed during the stream. Try another encoder (e.g. x264) under "
			"Advanced, update the GPU driver, or lower resolution/bitrate. Too many simultaneous "
			"hardware encoder sessions (NVENC/QSV/AMF) can also cause this.");
	default:
		return QStringLiteral("See the OBS log (Help > Log Files) around the time of this error.");
	}
}

/* ---------------- private worker pool ---------------- */

// A dedicated pool instead of QThreadPool::globalInstance(): a stop task can
// legitimately block for the whole TCP/TLS connect timeout (rtmp-stream joins
// its connect thread in stop and destroy), and that must neither starve the
// start tasks of other outputs nor other users of Qt's global pool.
// Only ever touched from the UI thread.
static QThreadPool *g_pool = nullptr;

static QThreadPool *worker_pool()
{
	if (!g_pool) {
		g_pool = new QThreadPool();
		// start + stop + destroy of every output may overlap
		g_pool->setMaxThreadCount(MAX_OUTPUTS * 3);
		g_pool->setExpiryTimeout(10000);
	}
	return g_pool;
}

void VirtualOutput::waitForBackgroundWork()
{
	if (g_pool)
		g_pool->waitForDone();
}

void VirtualOutput::releaseBackgroundPool()
{
	if (!g_pool)
		return;
	g_pool->waitForDone();
	delete g_pool;
	g_pool = nullptr;
}

/* ---------------- VirtualOutput ---------------- */

VirtualOutput::VirtualOutput(const OutputConfig &cfg, QObject *parent) : QObject(parent), cfg_(cfg) {}

VirtualOutput::~VirtualOutput()
{
	// normally a no-op (the chain is already gone when an output is
	// deleted); the async path never touches `this` after returning
	hardShutdown(true);
}

void VirtualOutput::setConfig(const OutputConfig &cfg)
{
	if (isActive())
		return;
	cfg_ = cfg;
}

uint64_t VirtualOutput::totalBytes() const
{
	// Called from a UI timer: never wait here. A start task holds the
	// mutex while encoders initialize, which can take seconds.
	std::unique_lock<std::mutex> lock(*chain_mutex_, std::try_to_lock);
	if (lock.owns_lock())
		bytes_cache_ = chain_.output ? obs_output_get_total_bytes(chain_.output) : 0;
	return bytes_cache_;
}

bool VirtualOutput::sceneExists() const
{
	if (cfg_.scene_name.empty())
		return false;
	obs_source_t *src = obs_get_source_by_name(cfg_.scene_name.c_str());
	if (!src)
		return false;
	bool is_scene = obs_source_is_scene(src);
	obs_source_release(src);
	return is_scene;
}

bool VirtualOutput::boundSceneRemoved() const
{
	if (!scene_weak_)
		return false;
	obs_source_t *src = obs_weak_source_get_source(scene_weak_);
	if (!src)
		return true; // already destroyed
	bool removed = obs_source_removed(src);
	obs_source_release(src);
	return removed;
}

bool VirtualOutput::syncSceneNameFromSource()
{
	if (!scene_weak_)
		return false;
	obs_source_t *src = obs_weak_source_get_source(scene_weak_);
	if (!src)
		return false;
	bool changed = false;
	const char *name = obs_source_get_name(src);
	if (!obs_source_removed(src) && name && cfg_.scene_name != name) {
		obs_log(LOG_INFO, "output '%s': bound scene renamed '%s' -> '%s'", cfg_.name.c_str(),
			cfg_.scene_name.c_str(), name);
		cfg_.scene_name = name;
		changed = true;
	}
	obs_source_release(src);
	return changed;
}

void VirtualOutput::releaseSceneWeak()
{
	if (scene_weak_) {
		obs_weak_source_release(scene_weak_);
		scene_weak_ = nullptr;
	}
}

void VirtualOutput::setState(State state, const QString &message)
{
	state_ = state;
	if (state == State::Error)
		last_error_ = message;
	else if (state == State::Live || state == State::Idle)
		last_error_.clear();
	emit stateChanged(state, message);
}

bool VirtualOutput::start()
{
	if (isActive() || starting_)
		return false;

	obs_source_t *scene = obs_get_source_by_name(cfg_.scene_name.c_str());
	if (!scene || !obs_source_is_scene(scene)) {
		if (scene)
			obs_source_release(scene);
		reportError(mtext("Error.SceneMissing").arg(QString::fromStdString(cfg_.scene_name)), QString(),
			    QStringLiteral("before start"), 0,
			    QStringLiteral("The bound scene was deleted or renamed while OBS was closed, or another "
					   "scene collection is active. Pick a scene in the output card."));
		return false;
	}

	auto raw_key = keyprotect::unprotect(cfg_.key_protected);
	if (!raw_key) {
		// config copied from another user account (T-23)
		obs_source_release(scene);
		reportError(mtext("Error.KeyNeedsReentry"), QStringLiteral("DPAPI decryption failed"),
			    QStringLiteral("before start"), 0,
			    QStringLiteral("Stream keys are encrypted for the current Windows user. The config was "
					   "copied from another user or PC: open Settings and paste the key again."));
		return false;
	}

	obs_log(LOG_INFO,
		"output '%s': starting (scene '%s', server '%s', encoder '%s', %d kbps, size %s, audio track %d @ "
		"%d kbps)",
		cfg_.name.c_str(), cfg_.scene_name.c_str(), safe_server(cfg_.server).toUtf8().constData(),
		cfg_.encoder_id.c_str(), cfg_.video_bitrate,
		cfg_.out_width > 0 && cfg_.out_height > 0
			? QStringLiteral("%1x%2").arg(cfg_.out_width).arg(cfg_.out_height).toUtf8().constData()
			: "canvas",
		cfg_.audio_track, cfg_.audio_bitrate);
	live_clock_.invalidate();
	reconnects_ = 0;

	// one weak ref for the UI-side delete/rename checks, one handed to
	// the task (a weak ref keeps nothing alive if the task is cancelled)
	releaseSceneWeak();
	scene_weak_ = obs_source_get_weak_source(scene);
	obs_weak_source_t *task_weak = obs_source_get_weak_source(scene);
	obs_source_release(scene);

	bytes_cache_ = 0;
	pending_stop_ = false;
	starting_ = true;
	setState(State::Connecting);

	// OPT-4: never block the UI thread on connect/DNS/encoder init. The
	// generation token lets hardShutdown() cancel this task even while it
	// is still queued in the pool. The task works on a copy of the config
	// so the UI thread may keep using cfg_ freely.
	quint64 gen = generation_->fetch_add(1) + 1;
	worker_pool()->start([this, mtx = chain_mutex_, genp = generation_, gen, cfg = cfg_, weak = task_weak,
			      key = std::move(*raw_key)]() mutable {
		obs_source_t *src = obs_weak_source_get_source(weak); // null if destroyed meanwhile
		obs_weak_source_release(weak);

		std::lock_guard<std::mutex> lock(*mtx);
		if (genp->load() != gen) {
			// cancelled; `this` may be gone
			if (src)
				obs_source_release(src);
			std::fill(key.begin(), key.end(), '\0');
			return;
		}
		buildAndStartWorker(cfg, src, std::move(key), gen);
	});
	return true;
}

static obs_data_t *make_video_encoder_settings(const OutputConfig &cfg)
{
	obs_data_t *s = obs_data_create();
	obs_data_set_int(s, "bitrate", cfg.video_bitrate);
	obs_data_set_int(s, "keyint_sec", 2);
	obs_data_set_string(s, "rate_control", "CBR");
	if (cfg.encoder_id.find("x264") != std::string::npos)
		obs_data_set_string(s, "preset", "veryfast");
	else if (cfg.encoder_id.find("nvenc") != std::string::npos)
		obs_data_set_string(s, "preset2", "p5");
	return s;
}

// Runs on a worker thread with *chain_mutex_ already locked and the
// generation verified by the caller; takes ownership of `scene`. Builds the
// full chain in the order required by the spec; on any failure rolls back
// everything it created and reports the failing step. Everything done here
// is bounded (obs_output_start() only spawns rtmp's connect thread), so a
// hardShutdown() waiting for this task waits at most for encoder init.
void VirtualOutput::buildAndStartWorker(const OutputConfig &cfg, obs_source_t *scene, std::string raw_key, quint64 gen)
{
	auto wipe_key = [&raw_key]() {
		// SEC-2: wipe the raw key from this thread's memory
		std::fill(raw_key.begin(), raw_key.end(), '\0');
		raw_key.clear();
	};

	auto fail = [this, gen, &wipe_key](const QString &message, const QString &detail) {
		wipe_key();
		// roll back partial chain (NFR-5); the output was never
		// started, so destroying it cannot block
		Chain partial = detachChainLocked();
		destroyChain(partial, false);
		QMetaObject::invokeMethod(this, "onStartFailed", Qt::QueuedConnection, Q_ARG(QString, message),
					  Q_ARG(QString, detail), Q_ARG(quint64, gen));
	};

	// 1. bound scene (resolved on the UI thread in start())
	chain_.scene = scene;
	if (!scene || !obs_source_is_scene(scene) || obs_source_removed(scene)) {
		fail(mtext("Error.SceneMissing").arg(QString::fromStdString(cfg.scene_name)), QString());
		return;
	}

	// 2. independent view rendering the bound scene
	chain_.view = obs_view_create();
	obs_view_set_source(chain_.view, 0, scene);

	// obs_view_create() makes an AUX view, which only marks the scene as
	// *showing*. Sources that run only while *active* (media/VLC sources,
	// "close/stop when inactive", browser "refresh when active", ...) then
	// stop as soon as the scene leaves the program output, and the stream
	// shows black until the scene is made active again (e.g. by switching
	// to it and toggling a source). A stream is a main output: hold an
	// active ref like the program view does. Our mix has mix_audio=false,
	// so this does not leak the scene's audio into the global mix.
	obs_source_inc_active(scene);
	chain_.scene_active = true;

	// 3. video mix for the view; FPS/format inherited from main video
	//    settings (FR-3.2), only the output size may differ
	obs_video_info ovi;
	if (!obs_get_video_info(&ovi)) {
		fail(mtext("Error.ViewFail"), QStringLiteral("no video info"));
		return;
	}
	if (cfg.out_width > 0 && cfg.out_height > 0) {
		ovi.output_width = (uint32_t)cfg.out_width;
		ovi.output_height = (uint32_t)cfg.out_height;
	} else {
		// canvas passthrough, no extra scaling (OPT-2)
		ovi.output_width = ovi.base_width;
		ovi.output_height = ovi.base_height;
	}
	chain_.video = obs_view_add2(chain_.view, &ovi);
	if (!chain_.video) {
		fail(mtext("Error.ViewFail"), QString());
		return;
	}

	std::string base = "mss_" + cfg.name;

	// 4. video encoder — OPT-3: every VirtualOutput owns its encoders.
	// OBS encoders are bound to a single output once started; do NOT
	// "optimize" by sharing encoder instances between outputs.
	obs_data_t *vs = make_video_encoder_settings(cfg);
	chain_.venc = obs_video_encoder_create(cfg.encoder_id.c_str(), (base + "_venc").c_str(), vs, nullptr);
	obs_data_release(vs);
	if (!chain_.venc) {
		fail(mtext("Error.EncoderFail").arg(QString::fromStdString(cfg.encoder_id)), QString());
		return;
	}
	obs_encoder_set_video(chain_.venc, chain_.video);

	// 5. audio encoder on the selected mixer track (FR-4.2)
	obs_data_t *as = obs_data_create();
	obs_data_set_int(as, "bitrate", cfg.audio_bitrate);
	chain_.aenc = obs_audio_encoder_create("ffmpeg_aac", (base + "_aenc").c_str(), as,
					       (size_t)(cfg.audio_track - 1), nullptr);
	obs_data_release(as);
	if (!chain_.aenc) {
		fail(mtext("Error.EncoderFail").arg(QStringLiteral("ffmpeg_aac")), QString());
		return;
	}
	obs_encoder_set_audio(chain_.aenc, obs_get_audio());

	// 6. service + output
	obs_data_t *ss = obs_data_create();
	obs_data_set_string(ss, "server", cfg.server.c_str());
	obs_data_set_string(ss, "key", raw_key.c_str());
	obs_data_set_bool(ss, "use_auth", false);
	chain_.service = obs_service_create("rtmp_custom", (base + "_service").c_str(), ss, nullptr);
	obs_data_release(ss);
	wipe_key();
	if (!chain_.service) {
		fail(mtext("Error.ServiceFail"), QString());
		return;
	}

	chain_.output = obs_output_create("rtmp_output", (base + "_output").c_str(), nullptr, nullptr);
	if (!chain_.output) {
		fail(mtext("Error.OutputFail"), QString());
		return;
	}

	// FR-5.4 automatic reconnect
	obs_output_set_reconnect_settings(chain_.output, 25, 2);
	obs_output_set_video_encoder(chain_.output, chain_.venc);
	obs_output_set_audio_encoder(chain_.output, chain_.aenc, 0);
	obs_output_set_service(chain_.output, chain_.service);

	// 7. signals, then start
	connectOutputSignals();

	if (!obs_output_start(chain_.output)) {
		const char *err = obs_output_get_last_error(chain_.output);
		fail(mtext("Error.StartFail"), err ? QString::fromUtf8(err) : QString());
		return;
	}

	QMetaObject::invokeMethod(this, "onStartSucceeded", Qt::QueuedConnection, Q_ARG(quint64, gen));
}

void VirtualOutput::stop()
{
	if (starting_) {
		// chain is still being built; stop as soon as it is up
		pending_stop_ = true;
		return;
	}

	if (!isActive())
		return;

	// Short critical section: only take a reference. The stop itself runs
	// on the pool without the mutex — for an output that is still
	// connecting, rtmp-stream joins its connect thread, which can take the
	// whole TCP/TLS timeout. Holding the mutex during that froze the UI
	// (every timer/scene-list handler that touched the chain waited).
	obs_output_t *ref = nullptr;
	{
		std::lock_guard<std::mutex> lock(*chain_mutex_);
		if (chain_.output)
			ref = obs_output_get_ref(chain_.output);
	}
	if (!ref) {
		releaseSceneWeak();
		setState(State::Idle);
		return;
	}

	obs_log(LOG_INFO, "output '%s': stopping", cfg_.name.c_str());

	// The extra reference keeps the output alive even if onStopped()
	// releases the chain while this task is still running.
	worker_pool()->start([ref]() {
		if (obs_output_active(ref)) {
			obs_output_stop(ref);
		} else {
			// still connecting: obs_output_stop() is a no-op before
			// data capture begins, so force it — this interrupts the
			// connect and still emits the "stop" signal
			obs_output_force_stop(ref);
		}
		obs_output_release(ref);
	});
	// state transition happens in onStopped() via the "stop" signal
}

void VirtualOutput::hardShutdown(bool async)
{
	// Cancel queued-but-not-yet-run tasks. A start task that is already
	// running holds the mutex until its (bounded) build is done.
	generation_->fetch_add(1);

	Chain chain;
	{
		std::lock_guard<std::mutex> lock(*chain_mutex_);
		chain = detachChainLocked(); // no callback can reach `this` now
	}
	starting_ = false;
	pending_stop_ = false;
	releaseSceneWeak();
	bytes_cache_ = 0;
	state_ = State::Idle;

	if (chain.empty())
		return;

	if (async) {
		// The scene collection is being unloaded on this thread right
		// now: drop our references into its scene graph synchronously,
		// so no zombie scene keeps rendering. The output keeps running
		// on an empty view until the pool force-stops and frees it.
		if (chain.scene && chain.scene_active)
			obs_source_dec_active(chain.scene);
		chain.scene_active = false;
		if (chain.view)
			obs_view_set_source(chain.view, 0, nullptr);
		if (chain.scene) {
			obs_source_release(chain.scene);
			chain.scene = nullptr;
		}
		destroyChainAsync(chain, true);
	} else {
		// exit path: force-stop (no flush wait — the send thread
		// could otherwise drain for up to the shutdown timeout) and
		// free everything before libobs goes away (T-22)
		destroyChain(chain, true);
	}
}

void VirtualOutput::hardStop(bool async)
{
	bool was_visible = state_ != State::Idle;
	hardShutdown(async);
	if (was_visible)
		setState(State::Idle);
}

VirtualOutput::Chain VirtualOutput::detachChainLocked()
{
	disconnectOutputSignals(chain_);
	Chain chain = chain_;
	chain_ = Chain{};
	return chain;
}

// FR-5.5 order. Touches no member of any VirtualOutput.
void VirtualOutput::destroyChain(Chain &c, bool force_stop)
{
	if (c.output) {
		if (force_stop)
			obs_output_force_stop(c.output);
		obs_output_release(c.output);
	}
	if (c.service)
		obs_service_release(c.service);
	if (c.venc)
		obs_encoder_release(c.venc);
	if (c.aenc)
		obs_encoder_release(c.aenc);
	if (c.scene && c.scene_active)
		obs_source_dec_active(c.scene);
	if (c.view) {
		if (c.video)
			obs_view_remove(c.view);
		obs_view_set_source(c.view, 0, nullptr);
		obs_view_destroy(c.view);
	}
	if (c.scene)
		obs_source_release(c.scene);
	c = Chain{};
}

// Releasing a just-stopped output waits for its end-of-capture thread and
// encoder flush (obs_output_destroy), and encoder teardown may wait for the
// graphics thread: none of that belongs on the UI thread.
void VirtualOutput::destroyChainAsync(Chain chain, bool force_stop)
{
	if (chain.empty())
		return;
	worker_pool()->start([chain, force_stop]() mutable { destroyChain(chain, force_stop); });
}

void VirtualOutput::connectOutputSignals()
{
	if (!chain_.output || chain_.signals_connected)
		return;
	signal_handler_t *sh = obs_output_get_signal_handler(chain_.output);
	signal_handler_connect(sh, "start", sig_start, this);
	signal_handler_connect(sh, "stop", sig_stop, this);
	signal_handler_connect(sh, "reconnect", sig_reconnect, this);
	signal_handler_connect(sh, "reconnect_success", sig_reconnect_success, this);
	chain_.signals_connected = true;
}

void VirtualOutput::disconnectOutputSignals(Chain &c)
{
	if (!c.output || !c.signals_connected)
		return;
	// waits for a callback that is running right now to return, so once
	// this returns no callback can touch `this` any more
	signal_handler_t *sh = obs_output_get_signal_handler(c.output);
	signal_handler_disconnect(sh, "start", sig_start, this);
	signal_handler_disconnect(sh, "stop", sig_stop, this);
	signal_handler_disconnect(sh, "reconnect", sig_reconnect, this);
	signal_handler_disconnect(sh, "reconnect_success", sig_reconnect_success, this);
	c.signals_connected = false;
}

/* ---- OBS signal callbacks: arbitrary threads, marshal to UI (NFR-2) ----
 * Each continuation carries the generation current at emission time, so a
 * stale event (e.g. a second "stop" queued for a chain that was already torn
 * down and restarted) can never act on a newer chain. */

void VirtualOutput::sig_start(void *data, calldata_t *)
{
	auto *self = static_cast<VirtualOutput *>(data);
	QMetaObject::invokeMethod(self, "onLive", Qt::QueuedConnection, Q_ARG(quint64, self->generation_->load()));
}

void VirtualOutput::sig_stop(void *data, calldata_t *cd)
{
	auto *self = static_cast<VirtualOutput *>(data);
	int code = (int)calldata_int(cd, "code");
	auto *output = (obs_output_t *)calldata_ptr(cd, "output");
	const char *err = output ? obs_output_get_last_error(output) : nullptr;
	QMetaObject::invokeMethod(self, "onStopped", Qt::QueuedConnection, Q_ARG(int, code),
				  Q_ARG(QString, err ? QString::fromUtf8(err) : QString()),
				  Q_ARG(quint64, self->generation_->load()));
}

void VirtualOutput::sig_reconnect(void *data, calldata_t *)
{
	auto *self = static_cast<VirtualOutput *>(data);
	QMetaObject::invokeMethod(self, "onReconnecting", Qt::QueuedConnection,
				  Q_ARG(quint64, self->generation_->load()));
}

void VirtualOutput::sig_reconnect_success(void *data, calldata_t *)
{
	auto *self = static_cast<VirtualOutput *>(data);
	QMetaObject::invokeMethod(self, "onReconnected", Qt::QueuedConnection,
				  Q_ARG(quint64, self->generation_->load()));
}

/* ---------------- UI-thread continuations ---------------- */

void VirtualOutput::onStartFailed(const QString &message, const QString &detail, quint64 gen)
{
	if (gen != generation_->load())
		return; // cancelled by hardShutdown()
	starting_ = false;
	pending_stop_ = false;
	releaseSceneWeak();
	reportError(message, detail, QStringLiteral("building the output chain (view/encoders/service/output)"), 0,
		    QStringLiteral("The stream could not be set up. Common causes: the selected encoder is not "
				   "available on this PC (GPU/driver), the hardware encoder session limit is "
				   "reached, or the server URL is not rtmp:// / rtmps://. Try x264 under Advanced "
				   "and check the OBS log."));
}

void VirtualOutput::onStartSucceeded(quint64 gen)
{
	if (gen != generation_->load())
		return;
	starting_ = false;
	if (pending_stop_) {
		pending_stop_ = false;
		stop();
	}
}

void VirtualOutput::onLive(quint64 gen)
{
	if (gen != generation_->load())
		return;
	if (state_ == State::Connecting || state_ == State::Reconnecting) {
		obs_log(LOG_INFO, "output '%s': live", cfg_.name.c_str());
		if (!live_clock_.isValid())
			live_clock_.start();
		setState(State::Live);
	}
}

static QString stop_code_message(int code)
{
	switch (code) {
	case OBS_OUTPUT_BAD_PATH:
		return mtext("Error.InvalidKeyOrServer");
	case OBS_OUTPUT_CONNECT_FAILED:
		return mtext("Error.ConnectFailed");
	case OBS_OUTPUT_INVALID_STREAM:
		return mtext("Error.InvalidKeyOrServer");
	case OBS_OUTPUT_DISCONNECTED:
		return mtext("Error.Disconnected");
	case OBS_OUTPUT_UNSUPPORTED:
		return mtext("Error.Unsupported");
	case OBS_OUTPUT_NO_SPACE:
		return mtext("Error.NoSpace");
	case OBS_OUTPUT_ENCODE_ERROR:
		return mtext("Error.EncodeError");
	default:
		return mtext("Error.Generic");
	}
}

void VirtualOutput::onStopped(int code, const QString &detail, quint64 gen)
{
	if (gen != generation_->load())
		return;

	Chain chain;
	{
		// short: a start task can only hold the mutex here for the
		// last few instructions after obs_output_start()
		std::lock_guard<std::mutex> lock(*chain_mutex_);
		chain = detachChainLocked();
	}
	if (chain.empty())
		return; // duplicate "stop" for a chain already torn down

	// off the UI thread: releasing the output waits for its encoders to
	// flush, which used to stall OBS on every Stop
	destroyChainAsync(chain, false);

	starting_ = false;
	pending_stop_ = false;
	releaseSceneWeak();
	bytes_cache_ = 0;

	if (code == OBS_OUTPUT_SUCCESS) {
		obs_log(LOG_INFO, "output '%s': stopped", cfg_.name.c_str());
		setState(State::Idle);
	} else {
		QString stage;
		if (state_ == State::Connecting && !live_clock_.isValid())
			stage = QStringLiteral("connecting to the server (never went live)");
		else if (state_ == State::Reconnecting)
			stage = QStringLiteral("reconnecting after a connection loss");
		else
			stage = QStringLiteral("during the live stream");
		reportError(stop_code_message(code), detail, stage, code, stop_code_hint(code));
	}
}

void VirtualOutput::onReconnecting(quint64 gen)
{
	if (gen != generation_->load())
		return;
	if (isActive()) {
		reconnects_++;
		obs_log(LOG_WARNING, "output '%s': connection lost, reconnect attempt %d", cfg_.name.c_str(),
			reconnects_);
		setState(State::Reconnecting);
	}
}

void VirtualOutput::onReconnected(quint64 gen)
{
	if (gen != generation_->load())
		return;
	if (isActive()) {
		obs_log(LOG_INFO, "output '%s': reconnected", cfg_.name.c_str());
		setState(State::Live);
	}
}

/* ---------------- error reporting ---------------- */

void VirtualOutput::reportError(const QString &summary, const QString &detail, const QString &stage, int code,
				const QString &hint)
{
	obs_log(LOG_ERROR, "output '%s': ERROR while %s: %s%s%s%s", cfg_.name.c_str(), stage.toUtf8().constData(),
		summary.toUtf8().constData(), code ? " [" : "", code ? code_name(code).toUtf8().constData() : "",
		code ? "]" : "");
	if (!detail.isEmpty())
		obs_log(LOG_ERROR, "output '%s':   detail: %s", cfg_.name.c_str(), detail.toUtf8().constData());

	last_error_report_ = buildReport(summary, detail, stage, code, hint);

	QString msg = summary;
	if (!detail.isEmpty())
		msg += QStringLiteral("\n") + detail;
	setState(State::Error, msg);
	emit errorReported(summary, last_error_report_);
}

QString VirtualOutput::buildReport(const QString &summary, const QString &detail, const QString &stage, int code,
				   const QString &hint) const
{
	QString r;
	auto line = [&r](const char *label, const QString &value) {
		r += QStringLiteral("%1 %2\n").arg(QString::fromLatin1(label).leftJustified(14), value);
	};

	r += QStringLiteral("Multi-Scene Stream - error report\n");
	r += QStringLiteral("==================================\n");
	line("Time:", QDateTime::currentDateTime().toString(Qt::ISODateWithMs));
	line("Plugin:", QStringLiteral("%1 %2").arg(QString::fromUtf8(PLUGIN_NAME), QString::fromUtf8(PLUGIN_VERSION)));
	line("OBS:", QString::fromUtf8(obs_get_version_string()));
	r += QLatin1Char('\n');

	line("Output:", QString::fromStdString(cfg_.name));
	line("Scene:", QString::fromStdString(cfg_.scene_name));
	line("Server:", safe_server(cfg_.server) + QStringLiteral("   (stream key not included)"));
	line("Encoder:",
	     QStringLiteral("%1, %2 kbps CBR").arg(QString::fromStdString(cfg_.encoder_id)).arg(cfg_.video_bitrate));
	line("Audio:", QStringLiteral("mixer track %1, AAC %2 kbps").arg(cfg_.audio_track).arg(cfg_.audio_bitrate));

	obs_video_info ovi;
	if (obs_get_video_info(&ovi)) {
		int out_w = cfg_.out_width > 0 ? cfg_.out_width : (int)ovi.base_width;
		int out_h = cfg_.out_height > 0 ? cfg_.out_height : (int)ovi.base_height;
		double fps = ovi.fps_den ? (double)ovi.fps_num / ovi.fps_den : 0.0;
		line("Video:", QStringLiteral("canvas %1x%2 -> stream %3x%4 @ %5 fps")
				       .arg(ovi.base_width)
				       .arg(ovi.base_height)
				       .arg(out_w)
				       .arg(out_h)
				       .arg(fps, 0, 'f', 2));
	}
	r += QLatin1Char('\n');

	line("Stage:", stage);
	line("State before:", QString::fromLatin1(state_name(state_)));
	line("Error:", summary);
	if (code)
		line("OBS code:", code_name(code));
	if (!detail.isEmpty())
		line("OBS detail:", detail);
	if (live_clock_.isValid()) {
		qint64 secs = live_clock_.elapsed() / 1000;
		line("Was live for:", QStringLiteral("%1:%2:%3")
					      .arg(secs / 3600, 2, 10, QLatin1Char('0'))
					      .arg((secs / 60) % 60, 2, 10, QLatin1Char('0'))
					      .arg(secs % 60, 2, 10, QLatin1Char('0')));
	}
	line("Reconnects:", QString::number(reconnects_));
	r += QLatin1Char('\n');

	r += QStringLiteral("What to check:\n  %1\n\n").arg(hint);

	r += QStringLiteral("Recent plugin log:\n");
	for (const std::string &l : mss_log::recent(40))
		r += QStringLiteral("  ") + QString::fromStdString(l) + QLatin1Char('\n');
	r += QLatin1Char('\n');
	line("Plugin log:", QString::fromStdString(mss_log::filePath()));
	line("OBS log:", QStringLiteral("Help > Log Files > Show Log Files"));
	return r;
}
