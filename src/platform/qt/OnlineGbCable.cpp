/* SPDX-License-Identifier: MPL-2.0
 * Online-only GB/CGB cable. The private room owns clock arbitration and the
 * two pending SB registers, as the unchanged local GBSIOLockstep does. Every
 * endpoint runs only its own core; mGBA's existing bit shifter raises the IRQ.
 */
#include "OnlineGbCable.h"
#include "CoreController.h"
#include <QElapsedTimer>
#include <QTimer>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <mgba/core/thread.h>
#include <mgba/internal/gb/gb.h>
#include <mgba/internal/gb/io.h>
#include <mgba/internal/gb/sio.h>
#include <mutex>
#include <thread>
namespace QGBA {
namespace {
bool integer(QJsonValue v, unsigned max) {
	double n = v.toDouble(-1);
	return v.isDouble() && std::isfinite(n) && n >= 0 && n <= max && n == std::floor(n);
}
bool period(QJsonValue v) {
	int n = v.toInt();
	return integer(v, 1024) && (n == 16 || n == 32 || n == 512 || n == 1024);
}
bool clockValue(QJsonValue v) {
	double n = v.toDouble(-1);
	return v.isDouble() && std::isfinite(n) && n >= 0 && n <= 9007199254740991.0 && n == std::floor(n);
}
}
void GbCableMedium::membership(unsigned mask) {
	unsigned lost = m_members & ~mask;
	m_members = mask;
	if (lost) {
		m_current = 0;
		m_acks = 0;
		m_ready = 0;
		m_lastMaster = 2;
		for (unsigned i = 0; i < 2; ++i) {
			m_pending[i] = false;
			if (!(mask & (1U << i))) {
				m_sb[i] = 255;
				m_sc[i] = 0;
				m_ids[i] = 0;
			}
		}
	}
}
void GbCableMedium::start(unsigned master) {
	if (m_current || !(m_sc[master] & 1) || !(m_sc[master] & 128))
		return;
	if (++m_next > 0x7fffffff)
		return;
	m_current = m_next;
	m_acks = 0;
	m_ready = 0;
	m_master = master;
	for (unsigned i = 0; i < 2; ++i) {
		m_consumed[i] = m_ids[i];
		m_pending[i] = false;
	}
	quint64 delta = m_times[master] - m_ackTimes[master];
	bool anchor = !m_wireEnd || master != m_lastMaster || delta > 561792;
	if (anchor) {
		m_masterLocalEpoch = m_times[master];
		m_masterWireEpoch = m_wireEnd;
	}
	m_lastMaster = master;
	m_wireStart = std::max(m_wireEnd, m_masterWireEpoch + m_times[master] - m_masterLocalEpoch);
	m_wireEnd = m_wireStart + 8 * m_period[master];
	// Like TRANSFER_STARTING in the local driver, let both CPUs reach the
	// clock boundary before latching the two registers. Network arrival order
	// must not choose a stale SB value from the preceding byte.
	QJsonObject o { { "op", "clock" },
		            { "id", int(m_current) },
		            { "master", int(master) },
		            { "period", int(m_period[master]) },
		            { "wire", double(m_wireStart) },
		            { "anchor", anchor } };
	for (unsigned i = 0; i < 2; ++i)
		if (m_members & (1U << i))
			emit packet(i, o);
}
bool GbCableMedium::receive(unsigned seat, const QJsonObject& o) {
	if (seat > 1 || !OnlineGbCable::validPacket(o))
		return false;
	auto op = o["op"].toString();
	unsigned id = unsigned(o["id"].toInt());
	if (op == "sb") {
		m_sb[seat] = unsigned(o["value"].toInt());
		return true;
	}
	if (op == "ready") {
		if (id != m_current || (m_ready & (1U << seat)))
			return false;
		m_sb[seat] = unsigned(o["value"].toInt());
		m_ready |= 1U << seat;
		if (m_ready == m_members) {
			QJsonObject byte { { "op", "byte" },
				               { "id", int(m_current) },
				               { "master", int(m_master) },
				               { "a", int(m_sb[0]) },
				               { "b", int(m_sb[1]) },
				               { "period", int(m_period[m_master]) },
				               { "wire", double(m_wireStart) },
				               { "anchor", false } };
			for (unsigned i = 0; i < 2; ++i)
				if (m_members & (1U << i))
					emit packet(i, byte);
		}
		return true;
	}
	if (op == "sc") {
		if (id <= m_ids[seat] || quint64(o["time"].toDouble()) < m_ackTimes[seat])
			return false;
		m_times[seat] = quint64(o["time"].toDouble());
		m_ids[seat] = id;
		m_sc[seat] = unsigned(o["value"].toInt());
		m_period[seat] = unsigned(o["period"].toInt());
		if (m_current) {
			// A second clock start before this endpoint has completed the byte is
			// contention for the current clock, as in masterClaimed; it is not a
			// request for a second transfer. Starts after completion are retained.
			if (!(m_acks & (1U << seat)))
				m_consumed[seat] = id;
			else
				m_pending[seat] = (m_sc[seat] & 129) == 129;
		} else if ((m_sc[seat] & 129) == 129)
			start(seat);
		return true;
	}
	if (op != "ack" || id != m_current || m_ready != m_members || (m_acks & (1U << seat)))
		return false;
	m_ackTimes[seat] = quint64(o["time"].toDouble());
	m_acks |= 1U << seat;
	if (m_acks == m_members) {
		m_current = 0;
		for (unsigned i = 0; i < 2; ++i)
			if (m_ids[i] == m_consumed[i])
				m_sc[i] &= ~128U;
		for (unsigned i = 0; i < 2; ++i)
			if (m_pending[i]) {
				start(i);
				break;
			}
	}
	return true;
}
struct OnlineGbCable::Impl : GBSIODriver {
	OnlineGbCable* q;
	CoreController* controller;
	unsigned seat;
	QString session;
	mTimingEvent tick {};
	QTimer watchdog;
	QElapsedTimer clock;
	std::mutex mutex;
	std::deque<QJsonObject> inbox;
	std::atomic<bool> attached { false }, stopped { false }, faulted { false }, waiting { false };
	std::atomic<unsigned> members { 0 }, completes { 0 }, received { 0 }, highWater { 0 };
	std::atomic<qint64> waitSince { 0 }, waitTotal { 0 }, waitMax { 0 };
	unsigned nextId = 0, lastByte = 0, activeByte = 0;
	uint8_t outputSB = 255;
	bool localActive = false, externalReleased = false;
	std::atomic<bool> internal { false }, prepared { false }, busSlave { false };
	QJsonObject pendingByte;
	unsigned preparedByte = 0;
	quint64 targetTime = 0, lastAckTime = 0, lastWireEnd = 0, activeWireEnd = 0;
	quint64 localEpoch=0, wireEpoch=0, dropAt=0, rearmUntil=0;
	unsigned pendingDrop=0;
	bool hasClock = false, catchingUp = false, priorAudio = false, priorVideo = false;
	void (*priorFrame)(mCoreThread*) = nullptr;
	std::chrono::steady_clock::time_point deadline {};
	bool clockStarted = false;
	std::atomic<bool> unlimited { false };
	static void frame(mCoreThread* thread) {
		auto* self = static_cast<Impl*>(static_cast<GB*>(thread->core->board)->sio.driver);
		if (self->priorFrame)
			self->priorFrame(thread);
		thread->impl->sync.audioWait = false;
		thread->impl->sync.videoFrameWait = false;
		if (self->catchingUp || self->unlimited || self->stopped) {
			self->clockStarted = false;
			return;
		}
		double fps = thread->impl->sync.fpsTarget;
		if (!std::isfinite(fps) || fps <= 0)
			return;
		auto now = std::chrono::steady_clock::now();
		if (!self->clockStarted || now - self->deadline > std::chrono::milliseconds(100)) {
			self->deadline = now;
			self->clockStarted = true;
		}
		self->deadline +=
		    std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1 / fps));
		std::this_thread::sleep_until(self->deadline);
	}
	// mTimingGlobalTime is debugger-only in this build. Extend the always-live
	// 32-bit hardware timer here, including its wrap, without changing GB core.
	quint64 extendedTime = 0;
	quint32 lastTime = 0;
	quint64 now() {
		quint32 raw = quint32(mTimingCurrentTime(&p->p->timing));
		extendedTime += quint32(raw - lastTime);
		lastTime = raw;
		return extendedTime;
	}
	void catchUp(bool enabled) { catchingUp = enabled; }
	void acknowledge(unsigned id) {
		lastAckTime = now();
		lastWireEnd = activeWireEnd;
		hasClock = true;
		send({ { "op", "ack" }, { "id", int(id) }, { "time", double(lastAckTime) } });
		if (busSlave) {
			mTimingDeschedule(&p->p->timing, &tick);
			mTimingSchedule(&p->p->timing, &tick, 0);
		}
	}
	void (*bitEvent)(mTiming*, void*, uint32_t) = nullptr;
	FILE* trace = nullptr;
	unsigned traceCount = 0;
	unsigned polls = 0;
	Impl(OnlineGbCable* parent, CoreController* c, unsigned s, const QString& id)
	    : q(parent)
	    , controller(c)
	    , seat(s)
	    , session(id) {
		p = nullptr;
		clock.start();
		init = [](GBSIODriver* d) { return static_cast<Impl*>(d)->attach(); };
		deinit = [](GBSIODriver* d) { static_cast<Impl*>(d)->detach(); };
		writeSB = [](GBSIODriver* d, uint8_t value) {
			auto* self = static_cast<Impl*>(d);
			self->outputSB = value;
			self->log("sb", value);
			self->send({ { "op", "sb" }, { "id", int(self->nextId + 1) }, { "value", value } });
		};
		writeSC = [](GBSIODriver* d, uint8_t value) {
			static_cast<Impl*>(d)->arm(value);
			return value;
		};
		tick.context = this;
		tick.name = "Online GB cable";
		tick.priority = 0x80;
		tick.callback = [](mTiming* t, void* c, uint32_t late) { static_cast<Impl*>(c)->poll(t, late); };
		watchdog.setTimerType(Qt::PreciseTimer);
		watchdog.setInterval(5);
		QObject::connect(&watchdog, &QTimer::timeout, q, [this]() {
			if (!waiting)
				return;
			auto elapsed = clock.elapsed() - waitSince.load();
			if (!prepared && (busSlave || !internal)) {
				if (elapsed > 100)
					wake();
			} else if (elapsed > 5000)
				error(tr("GB cable timed out waiting for the other game"));
		});
		watchdog.start();
		QObject::connect(c, &CoreController::fastForwardChanged, q, [this](bool enabled) {
			CoreController::Interrupter held(controller);
			auto& sync = controller->thread()->impl->sync;
			priorAudio = sync.audioWait;
			priorVideo = sync.videoFrameWait;
			unlimited = (enabled && !sync.audioWait && !sync.videoFrameWait) ||
			    (!controller->audioSync() && !controller->videoSync());
			sync.audioWait = false;
			sync.videoFrameWait = false;
		});
	}
	void log(const char* op, unsigned value) {
		if (trace && traceCount++ < 200000) {
			std::fprintf(trace, "ms=%lld tick=%u frame=%u op=%s value=%x local=%u internal=%u active=%u last=%u\n",
			             clock.elapsed(), uint32_t(mTimingCurrentTime(&p->p->timing)), p->p->video.frameCounter, op,
			             value, unsigned(localActive), unsigned(internal.load()), activeByte, lastByte);
			std::fflush(trace);
		}
	}
	void wake() {
		if (attached && controller->thread()->impl)
			mCoreThreadStopWaiting(controller->thread());
	}
	void error(const QString& reason) {
		if (faulted.exchange(true))
			return;
		wake();
		QMetaObject::invokeMethod(q, [parent = q, reason]() { emit parent->failed(reason); }, Qt::QueuedConnection);
	}
	void send(QJsonObject o) {
		if (stopped || faulted)
			return;
		o["session"] = session;
		emit q->packet(o);
	}
	bool attach() {
		if (!p || !p->p)
			return false;
		attached = true;
		lastTime = quint32(mTimingCurrentTime(&p->p->timing));
		extendedTime = 0;
		priorAudio = controller->thread()->impl->sync.audioWait;
		priorVideo = controller->thread()->impl->sync.videoFrameWait;
		unlimited = (controller->isFastForwarding() && !priorAudio && !priorVideo) ||
		    (!controller->audioSync() && !controller->videoSync());
		priorFrame = controller->thread()->frameCallback;
		controller->thread()->frameCallback = frame;
		controller->thread()->impl->sync.audioWait = false;
		controller->thread()->impl->sync.videoFrameWait = false;
		auto diagnostic = q->property("diagnosticOutput").toString();
		if (!diagnostic.isEmpty())
			trace = std::fopen((diagnostic + "/gb-serial-private.txt").toUtf8().constData(), "w");
		bitEvent = p->event.callback;
		p->event.callback = [](mTiming* t, void* context, uint32_t late) {
			auto* sio = static_cast<GBSIO*>(context);
			auto* self = static_cast<Impl*>(sio->driver);
			self->bitEvent(t, context, late);
			if (self->activeByte && !sio->remainingBits) {
				unsigned id = self->activeByte;
				self->activeByte = 0;
				++self->completes;
				self->log("complete", sio->p->memory.io[GB_REG_SB]);
				self->acknowledge(id);
			}
		};
		mTimingDeschedule(&p->p->timing, &p->event);
		p->remainingBits = 0;
		p->p->memory.io[GB_REG_SC] &= ~128;
		outputSB = p->p->memory.io[GB_REG_SB];
		send({ { "op", "sb" }, { "id", 1 }, { "value", outputSB } });
		mTimingSchedule(&p->p->timing, &tick, 0);
		return true;
	}
	void detach() {
		if (!attached)
			return;
		catchUp(false);
		if (controller->thread()->frameCallback == frame)
			controller->thread()->frameCallback = priorFrame;
		if (controller->isFastForwarding()) {
			controller->thread()->impl->sync.audioWait = priorAudio;
			controller->thread()->impl->sync.videoFrameWait = priorVideo;
		} else
			controller->setSync(true);
		mTimingDeschedule(&p->p->timing, &tick);
		mTimingDeschedule(&p->p->timing, &p->event);
		p->event.callback = bitEvent;
		p->remainingBits = 0;
		p->p->memory.io[GB_REG_SC] &= ~128;
		waiting = false;
		wake();
		attached = false;
		if (trace) {
			std::fclose(trace);
			trace = nullptr;
		}
	}
	void finishWait() {
		if (!waiting.exchange(false))
			return;
		qint64 d = clock.elapsed() - waitSince.load();
		waitTotal += d;
		waitMax = std::max(waitMax.load(), d);
		wake();
	}
	void arm(uint8_t sc) {
		if (stopped || faulted)
			return;
		log("sc", sc);
		finishWait();
		externalReleased = false;
		localActive = sc & 128;
		internal = sc & 1;
		if (++nextId > 0x7fffffff) {
			error(tr("GB cable counter exhausted; reconnect the room"));
			return;
		}
		if (activeByte) {
			unsigned aborted = activeByte;
			log("abort", aborted);
			activeByte = 0;
			acknowledge(aborted);
		}
		// Clock is supplied only by the room's arbitrated transfer. The existing
		// bit engine retains responsibility for timing, SC completion and IRQ.
		mTimingDeschedule(&p->p->timing, &p->event);
		p->remainingBits = 0;
		send({ { "op", "sc" },
		       { "id", int(nextId) },
		       { "value", sc },
		       { "period", p->period * (2 - int(p->p->doubleSpeed)) },
		       { "time", double(now()) } });
		mTimingDeschedule(&p->p->timing, &tick);
		mTimingSchedule(&p->p->timing, &tick, 0);
	}
	void apply(const QJsonObject& o) {
		++received;
		unsigned id = unsigned(o["id"].toInt());
		if (o["op"] == "byte") {
			if (id != preparedByte || !prepared) {
				error(tr("GB byte arrived before clock synchronization"));
				return;
			}
			pendingByte = o;
			targetTime = now();
			prepared = false;
			return;
		}
		if (id <= lastByte) {
			error(tr("Repeated GB cable byte"));
			return;
		}
		lastByte = id;
		busSlave = unsigned(o["master"].toInt()) != seat;
		if (!pendingByte.isEmpty()) {
			error(tr("Overlapping GB cable clocks"));
			return;
		}
		pendingByte = o;
		rearmUntil = 0;
		quint64 wire = quint64(o["wire"].toDouble());
		if(!hasClock || o["anchor"].toBool() || wire < wireEpoch){localEpoch=now();wireEpoch=wire;}
		targetTime = localEpoch + wire-wireEpoch;
		targetTime += unsigned(o["period"].toInt());
		finishWait();
	}
	void deliver() {
		auto o = pendingByte;
		pendingByte = {};
		catchUp(false);
		unsigned id = unsigned(o["id"].toInt());
		if (o["op"] == "clock") {
			preparedByte = id;
			prepared = true;
			log("ready", outputSB);
			// Match GBSIOLockstep::pendingSB: only a CPU SB write changes the
			// outgoing register. The bit shifter changes readable SB to the received
			// byte, which must not replace the cached outgoing byte during catch-up.
			send({ { "op", "ready" }, { "id", int(id) }, { "value", outputSB } });
			return;
		}
		activeWireEnd = quint64(o["wire"].toDouble()) + 8 * unsigned(o["period"].toInt());
		log("byte", unsigned(o[seat ? "a" : "b"].toInt()));
		finishWait();
		externalReleased = false;
		if (!localActive) {
			// A disabled receiver still occupies all eight clock periods.
			pendingDrop=id;dropAt=now()+7*unsigned(o["period"].toInt());
			return;
		}
		localActive = false;
		activeByte = id;
		p->pendingSB = uint8_t(o[seat ? "a" : "b"].toInt());
		p->period = o["period"].toInt() / (2 - int(p->p->doubleSpeed));
		p->remainingBits = 8;
		mTimingDeschedule(&p->p->timing, &p->event);
		mTimingSchedule(&p->p->timing, &p->event, 0);
	}
	void poll(mTiming* t, uint32_t late) {
		if (stopped || faulted)
			return;
		now();
		if (trace && ++polls % 100000 == 0) log("poll", late);
		std::deque<QJsonObject> messages;
		{
			std::lock_guard<std::mutex> l(mutex);
			messages.swap(inbox);
		}
		for (const auto& o : messages)
			apply(o);
		if (!pendingByte.isEmpty()) {
			if (now() >= targetTime) {
				// Completion clears SC before the slave's serial ISR can reload
				// SB and arm its next receive. The network credit gate may park
				// that CPU at the interrupt boundary. Give it bounded CPU time to
				// re-arm before latching the next clock's outgoing byte. Otherwise
				// a burst can repeat stale SB and silently damage a game transfer.
				if (pendingByte["op"] == "clock" && busSlave && completes.load()
				    && !localActive && !externalReleased) {
					if (!rearmUntil) rearmUntil = now() + 140448;
					if (now() < rearmUntil) {
						catchUp(true);
						mTimingDeschedule(t, &tick);
						mTimingSchedule(t, &tick, 256);
						return;
					}
				}
				deliver();
			}
			else {
				catchUp(true);
				mTimingSchedule(t, &tick, int(std::min<quint64>(1024, targetTime - now())));
				return;
			}
		}
		if(pendingDrop){
			if(now()<dropAt){mTimingDeschedule(t,&tick);mTimingSchedule(t,&tick,int(dropAt-now()));return;}
			unsigned id=pendingDrop;pendingDrop=0;acknowledge(id);
		}
		bool creditWait = hasClock && busSlave && !activeByte && !pendingDrop && !externalReleased;
		if (prepared || creditWait || (localActive && (internal || (completes.load() && !externalReleased)))) {
			// Games also leave SC armed while showing menus or saving. A quiet
			// external clock must not stop those game frames indefinitely. Re-anchor
			// its next burst after that idle interval, while retaining the SB latch.
			if (!prepared && (creditWait || !internal) && waiting && clock.elapsed() - waitSince.load() > 100) {
				finishWait();
				externalReleased = true;
				hasClock = false;
			} else {
				std::lock_guard<std::mutex> l(mutex);
				if (inbox.empty()) {
					if (!waiting.exchange(true))
						waitSince = clock.elapsed();
					mCoreThreadWaitFromThread(controller->thread());
					GBInterrupt(p->p);
				}
			}
		}
		// A dropped byte can acknowledge from inside this callback and request an
		// immediate credit check. Never link the same timing event twice.
		mTimingDeschedule(t, &tick);
		// A one-cycle repeated event can trap GBProcessEvents in a HALT
		// M-cycle before it returns to the thread's WAIT/interrupt handler.
		// The ordinary local GB coordinator also uses 512-cycle credit ticks.
		mTimingSchedule(t, &tick, waiting ? OnlineGbCable::WaitPollCycles : std::max(32, 1024 - int(late)));
	}
};
OnlineGbCable::OnlineGbCable(CoreController* c, unsigned seat, const QString& session, QObject* parent)
    : QObject(parent)
    , m(new Impl(this, c, seat, session)) { }
OnlineGbCable::~OnlineGbCable() {
	stop();
}
GBSIODriver* OnlineGbCable::driver() {
	return m.get();
}
void OnlineGbCable::stop() {
	m->stopped = true;
	m->watchdog.stop();
	m->wake();
}
void OnlineGbCable::membership(unsigned mask) {
	m->members = mask;
	if (mask != 3)
		m->wake();
}
bool OnlineGbCable::validPacket(const QJsonObject& o) {
	if (o["session"].toString().size() != 64 || !integer(o["id"], 0x7fffffff) || o["id"].toInt() < 1)
		return false;
	auto op = o["op"].toString();
	if (op == "ack")
		return clockValue(o["time"]);
	if (op == "sb" || op == "ready")
		return integer(o["value"], 255);
	return op == "sc" && integer(o["value"], 255) && period(o["period"]) && clockValue(o["time"]);
}
void OnlineGbCable::receive(const QJsonObject& o) {
	if (m->stopped)
		return;
	const auto op = o["op"].toString();
	if (o["session"].toString() != m->session || (op != "byte" && op != "clock") || !integer(o["id"], 0x7fffffff) ||
	    o["id"].toInt() < 1 || (op == "byte" && (!integer(o["a"], 255) || !integer(o["b"], 255))) ||
	    !integer(o["master"], 1) || !period(o["period"]) || !clockValue(o["wire"]) || !o["anchor"].isBool()) {
		m->error(tr("Invalid GB cable byte"));
		return;
	}
	{
		std::lock_guard<std::mutex> l(m->mutex);
		if (m->inbox.size() >= 256) {
			m->error(tr("GB cable receive queue overflow"));
			return;
		}
		m->inbox.push_back(o);
		m->highWater = std::max(m->highWater.load(), unsigned(m->inbox.size()));
	}
	m->wake();
}
QJsonObject OnlineGbCable::diagnostics() const {
	return { { "running", !m->stopped && !m->faulted },
		     { "emulatedConsoles", 1 },
		     { "seat", int(m->seat) },
		     { "members", int(m->members.load()) },
		     { "bytes", int(m->completes.load()) },
		     { "packetsReceived", int(m->received.load()) },
		     { "queueHighWater", int(m->highWater.load()) },
		     { "waitMs", double(m->waitTotal.load()) },
		     { "maxByteWaitMs", double(m->waitMax.load()) },
		     { "waiting", bool(m->waiting) } };
}
}
