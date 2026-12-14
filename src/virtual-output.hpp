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

#pragma once

#include <QElapsedTimer>
#include <QObject>
#include <QString>

#include <atomic>
#include <memory>
#include <mutex>

#include <obs.h>

#include "config.hpp"

// One user-defined stream: scene -> obs_view -> video mix -> encoders ->
// rtmp_custom service -> rtmp_output. The whole chain is built lazily on
// start() and fully destroyed after stop (OPT-1).
//
// Threading model (NFR-2 / OPT-4): all public methods must be called on the
// Qt UI thread. start()/stop() bodies and chain destruction run on a private
// worker pool; OBS signal callbacks (arbitrary threads) marshal back via
// queued invocations.
//
// Anti-freeze rule: the UI thread must never wait on an OBS call that can
// block (rtmp connect-thread join, encoder flush, output destroy). Such calls
// only ever run on the worker pool, and the UI thread only takes
// chain_mutex_ for short pointer swaps (or try-locks it).
class VirtualOutput : public QObject {
	Q_OBJECT

public:
	enum class State { Idle, Connecting, Live, Reconnecting, Error };
	Q_ENUM(State)

	explicit VirtualOutput(const OutputConfig &cfg, QObject *parent = nullptr);
	~VirtualOutput() override;

	OutputConfig &config() { return cfg_; }
	const OutputConfig &config() const { return cfg_; }
	void setConfig(const OutputConfig &cfg);

	State state() const { return state_; }
	bool isActive() const { return state_ != State::Idle && state_ != State::Error; }
	QString lastError() const { return last_error_; }
	// Full English technical report of the last error (empty if none).
	QString lastErrorReport() const { return last_error_report_; }
	uint64_t totalBytes() const;

	// True if the bound scene currently exists in the scene collection.
	bool sceneExists() const;

	// True if the scene source held by a running chain was deleted from
	// the collection (as opposed to merely renamed).
	bool boundSceneRemoved() const;

	// Follows a rename of the bound scene while streaming: updates
	// cfg_.scene_name from the held source. Returns true if it changed.
	bool syncSceneNameFromSource();

	bool start(); // false when preconditions fail (already active,
		      // missing scene, undecryptable key)
	void stop();

	// Immediate teardown for OBS exit / destruction / scene-collection
	// switches (FR-5.5). Safe to call in any state; does not emit
	// stateChanged. The output is force-stopped (no flush wait).
	// async=false: everything is destroyed before returning (exit path).
	// async=true:  scene references are dropped synchronously, the rest of
	//              the chain (output/encoders/view) is destroyed on the
	//              worker pool so the UI thread does not stall.
	void hardShutdown(bool async = false);

	// hardShutdown + stateChanged(Idle) — for scene-collection switches,
	// where the outputs must be torn down before the sources go away but
	// the cards must still update.
	void hardStop(bool async = false);

	// Blocks until every queued/running background task (start, stop,
	// chain destruction) has finished. Call before libobs shuts down.
	static void waitForBackgroundWork();
	// waitForBackgroundWork() + frees the worker pool (module unload).
	static void releaseBackgroundPool();

signals:
	void stateChanged(VirtualOutput::State state, const QString &message);
	// Emitted right after an Error state change, with a detailed,
	// copyable report (output, scene, server host, encoder, OBS code, hint,
	// recent plugin log). Never contains the stream key.
	void errorReported(const QString &summary, const QString &report);

private:
	// Everything one running stream owns, in creation order.
	struct Chain {
		obs_source_t *scene = nullptr;
		obs_view_t *view = nullptr;
		video_t *video = nullptr; // owned by view
		obs_encoder_t *venc = nullptr;
		obs_encoder_t *aenc = nullptr;
		obs_service_t *service = nullptr;
		obs_output_t *output = nullptr;
		bool signals_connected = false;
		bool scene_active = false; // holds an obs_source_inc_active() ref

		bool empty() const { return !scene && !view && !venc && !aenc && !service && !output; }
	};

	void buildAndStartWorker(const OutputConfig &cfg, obs_source_t *scene, std::string raw_key, quint64 gen);
	Q_INVOKABLE void onStartFailed(const QString &message, const QString &detail, quint64 gen);
	Q_INVOKABLE void onStartSucceeded(quint64 gen);
	Q_INVOKABLE void onLive(quint64 gen);
	Q_INVOKABLE void onStopped(int code, const QString &detail, quint64 gen);
	Q_INVOKABLE void onReconnecting(quint64 gen);
	Q_INVOKABLE void onReconnected(quint64 gen);

	void setState(State state, const QString &message = QString());
	// Logs the error, builds the report, enters State::Error and emits
	// errorReported(). `code` is an OBS_OUTPUT_* stop code or 0 if none.
	void reportError(const QString &summary, const QString &detail, const QString &stage, int code,
			 const QString &hint);
	QString buildReport(const QString &summary, const QString &detail, const QString &stage, int code,
			    const QString &hint) const;
	// Takes the chain out of chain_ and disconnects its signals so no
	// callback can reach `this` any more. Requires chain_mutex_ held.
	Chain detachChainLocked();
	// Strict reverse-order cleanup (FR-5.5). Touches no member, so it can
	// run on any thread, also after `this` is gone. May block.
	static void destroyChain(Chain &chain, bool force_stop);
	static void destroyChainAsync(Chain chain, bool force_stop);
	void connectOutputSignals();
	void disconnectOutputSignals(Chain &chain);
	void releaseSceneWeak();

	static void sig_start(void *data, calldata_t *cd);
	static void sig_stop(void *data, calldata_t *cd);
	static void sig_reconnect(void *data, calldata_t *cd);
	static void sig_reconnect_success(void *data, calldata_t *cd);

	OutputConfig cfg_;
	State state_ = State::Idle;
	QString last_error_;
	QString last_error_report_;
	QElapsedTimer live_clock_; // valid while/after the current chain was live
	int reconnects_ = 0;       // reconnect attempts of the current chain
	bool pending_stop_ = false;
	bool starting_ = false;

	// UI-thread-only weak reference to the bound scene of the running
	// chain: lets the scene-list handler detect delete/rename without
	// touching chain_mutex_ (which a starting worker may hold).
	obs_weak_source_t *scene_weak_ = nullptr;
	// last value read by totalBytes(); returned when the chain is busy
	mutable uint64_t bytes_cache_ = 0;

	// Shared with queued pool tasks: a task locks the mutex, then checks
	// that generation_ still matches the value captured when it was
	// posted. hardShutdown()/start() bump the generation, so a stale
	// queued task returns without touching this object — closing the
	// window where a task could run after teardown or destruction.
	std::shared_ptr<std::mutex> chain_mutex_ = std::make_shared<std::mutex>();
	std::shared_ptr<std::atomic<uint64_t>> generation_ = std::make_shared<std::atomic<uint64_t>>(0);

	Chain chain_; // guarded by chain_mutex_
};
