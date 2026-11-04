/* SPDX-License-Identifier: MPL-2.0
 * Online-only replicated linked machines. No socket operation is part of a
 * serial transfer. The ordinary solo and local multiplayer drivers are reused
 * without modifications. Cooperative scheduling follows the public mGBA Wi-Fi
 * Link design. Two local GBs reuse the original GB cable when both players
 * have the same ROM. Different versions use the separate serial transport.
 */
#include "OnlineGbReplica.h"
#include "CoreController.h"
#include "MultiplayerController.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QPointer>
#include <QTimer>
#include <QtEndian>
#include <mgba/gb/core.h>
#include <mgba/internal/gb/gb.h>
#include <mgba/internal/gb/io.h>
#include <mgba/internal/gb/serialize.h>
#include <mgba/internal/gb/sio/lockstep.h>

#include <mgba-util/audio-buffer.h>
#include <mgba-util/vfs.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <map>
#include <mutex>
#include <thread>

namespace QGBA {
namespace {
constexpr unsigned MaxPlayers = 2;
constexpr unsigned MaxBlob = 2 * 1024 * 1024;
constexpr unsigned Chunk = 3072;
constexpr unsigned VerifyInterval = 120;
constexpr const char* RuntimeAbi = "qt-gb-local-link-inputs-20261101-1";
QByteArray digest(const QByteArray& bytes) { return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256); }
bool integer(QJsonValue v, quint32& out, quint32 maximum = 0x7FFFFFFF) {
	double n = v.toDouble(-1);
	if (!v.isDouble() || !std::isfinite(n) || n < 0 || n > maximum || n != std::floor(n)) return false;
	out = quint32(n); return true;
}
bool validModel(quint32 model) {
	return model <= 0xC0 && model % 0x20 == 0;
}
bool hash32(QJsonValue value, QByteArray& decoded) {
	if (!value.isString()) return false;
	auto text = value.toString().toLatin1();
	if (text.size() != 64) return false;
	for (char c : text) if (!QByteArray("0123456789abcdef").contains(c)) return false;
	decoded = QByteArray::fromHex(text);
	return decoded.size() == 32;
}
QByteArray romHash(mCore* core) {
	auto* gb = static_cast<GB*>(core->board);
	return QCryptographicHash::hash(QByteArrayView(reinterpret_cast<const char*>(gb->memory.rom), core->romSize(core)), QCryptographicHash::Sha256);
}
QByteArray saveBytes(mCore* core) {
	void* p = nullptr; auto size = core->savedataClone(core, &p);
	QByteArray result(static_cast<const char*>(p), qsizetype(size)); free(p); return result;
}
QByteArray stateBytes(mCore* core) {
	QByteArray state(qsizetype(core->stateSize(core)), '\0');
	if (!core->saveState(core, state.data())) state.clear();
	return state;
}
bool restoreReplica(mCore* core, const QByteArray& bytes) {
 return bytes.size()==qsizetype(core->stateSize(core)) && core->loadState(core,bytes.constData());
}

}

struct OnlineGbReplica::Impl {
	OnlineGbReplica* q;
	MultiplayerController* owner;
	QTimer timer;
	QElapsedTimer clock;
	QString session;
 QByteArray ownRom;QString peerRom;bool helloSent=false, negotiated=false;
	QString diagnosticPath;
	unsigned slot = 0, people = 0, participants = 2, delay = 4, membershipEpoch = 0;
	unsigned probeReplies = 0, probeSent = 0, maxRttMs = 0;
	bool gameReady = false;
	struct PeerState {
		bool gameReady = false, ready = false, finished = false;
		unsigned readyDelay = 0, nextInput = 0, incomingSize = 0;
		quint32 hashFrame = 0;
		QJsonObject info;
		QByteArray incoming, incomingDigest, hash;
	} peers[MaxPlayers];
	template<typename Predicate> bool allOthers(Predicate predicate) const {
		for (unsigned i = 0; i < participants; ++i) if (i != slot && !predicate(peers[i])) return false;
		return true;
	}
	qint64 firstGameAt = -1, calibrationAt = -1, preparedAt = -1;
	quint64 handshakeGeneration = 0;
	qint64 lastProbe = -1000;
	std::map<std::pair<unsigned, unsigned>, qint64> probes;
	bool cable = false, joined = false, prepared = false, installed = false;
	std::atomic<bool> active{false}, faulted{false}, coreAlive{false};
	QPointer<CoreController> controller;
	mCore* original = nullptr;
	mCore* cores[MaxPlayers] = {};
	mCore* shadows[MaxPlayers] = {};
	QByteArray shadowRoms[MaxPlayers], shadowPixels[MaxPlayers];
	void (*runOriginal)(mCore*) = nullptr;
	void (*setOriginal)(mCore*, uint32_t) = nullptr;
	void (*addOriginal)(mCore*, uint32_t) = nullptr;
	void (*clearOriginal)(mCore*, uint32_t) = nullptr;
	uint32_t (*getOriginal)(mCore*) = nullptr;
	void (*resetOriginal)(mCore*) = nullptr;
	void (*cleanOriginal)(mCoreThread*) = nullptr;
	std::atomic<uint32_t> liveKeys{0};
	decltype(mCore::rtc) originalRtc{};
 GBSIOLockstep coordinator{};
 bool coordinatorReady=false;
 GBSIOLockstepNode drivers[MaxPlayers]{};
 bool asleep[MaxPlayers]={false,false};
 int32_t cyclesPosted[MaxPlayers]={0,0};
 unsigned waitMask[MaxPlayers]={0,0};
 bool attached[MaxPlayers]={};
 int indexFor(int id) const {return int(coordinator.players[id]-drivers);}
 void initializeCable(){
  mLockstepInit(&coordinator.d);GBSIOLockstepInit(&coordinator);coordinator.d.context=this;
  coordinator.d.lock=[](mLockstep*){};coordinator.d.unlock=[](mLockstep*){};
  coordinator.d.wait=[](mLockstep* l,unsigned mask){auto* x=static_cast<Impl*>(l->context);auto i=x->indexFor(0);x->waitMask[i]|=mask;x->asleep[i]=true;return true;};
  coordinator.d.signal=[](mLockstep* l,unsigned mask){auto* x=static_cast<Impl*>(l->context);auto i=x->indexFor(0);bool before=x->asleep[i];x->waitMask[i]&=~mask;if(!x->waitMask[i])x->asleep[i]=false;return before&&!x->asleep[i];};
  coordinator.d.addCycles=[](mLockstep* l,int id,int32_t c){auto* x=static_cast<Impl*>(l->context);auto i=x->indexFor(id? id:1);x->cyclesPosted[i]+=c;if(!id){if(x->asleep[i])x->drivers[i].nextEvent+=x->cyclesPosted[i];x->asleep[i]=false;}};
  coordinator.d.useCycles=[](mLockstep* l,int id,int32_t c){auto* x=static_cast<Impl*>(l->context);auto i=x->indexFor(id);x->cyclesPosted[i]-=c;if(x->cyclesPosted[i]<=0)x->asleep[i]=true;return x->cyclesPosted[i];};
  coordinator.d.unusedCycles=[](mLockstep* l,int id){auto* x=static_cast<Impl*>(l->context);return x->cyclesPosted[x->indexFor(id)];};
  coordinator.d.unload=[](mLockstep* l,int){auto* x=static_cast<Impl*>(l->context);for(unsigned i=0;i<MaxPlayers;++i){x->asleep[i]=false;x->waitMask[i]=0;}};
  for(unsigned i=0;i<MaxPlayers;++i){GBSIOLockstepNodeCreate(&drivers[i]);GBSIOLockstepAttachNode(&coordinator,&drivers[i]);}
  for(unsigned i=0;i<MaxPlayers;++i){GBSIOSetDriver(&static_cast<GB*>(cores[i]->board)->sio,&drivers[i].d);attached[i]=true;}
  coordinatorReady=true;
 }
	std::mutex mutex;
	std::map<quint32, uint16_t> inputs[MaxPlayers];
	quint32 frame = 0;
	bool authored = false, verifying = false;
	std::atomic<quint32> completed{0}, verified{0};
	std::atomic<quint32> finishAt{0};
	std::atomic<bool> localFinished{false};
	bool finishSignalled = false;
	std::atomic<quint64> sentInputs{0}, receivedInputs{0}, waitingMs{0};
	std::atomic<quint64> cableCompletions{0};
	std::atomic<qint64> lastProgress{0};
	struct Snapshot { QByteArray state, save, hash; quint32 frame = 0; } initial, pending, confirmed;
	QByteArray localBundle;
	unsigned outgoingOffset = 0;
	qint64 joinedAt = 0;
	std::atomic<bool> cleanInProgress{false};
	static std::mutex registryMutex;
	static std::map<mCore*, Impl*> registry;

	Impl(OnlineGbReplica* parent, MultiplayerController* p) : q(parent), owner(p) {
		clock.start(); timer.setInterval(20);
		QObject::connect(&timer, &QTimer::timeout, q, [this]() { tick(); });
	}
	static Impl* find(mCore* c) {
		std::lock_guard<std::mutex> lock(registryMutex);
		auto i = registry.find(c); return i == registry.end() ? nullptr : i->second;
	}
	void emitPacket(QJsonObject object) {
		auto generation = session; object["session"] = generation;
		object["membershipEpoch"] = double(membershipEpoch);
		auto handshake = handshakeGeneration;
		auto* parent = q; auto* self = this;
		QMetaObject::invokeMethod(q, [parent, self, object, generation, handshake]() {
			if (parent->m.get() != self) return;
			if (self->joined && self->session == generation && self->handshakeGeneration == handshake && !self->faulted) emit parent->packet(object);
		}, Qt::QueuedConnection);
	}
	void error(const QString& text) {
		if (faulted.exchange(true)) return;
		active = false;
		auto* parent = q; auto* self = this;
		QMetaObject::invokeMethod(q, [parent, self, text]() { if (parent->m.get() == self && self->joined) emit parent->failed(text); }, Qt::QueuedConnection);
	}
	static void runHook(mCore* c) { if (auto* self = find(c)) self->run(); }
	static void setHook(mCore* c, uint32_t keys) { if (auto* self = find(c)) self->liveKeys = keys & 1023; }
	static void addHook(mCore* c, uint32_t keys) { if (auto* self = find(c)) self->liveKeys.fetch_or(keys & 1023); }
	static void clearHook(mCore* c, uint32_t keys) { if (auto* self = find(c)) self->liveKeys.fetch_and(~keys); }
	static uint32_t getHook(mCore* c) { if (auto* self = find(c)) return self->liveKeys.load(); return 0; }
	static void resetHook(mCore* c) {
		if (auto* self = find(c)) self->error(tr("Reset requested. Leave the online room before resetting the game."));
	}
	static void cleanHook(mCoreThread* thread) {
		if (auto* self = find(thread->core)) {
			auto clean = self->cleanOriginal;
			self->cleanInProgress = true; self->active = false;
			self->restoreOriginal(false);
			self->coreAlive = false;
			self->error(tr("Game closed; online session ended"));
			if (clean) clean(thread);
		}
	}
	void resetHandshake() {
		// A guest may leave before either game has been captured. A replacement
		// must negotiate from scratch, including probes and queued startup packets.
		++handshakeGeneration;
		gameReady = false;helloSent=false;negotiated=false;peerRom.clear();ownRom.clear();
		for (auto& peer : peers) peer = {};
		firstGameAt = calibrationAt = preparedAt = -1; lastProbe = -1000;
		probes.clear(); probeSent = probeReplies = maxRttMs = 0;
		delay = 4; outgoingOffset = 0; localBundle.clear();
	}
	void prepare() {
		diagnosticPath = q->property("diagnosticOutput").toString();
		controller = owner->onlineController();
		if (!controller || !controller->hasStarted()) return;
		if (controller->platform() != mPLATFORM_GB || controller->hardwareAccelerated()) {
			error(tr("Online GB rooms require the software renderer")); return;
		}
		CoreController::Interrupter hold(controller);
		original = controller->thread()->core;
		auto* gb = static_cast<GB*>(original->board);
		originalRtc = original->rtc;
		if (originalRtc.override >= RTC_CUSTOM_START) { error(tr("Custom RTC providers cannot be replicated in this room")); return; }

		initial.state = stateBytes(original); initial.save = saveBytes(original);
		if (initial.state.isEmpty() || initial.state.size() + initial.save.size() + 12 > MaxBlob) { error(tr("Cannot capture the game for the online session")); return; }
		confirmed = initial;
		QByteArray bytes(12, '\0');
		qToBigEndian(quint32(initial.state.size()), bytes.data());
		qToBigEndian(quint32(initial.save.size()), bytes.data() + 4);
		qToBigEndian(quint32(gb->model), bytes.data() + 8);
		bytes += initial.state; bytes += initial.save;
		// Fixed-size raw state chunks make memory bounds independent of any
		// decompressor or peer-supplied expansion hint.
		localBundle = bytes;
		owner->reserveOnlinePlayer(controller, int(slot), owner->saveId(controller));
		owner->detachGame(controller);
		runOriginal = original->runLoop; setOriginal = original->setKeys;
		addOriginal = original->addKeys; clearOriginal = original->clearKeys;
		getOriginal = original->getKeys; resetOriginal = original->reset;
		cleanOriginal = controller->thread()->cleanCallback;
		liveKeys = getOriginal(original);
		{ std::lock_guard<std::mutex> lock(registryMutex); registry[original] = this; }
		original->runLoop = runHook; original->setKeys = setHook;
		original->addKeys = addHook; original->clearKeys = clearHook;
		original->getKeys = getHook; original->reset = resetHook;
		controller->thread()->cleanCallback = cleanHook;
		coreAlive = true; prepared = true; preparedAt = clock.elapsed();
		fixedTime = originalRtc.override == RTC_FIXED;
		if (fixedTime) localEpoch = originalRtc.value;
		else {
			original->rtc.d.sample(&original->rtc.d);
			qint64 now = qint64(original->rtc.d.unixTime(&original->rtc.d)) * 1000;
			qint64 elapsed = quint64(original->frameCounter(original)) * quint64(original->frameCycles(original)) * 1000 / original->frequency(original);
			localEpoch = now - elapsed;
		}
		emitPacket({{"op", "info"}, {"rom", QString::fromLatin1(romHash(original).toHex())},
			{"runtime", RuntimeAbi}, {"model",int(gb->model)}, {"opposing",gb->allowOpposingDirections},
			{"bytes", double(localBundle.size())}, {"hash", QString::fromLatin1(digest(localBundle).toHex())},
			{"epoch", double(localEpoch)}, {"fixedRtc", fixedTime}, {"state", int(initial.state.size())}, {"delay", int(delay)}});
		emit q->status(tr("Preparing linked games; exchanging starting states"));
	}
 bool createShadow(unsigned id,const QByteArray& state,const QByteArray& save,unsigned model){
  auto& shadow=shadows[id];shadow=GBCoreCreate();
  if(!shadow||!shadow->init(shadow))return false;
  mCoreInitConfig(shadow,nullptr);mCoreLoadForeignConfig(shadow,&original->config);
  shadowRoms[id]=ownRom;
  auto* rom=VFileFromConstMemory(shadowRoms[id].constData(),size_t(shadowRoms[id].size()));
  if(!rom||!shadow->loadROM(shadow,rom)){if(rom)rom->close(rom);return false;}
  auto* gb=static_cast<GB*>(shadow->board);gb->model=GBModel(model);gb->allowOpposingDirections=peers[id].info["opposing"].toBool();
  shadowPixels[id].resize(256*224*int(sizeof(mColor)));shadow->setVideoBuffer(shadow,reinterpret_cast<mColor*>(shadowPixels[id].data()),256);
  shadow->setAudioBufferSize(shadow,original->getAudioBufferSize(original));shadow->reset(shadow);
  auto* vf=VFileMemChunk(save.constData(),size_t(save.size()));
  return vf&&shadow->loadTemporarySave(shadow,vf)&&restoreReplica(shadow,state);
 }
	void install() {
		if (!prepared || installed || !allOthers([](const PeerState& p) { return !p.info.isEmpty() && p.incomingSize && p.incoming.size() == int(p.incomingSize); })) return;
		CoreController::Interrupter hold(controller);
		cores[slot] = original;
		for (unsigned i = 0; i < participants; ++i) if (i != slot) {
			auto& peer = peers[i]; const auto& bytes = peer.incoming;
			if (digest(bytes) != peer.incomingDigest || bytes.size() < 12 || bytes.size() > MaxBlob) { error(tr("Invalid linked-game snapshot")); return; }
			unsigned stateSize = qFromBigEndian<quint32>(bytes.constData());
			unsigned saveSize = qFromBigEndian<quint32>(bytes.constData() + 4);
			unsigned type = qFromBigEndian<quint32>(bytes.constData() + 8);
			if (stateSize != original->stateSize(original) || stateSize != unsigned(peer.info["state"].toInt()) || saveSize > 0x20000 || !validModel(type) || type != unsigned(peer.info["model"].toInt()) || quint64(stateSize) + saveSize + 12 != quint64(bytes.size())) { error(tr("Incompatible linked-game snapshot")); return; }
			if (!createShadow(i, bytes.mid(12, stateSize), bytes.mid(12 + stateSize, saveSize), type)) {
				error(tr("Cannot create the GB partner machine from this PC's own matching ROM")); return;
			}
			cores[i] = shadows[i];
			delay = std::max(delay, unsigned(peer.info["delay"].toInt()));
		}
		resetOriginal(original);
		auto* temporary = VFileMemChunk(initial.save.constData(), size_t(initial.save.size()));
		if (!temporary || !original->loadTemporarySave(original, temporary)) { error(tr("Cannot isolate the session's save data")); return; }
		if (!restoreReplica(original, initial.state)) { error(tr("Cannot restore the online starting state")); return; }
		// All logical machines execute independently of presentation timing.
		// Publish/pacing happens at the group boundary below. Each PC presents
		// only its own machine's video and audio.
		original->setSync(original, nullptr);
		// Both copies of each role use the same advancing RTC source.
		for (unsigned i = 0; i < participants; ++i) {
			bool fixed = i == slot ? fixedTime : peers[i].info["fixedRtc"].toBool();
			cores[i]->rtc.override = fixed ? RTC_FIXED : RTC_FAKE_EPOCH;
			cores[i]->rtc.value = i == slot ? localEpoch : qint64(peers[i].info["epoch"].toDouble());
		}
		initializeCable();
		for (unsigned i = 0; i < participants; ++i) {
			for (unsigned f = 0; f < delay; ++f) inputs[i][f] = 0;
			peers[i].nextInput = delay;
		}
		lastProgress = clock.elapsed();
		installed = true;
		emitPacket({{"op", "ready"}, {"delay", int(delay)}});
		activate();
	}
	qint64 localEpoch = 0;
	bool fixedTime = false;
	void activate() {
		if (!installed || !allOthers([](const PeerState& p) { return p.ready; }) || active || faulted) return;
		if (!allOthers([this](const PeerState& p) { return p.readyDelay == delay; })) { error(tr("The PCs selected different input buffers")); return; }
		active = true; lastProgress = clock.elapsed();
		emit q->status(tr("%1: %2 / %2 PCs — replicated inputs, %3-frame buffer").arg(cable ? tr("Link Cable") : tr("Wireless Adapter")).arg(participants).arg(delay));
	}
	QByteArray linkedDigest(Snapshot& local) {
		QCryptographicHash hash(QCryptographicHash::Sha256);
		for (unsigned i = 0; i < participants; ++i) {
			auto state = stateBytes(cores[i]); auto save = saveBytes(cores[i]);
			if (!diagnosticPath.isEmpty()) {
				QString label = frame <= 360 ? QString::number(frame) : QString("last");
				QFile file(diagnosticPath + QString("/replica-%1-%2.state").arg(label).arg(i));
				if (file.open(QIODevice::WriteOnly)) file.write(state);
				QFile saved(diagnosticPath + QString("/replica-%1-%2.sav").arg(label).arg(i));
				if (saved.open(QIODevice::WriteOnly)) saved.write(save);
				QFile count(diagnosticPath + "/replica-frame.txt"); if (count.open(QIODevice::WriteOnly)) count.write(QByteArray::number(frame));
			}
			hash.addData(state); hash.addData(save);
			QByteArray rtc(12, '\0'); qToLittleEndian(quint32(cores[i]->rtc.override), rtc.data()); qToLittleEndian(quint64(cores[i]->rtc.value), rtc.data() + 4); hash.addData(rtc);
			if (i == slot) { local.state = state; local.save = save; }
		}

  QByteArray cableState;
  auto append=[&](quint32 v){char b[4];qToLittleEndian(v,b);cableState.append(b,4);};
  append(coordinator.d.transferActive);append(coordinator.d.transferCycles);append(coordinator.masterClaimed);
  for(unsigned i=0;i<MaxPlayers;++i){append(coordinator.pendingSB[i]);append(drivers[i].id);append(drivers[i].nextEvent);append(drivers[i].eventDiff);append(drivers[i].transferFinished);append(cyclesPosted[i]);append(waitMask[i]);append(asleep[i]);auto* gb=static_cast<GB*>(cores[i]->board);append(mTimingIsScheduled(&gb->timing,&drivers[i].event));append(drivers[i].event.when-mTimingCurrentTime(&gb->timing));}
  hash.addData(cableState);
		return hash.result();
	}
	bool persist(const Snapshot& snapshot) {
		auto* gb = static_cast<GB*>(original->board);
		auto* backing = gb->sramRealVf;
		if (!backing || snapshot.save.isEmpty()) return true;
		// The ordinary backing is unmapped while the online memory mask is live.
		// Write only the local player's jointly verified save, never the shadow.
		return backing->seek(backing, 0, SEEK_SET) == 0
			&& backing->write(backing, snapshot.save.constData(), size_t(snapshot.save.size())) == snapshot.save.size()
			&& backing->sync(backing, nullptr, 0);
	}
	void run() {
		if (!active || faulted) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); return; }
		uint16_t keys[MaxPlayers];
		{
			std::unique_lock<std::mutex> lock(mutex);
			if (verifying) {
				if (!allOthers([](const PeerState& p) { return !p.hash.isEmpty(); })) { lock.unlock(); ++waitingMs; std::this_thread::sleep_for(std::chrono::milliseconds(1)); return; }
				if (!allOthers([this](const PeerState& p) { return p.hashFrame == pending.frame && p.hash == pending.hash; })) { error(tr("Linked game state diverged at frame %1; session stopped before saving unverified data").arg(pending.frame)); return; }
				if (pending.save != confirmed.save && !persist(pending)) { error(tr("Cannot write the verified local save")); return; }
				confirmed = pending; verified = pending.frame;
				for (auto& p : peers) p.hash.clear(); verifying = false;
				if (finishAt && pending.frame == finishAt) {
					localFinished = true;
					emitPacket({{"op", "leave-ready"}, {"frame", double(pending.frame)}});
				}
			}
			if (localFinished) { lock.unlock(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); return; }
			if (!authored) {
				auto future = frame + delay;
				uint16_t live = uint16_t(liveKeys.load() & 1023);
				inputs[slot][future] = live; authored = true; ++sentInputs;
				emitPacket({{"op", "input"}, {"frame", double(future)}, {"keys", int(live)}});
			}
			for (unsigned i = 0; i < participants; ++i) {
				auto input = inputs[i].find(frame);
				if (input == inputs[i].end()) { lock.unlock(); ++waitingMs; std::this_thread::sleep_for(std::chrono::milliseconds(1)); return; }
				keys[i] = input->second;
			}
			for (unsigned i = 0; i < participants; ++i) inputs[i].erase(frame);
		}
		for (unsigned i = 0; i < participants; ++i) {
			if (i == slot) setOriginal(original, keys[i]); else cores[i]->setKeys(cores[i], keys[i]);
		}
		auto* sync = &controller->thread()->impl->sync;
		struct AudioLock {
			mCoreSync* sync;
			bool held = true;
			AudioLock(mCoreSync* s) : sync(s) { mCoreSyncLockAudio(sync); }
			~AudioLock() { if (held) mCoreSyncUnlockAudio(sync); }
			void release() { held = false; mCoreSyncUnlockAudio(sync); }
		} audioLock(sync);
		uint32_t target[MaxPlayers];
		for (unsigned i = 0; i < participants; ++i) target[i] = cores[i]->frameCounter(cores[i]) + 1;
		bool done = false;
		for (unsigned loops = 0; loops < 4000000 && active && !faulted; ++loops) {
			bool complete[MaxPlayers]; bool allComplete = true;
			for (unsigned i = 0; i < participants; ++i) { complete[i] = int32_t(cores[i]->frameCounter(cores[i]) - target[i]) >= 0; allComplete &= complete[i]; }
			if (allComplete) { done = true; break; }
			bool ran = false;
			for (unsigned i = 0; i < participants; ++i) {
				if (asleep[i] || complete[i]) continue;
				if (i == slot) runOriginal(original); else cores[i]->runLoop(cores[i]);
				ran = true;
			}
			// Idle GB nodes rely on frontend pacing rather than the newer GBA
			// coordinator's cycle bounds. Keep completed video frames parked;
			// advance one only when the other GB needs a cable-phase wake-up.
			if(!ran)for(unsigned i=0;i<participants;++i)if(!asleep[i]){
				if(i==slot)runOriginal(original);else cores[i]->runLoop(cores[i]);ran=true;break;
			}
			if (!ran) { error(tr("Local replicated link scheduler stopped progressing")); return; }
		}
		if (!done) { if (active && !faulted) error(tr("Replicated game frame failed to complete")); return; }
		for (unsigned i = 0; i < participants; ++i) if (i != slot) mAudioBufferClear(cores[i]->getAudioBuffer(cores[i]));
		audioLock.release();
		mCoreSyncPostFrame(sync);
		mCoreSyncLockAudio(sync);
		mCoreSyncProduceAudio(sync, original->getAudioBuffer(original));
		++frame; completed = frame; authored = false; lastProgress = clock.elapsed();
		if (frame % VerifyInterval == 0) {
			Snapshot checkpoint; checkpoint.frame = frame; checkpoint.hash = linkedDigest(checkpoint);
			{ std::lock_guard<std::mutex> lock(mutex); pending = checkpoint; verifying = true; }
			emitPacket({{"op", "hash"}, {"frame", double(frame)}, {"hash", QString::fromLatin1(checkpoint.hash.toHex())}});
		}
	}
 void detachDrivers(){
  for(unsigned i=0;i<participants;++i)if(attached[i]){GBSIOSetDriver(&static_cast<GB*>(cores[i]->board)->sio,nullptr);GBSIOLockstepDetachNode(&coordinator,&drivers[i]);attached[i]=false;}
 }
	void restoreOriginal(bool reattach) {
		if (!original || !coreAlive) return;
		detachDrivers();
		original->runLoop = runOriginal; original->setKeys = setOriginal;
		original->addKeys = addOriginal; original->clearKeys = clearOriginal;
		original->getKeys = getOriginal; original->reset = resetOriginal;
		if (controller) controller->thread()->cleanCallback = cleanOriginal;
		{ std::lock_guard<std::mutex> lock(registryMutex); registry.erase(original); }
		auto* gb = static_cast<GB*>(original->board);
		GBSavedataUnmask(gb);
		if (!confirmed.state.isEmpty()) original->loadState(original, confirmed.state.constData());
		if (!confirmed.save.isEmpty()) original->savedataRestore(original, confirmed.save.constData(), size_t(confirmed.save.size()), true);
		original->rtc = originalRtc;

		original->setSync(original, &controller->thread()->impl->sync);
		mAudioBufferClear(original->getAudioBuffer(original));
		setOriginal(original, liveKeys);
		if (controller) owner->releaseOnlinePlayer(controller);
		if (reattach && controller) owner->attachGame(controller);
		coreAlive = false;
	}
	void tick() {
  if(!joined||faulted)return;
  if(people==participants&&!negotiated){
   auto* c=owner->onlineController();if(!c||!c->hasStarted())return;
   if(!helloSent){CoreController::Interrupter held(c);auto* core=c->thread()->core;if(core->platform(core)!=mPLATFORM_GB){error(tr("A GB/GBC game is required"));return;}auto* gb=static_cast<GB*>(core->board);ownRom=QByteArray(reinterpret_cast<const char*>(gb->memory.rom),core->romSize(core));helloSent=true;emitPacket({{"op","hello"},{"rom",QString::fromLatin1(digest(ownRom).toHex())}});}
   if(peerRom.isEmpty())return;
   if(peerRom!=QString::fromLatin1(digest(ownRom).toHex())){negotiated=true;joined=false;timer.stop();emit q->serialFallback();return;}
   negotiated=true;emit q->willPrepare();
  }
  if(!negotiated)return;
  if (people == participants && !prepared) {
			if (!gameReady) {
				auto* c = owner->onlineController();
				if (c && c->hasStarted()) {
					if (firstGameAt < 0) firstGameAt = clock.elapsed();
					if (clock.elapsed() - firstGameAt >= 500) { gameReady = true; emitPacket({{"op", "game-present"}}); }
				}
			}
			if (gameReady && allOthers([](const PeerState& p) { return p.gameReady; }) && calibrationAt < 0) calibrationAt = clock.elapsed();
			if (gameReady && allOthers([](const PeerState& p) { return p.gameReady; }) && probeSent < 6 && clock.elapsed() - lastProbe >= 100) {
				lastProbe = clock.elapsed(); ++probeSent;
				for (unsigned i = 0; i < participants; ++i) if (i != slot) probes[{i, probeSent}] = lastProbe;
				emitPacket({{"op", "probe"}, {"number", int(probeSent)}});
			}
			if (probeReplies == 6 * (participants - 1)) {
				delay = qBound(4U, unsigned(std::ceil(maxRttMs * 60.0 / 2000.0)) + 2, 12U);
				prepare();
			}
			if (calibrationAt >= 0 && clock.elapsed() - calibrationAt > 10000) error(tr("Connection latency measurement timed out"));
		}
		if (prepared && outgoingOffset < unsigned(localBundle.size())) {
			// Limit each event-loop burst; never queue an unbounded state transfer.
			for (unsigned i = 0; i < std::max(1U, 4 / (participants - 1)) && outgoingOffset < unsigned(localBundle.size()); ++i) {
				auto bytes = localBundle.mid(outgoingOffset, Chunk);
				emitPacket({{"op", "chunk"}, {"offset", int(outgoingOffset)}, {"data", QString::fromLatin1(bytes.toBase64())}});
				outgoingOffset += unsigned(bytes.size());
			}
		}
		if (prepared && !installed) install();
		if (installed && !active) activate();
		if (localFinished && allOthers([](const PeerState& p) { return p.finished; }) && !finishSignalled) { finishSignalled = true; emit q->finished(); return; }
		// Waiting for a friend to join must not consume the snapshot-exchange
		// deadline. The host may have been open for minutes before preparation.
		if (prepared && !active && clock.elapsed() - preparedAt > 30000) error(tr("Linked-game setup timed out"));
		if (active && clock.elapsed() - lastProgress.load() > 10000) error(tr("The other PC stopped supplying inputs; the last verified save is preserved"));
	}
	void startFinish() {
		if (slot != 0 || finishAt || !active) return;
		finishAt = (completed.load() / VerifyInterval + 2) * VerifyInterval;
		emitPacket({{"op", "finish-at"}, {"frame", double(finishAt.load())}});
	}
	void receive(unsigned sender, const QJsonObject& object) {
		quint32 epoch;
		if (!joined || sender == slot || sender >= participants || object["session"].toString() != session || faulted) return;
		if (!integer(object["membershipEpoch"], epoch) || epoch != membershipEpoch) return;
		auto& peer = peers[sender];
		auto op = object["op"].toString();
  if(op=="hello"){
   QByteArray hash;if(!peerRom.isEmpty()||!hash32(object["rom"],hash)){error(tr("Invalid GB cartridge identity"));return;}peerRom=QString::fromLatin1(hash.toHex());return;
  }
  if (op == "game-present") {
			if (peer.gameReady) { error(tr("Repeated game startup message")); return; }
			peer.gameReady = true; return;
		}
		if (op == "leave-request") {
			if (!active) { error(tr("Invalid session close request")); return; }
			if (slot != 0) return;
			startFinish(); emit q->status(tr("Finishing the verified online session...")); return;
		}
		if (op == "finish-at") {
			quint32 number;
			if (sender != 0 || !active || finishAt || !integer(object["frame"], number) || number % VerifyInterval
				|| number <= completed.load() || number > completed.load() + VerifyInterval * 3) { error(tr("Invalid final session checkpoint")); return; }
			finishAt = number; emit q->status(tr("Finishing the verified online session...")); return;
		}
		if (op == "leave-ready") {
			quint32 number;
			if (!finishAt || peer.finished || !integer(object["frame"], number) || number != finishAt) { error(tr("Invalid final save confirmation")); return; }
			peer.finished = true; return;
		}
		if (op == "probe") {
			quint32 number;
			if (!integer(object["number"], number, 6) || !number) { error(tr("Invalid latency probe")); return; }
			emitPacket({{"op", "probe-reply"}, {"number", int(number)}, {"for", int(sender)}}); return;
		}
		if (op == "probe-reply") {
			quint32 number, recipient;
			if (!integer(object["for"], recipient, participants - 1) || !integer(object["number"], number, 6) || !number) { error(tr("Invalid latency probe recipient")); return; }
			if (recipient != slot) return;
			if (!probes.count({sender, number})) { error(tr("Unexpected latency probe reply")); return; }
			maxRttMs = std::max(maxRttMs, unsigned(clock.elapsed() - probes[{sender, number}])); probes.erase({sender, number}); ++probeReplies; return;
		}
		if (op == "info") {
			quint32 size, stateSize, buffer, model;
			QByteArray hash, rom;
			if (object["runtime"].toString() != RuntimeAbi) { error(tr("Online runtime builds differ; update both PCs to the same package")); return; }
			if (!integer(object["model"], model) || !validModel(model) || !object["opposing"].isBool() || !object["fixedRtc"].isBool()
				|| !peer.info.isEmpty() || !integer(object["bytes"], size, MaxBlob) || !size || !hash32(object["hash"], hash) || !hash32(object["rom"], rom) || rom != digest(ownRom)
				|| !integer(object["state"], stateSize, MaxBlob) || !stateSize || !integer(object["delay"], buffer, 12) || buffer < 2
				|| !object["epoch"].isDouble() || !std::isfinite(object["epoch"].toDouble()) || object["epoch"].toDouble() < 0 || object["epoch"].toDouble() > 1e14) { error(tr("Invalid game setup metadata")); return; }
			peer.info = object; peer.incomingSize = size; peer.incomingDigest = hash; peer.incoming.reserve(int(size)); return;
		}
		if (op == "chunk") {
			quint32 offset;
			auto decoded = QByteArray::fromBase64Encoding(object["data"].toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
			if (peer.info.isEmpty() || !integer(object["offset"], offset, MaxBlob) || offset != unsigned(peer.incoming.size())
				|| !decoded || decoded.decoded.isEmpty() || decoded.decoded.size() > Chunk || quint64(offset) + decoded.decoded.size() > peer.incomingSize) { error(tr("Invalid game snapshot chunk")); return; }
			peer.incoming += decoded.decoded; return;
		}
		if (op == "ready") {
			quint32 buffer;
			if (peer.ready || !integer(object["delay"], buffer, 12) || buffer < 2 || (installed && buffer != delay)) { error(tr("Incompatible online input buffer")); return; }
			peer.ready = true; peer.readyDelay = buffer; if (installed) activate(); return;
		}
		if (op == "input") {
			quint32 number, keys;
			std::lock_guard<std::mutex> lock(mutex);
			if (!installed || !integer(object["frame"], number) || !integer(object["keys"], keys, 1023) || number != peer.nextInput
				|| number > completed.load() + 128 || inputs[sender].size() >= 128) { error(tr("Invalid or out-of-sequence player input")); return; }
			inputs[sender][number] = uint16_t(keys); ++peer.nextInput; ++receivedInputs; return;
		}
		if (op == "hash") {
			quint32 number; QByteArray hash;
			std::lock_guard<std::mutex> lock(mutex);
			if (!installed || !integer(object["frame"], number) || !number || number % VerifyInterval || !hash32(object["hash"], hash)
				|| !peer.hash.isEmpty() || number < completed.load() || number > completed.load() + VerifyInterval) { error(tr("Invalid game verification checkpoint")); return; }
			peer.hashFrame = number; peer.hash = hash; return;
		}
		error(tr("Invalid replicated session message"));
	}
};

std::mutex OnlineGbReplica::Impl::registryMutex;
std::map<mCore*, OnlineGbReplica::Impl*> OnlineGbReplica::Impl::registry;

OnlineGbReplica::OnlineGbReplica(MultiplayerController* owner, QObject* parent) : QObject(parent), m(new Impl(this, owner)) {}
OnlineGbReplica::~OnlineGbReplica() { stop(); }
void OnlineGbReplica::join(unsigned slot, bool cable, const QString& session, unsigned participants) {
	stop();
	m.reset(new Impl(this, m->owner));
	if (participants !=2 || slot >= participants) { emit failed(tr("Invalid replicated room size")); return; }
	m->participants = participants; m->slot = slot; m->cable = cable; m->session = session; m->joined = true;
	m->joinedAt = m->clock.elapsed(); m->timer.start();
}
void OnlineGbReplica::membership(unsigned count, unsigned epoch) {
	m->people = count;
	if (count != m->participants && m->localFinished) { if (!m->finishSignalled) { m->finishSignalled = true; emit finished(); } return; }
	if (count != m->participants && m->prepared) m->error(tr("The other player left; the linked session has ended"));
	else if (!m->prepared && epoch != m->membershipEpoch) { m->resetHandshake(); m->membershipEpoch = epoch; m->joined=true;m->timer.start(); }
}
void OnlineGbReplica::receive(unsigned sender, const QJsonObject& object) { m->receive(sender, object); }
bool OnlineGbReplica::running() const { return m->active; }
bool OnlineGbReplica::verifiedEnding() const { return m->localFinished; }
void OnlineGbReplica::requestLeave() {
	if (!m->active) return;
	if (m->slot == 0) m->startFinish(); else m->emitPacket({{"op", "leave-request"}});
}
QJsonObject OnlineGbReplica::diagnostics() const {
	return {{"running", bool(m->active)}, {"frames", double(m->completed.load())}, {"verified", double(m->verified.load())},
		{"roomPlayers", int(m->people)}, {"expectedPlayers", int(m->participants)}, {"gameReady", m->gameReady},
		{"membershipEpoch", int(m->membershipEpoch)},
		{"remoteGameReady", m->allOthers([](const Impl::PeerState& p) { return p.gameReady; })},
		{"probeReplies", int(m->probeReplies)}, {"prepared", m->prepared}, {"installed", m->installed},
		{"snapshotSentBytes", int(m->outgoingOffset)},
		{"remoteReady", m->allOthers([](const Impl::PeerState& p) { return p.ready; })},
		{"inputsSent", double(m->sentInputs.load())}, {"inputsReceived", double(m->receivedInputs.load())}, {"waitMs", double(m->waitingMs.load())}, {"delay", int(m->delay)},
		{"cableCompletions", double(m->cableCompletions.load())}, {"calibrationMaxRttMs", int(m->maxRttMs)}};
}
void OnlineGbReplica::stop() {
	m->active = false; m->timer.stop(); m->joined = false;
	if (m->controller && m->coreAlive && !m->cleanInProgress) {
		CoreController::Interrupter hold(m->controller); m->restoreOriginal(true);
	}
	if (m->coordinatorReady) { mLockstepDeinit(&m->coordinator.d); m->coordinatorReady = false; }

	for (auto& shadow : m->shadows) if (shadow) { mCoreConfigDeinit(&shadow->config); shadow->deinit(shadow); shadow = nullptr; }
}
}
