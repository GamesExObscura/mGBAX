/* SPDX-License-Identifier: MPL-2.0
 * Online-only replicated linked machines. No socket operation is part of a
 * serial transfer. The ordinary solo and local multiplayer drivers are reused
 * without modifications. Cooperative scheduling follows the public mGBA Wi-Fi
 * Link design; this Qt integration also permits different ROMs and local RFU.
 */
#include "OnlineReplica.h"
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
#include <mgba/gba/core.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/serialize.h>
#include <mgba/internal/gba/sio/lockstep.h>
#include <mgba/internal/gba/sio/rfu.h>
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
constexpr unsigned MaxPlayers = 5;
constexpr unsigned MaxBlob = 2 * 1024 * 1024;
constexpr unsigned Chunk = 3072;
constexpr unsigned VerifyInterval = 120;
constexpr const char* RuntimeAbi = "qt-replicated-link-20261031-4";
QByteArray digest(const QByteArray& bytes) { return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256); }
bool integer(QJsonValue v, quint32& out, quint32 maximum = 0x7FFFFFFF) {
	double n = v.toDouble(-1);
	if (!v.isDouble() || !std::isfinite(n) || n < 0 || n > maximum || n != std::floor(n)) return false;
	out = quint32(n); return true;
}
QByteArray romHash(mCore* core) {
	auto* gba = static_cast<GBA*>(core->board);
	return QCryptographicHash::hash(QByteArrayView(reinterpret_cast<const char*>(gba->memory.rom), core->romSize(core)), QCryptographicHash::Sha256);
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
	if (bytes.size() != qsizetype(core->stateSize(core))) return false;
	// RCNT preserves its input pins across register writes. Seed those pins
	// identically before deserialization instead of inheriting a fresh core's
	// power-on pins on one endpoint and the live controller's pins on the other.
	auto* gba = static_cast<GBA*>(core->board);
	auto* state = reinterpret_cast<const GBASerializedState*>(bytes.constData());
	gba->sio.rcnt = qFromLittleEndian<uint16_t>(state->io + GBA_REG(RCNT));
	gba->sio.siocnt = qFromLittleEndian<uint16_t>(state->io + GBA_REG(SIOCNT));
	if (!core->loadState(core, bytes.constData())) return false;
	// Loading GBA sound registers advances PSG channels while rebuilding their
	// configuration. A live core and a fresh shadow can enter that rebuild with
	// different channel history. Restore the captured PSG phase after those
	// register writes, keeping both copies identical without changing the shared
	// audio engine or excluding sound state from divergence checks.
	mTimingDeschedule(&gba->timing, &gba->audio.psg.frameEvent);
	GBAudioPSGDeserialize(&gba->audio.psg, &state->audio.psg, &state->audio.flags);
	if (!mTimingIsScheduled(&gba->timing, &gba->sio.completeEvent)) {
		gba->sio.completeEvent.when = mTimingCurrentTime(&gba->timing) + qFromLittleEndian<uint32_t>(&state->hw.sioNextEvent);
	}
	return true;
}
}

struct OnlineReplica::Impl {
	OnlineReplica* q;
	MultiplayerController* owner;
	QTimer timer;
	QElapsedTimer clock;
	QString session, partnerRom;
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
	std::map<QString, QByteArray> romCache;
	void (*runOriginal)(mCore*) = nullptr;
	void (*setOriginal)(mCore*, uint32_t) = nullptr;
	void (*addOriginal)(mCore*, uint32_t) = nullptr;
	void (*clearOriginal)(mCore*, uint32_t) = nullptr;
	uint32_t (*getOriginal)(mCore*) = nullptr;
	void (*resetOriginal)(mCore*) = nullptr;
	void (*cleanOriginal)(mCoreThread*) = nullptr;
	std::atomic<uint32_t> liveKeys{0};
	decltype(mCore::rtc) originalRtc{};
	GBAIdleLoopOptimization originalIdle = IDLE_LOOP_DETECT;
	GBASIOLockstepCoordinator coordinator{};
	bool coordinatorReady = false, radioReady = false;
	struct User : mLockstepUser {
		unsigned id = 0; bool asleep = false; Impl* owner = nullptr;
		void (*finishMulti)(GBASIODriver*, uint16_t[4]) = nullptr;
		uint8_t (*finish8)(GBASIODriver*) = nullptr;
		uint32_t (*finish32)(GBASIODriver*) = nullptr;
	} users[MaxPlayers]{};
	GBASIOLockstepDriver drivers[MaxPlayers]{};
	GBARFURoom radioRoom{};
	GBASIORFU radios[MaxPlayers]{};
	bool attached[MaxPlayers] = {};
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

	Impl(OnlineReplica* parent, MultiplayerController* p) : q(parent), owner(p) {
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
		gameReady = false;
		for (auto& peer : peers) peer = {};
		firstGameAt = calibrationAt = preparedAt = -1; lastProbe = -1000;
		probes.clear(); probeSent = probeReplies = maxRttMs = 0;
		delay = 4; outgoingOffset = 0; localBundle.clear();
	}
	void prepare() {
		diagnosticPath = q->property("diagnosticOutput").toString();
		controller = owner->onlineController();
		if (!controller || !controller->hasStarted()) return;
		if (controller->platform() != mPLATFORM_GBA || controller->hardwareAccelerated()) {
			error(tr("Online rooms require a GBA game with the software renderer")); return;
		}
		CoreController::Interrupter hold(controller);
		original = controller->thread()->core;
		auto* gba = static_cast<GBA*>(original->board);
		// External cartridge sensors are not yet carried in frame input.
		if (gba->memory.hw.devices & (HW_TILT | HW_GYRO | HW_LIGHT_SENSOR | HW_EREADER)) {
			error(tr("This cartridge's external hardware is not supported by online rooms yet")); return;
		}
		originalRtc = original->rtc;
		if (originalRtc.override >= RTC_CUSTOM_START) { error(tr("Custom RTC providers cannot be replicated in this room")); return; }
		originalIdle = gba->idleOptimization;
		initial.state = stateBytes(original); initial.save = saveBytes(original);
		if (initial.state.isEmpty() || initial.state.size() + initial.save.size() + 12 > MaxBlob) { error(tr("Cannot capture the game for the online session")); return; }
		confirmed = initial;
		QByteArray bytes(12, '\0');
		qToBigEndian(quint32(initial.state.size()), bytes.data());
		qToBigEndian(quint32(initial.save.size()), bytes.data() + 4);
		qToBigEndian(quint32(gba->memory.savedata.type), bytes.data() + 8);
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
			{"runtime", RuntimeAbi}, {"bios", int(gba->biosChecksum)}, {"vba", gba->vbaBugCompat}, {"opposing", gba->allowOpposingDirections},
			{"bytes", double(localBundle.size())}, {"hash", QString::fromLatin1(digest(localBundle).toHex())},
			{"epoch", double(localEpoch)}, {"fixedRtc", fixedTime}, {"state", int(initial.state.size())}, {"delay", int(delay)}});
		emit q->status(tr("Preparing linked games; exchanging starting states"));
	}
	bool createShadow(unsigned id, const QByteArray& state, const QByteArray& save, unsigned type) {
		auto& remoteInfo = peers[id].info;
		auto& shadow = shadows[id]; auto& shadowRom = shadowRoms[id];
		shadow = GBACoreCreate();
		if (!shadow || !shadow->init(shadow)) return false;
		mCoreInitConfig(shadow, nullptr); mCoreLoadForeignConfig(shadow, &original->config);
		auto wanted = remoteInfo["rom"].toString();
		auto cached = romCache.find(wanted);
		if (cached != romCache.end()) shadowRom = cached->second;
		else {
			for (const auto& path : partnerRom.split('|', Qt::SkipEmptyParts)) {
				QFile file(path.trimmed());
				if (!file.open(QIODevice::ReadOnly) || file.size() < 192 || file.size() > 32 * 1024 * 1024) continue;
				auto bytes = file.readAll();
				auto hash = QString::fromLatin1(digest(bytes).toHex());
				romCache[hash] = bytes;
				if (hash == wanted) { shadowRom = bytes; break; }
			}
			if (shadowRom.isEmpty()) return false;
		}
		auto* rom = VFileFromConstMemory(shadowRom.constData(), size_t(shadowRom.size()));
		if (!rom || !shadow->loadROM(shadow, rom)) { if (rom) rom->close(rom); return false; }
		auto* originalGba = static_cast<GBA*>(original->board);
		if (originalGba->biosVf) {
			auto* bios = VFileFromConstMemory(originalGba->memory.bios, GBA_SIZE_BIOS);
			if (!bios || !shadow->loadBIOS(shadow, bios, 0)) { if (bios) bios->close(bios); return false; }
		}
		shadowPixels[id].resize(256 * 224 * int(sizeof(mColor)));
		shadow->setVideoBuffer(shadow, reinterpret_cast<mColor*>(shadowPixels[id].data()), 256);
		shadow->setAudioBufferSize(shadow, original->getAudioBufferSize(original));
		shadow->reset(shadow);
		auto* gba = static_cast<GBA*>(shadow->board);
		gba->vbaBugCompat = remoteInfo["vba"].toBool(); gba->allowOpposingDirections = remoteInfo["opposing"].toBool();
		GBASavedataForceType(&gba->memory.savedata, GBASavedataType(type));
		auto* vf = VFileMemChunk(save.constData(), size_t(save.size()));
		return vf && shadow->loadTemporarySave(shadow, vf) && restoreReplica(shadow, state);
	}
	void install() {
		if (!prepared || installed || !allOthers([](const PeerState& p) { return !p.info.isEmpty() && p.incomingSize && p.incoming.size() == int(p.incomingSize); })) return;
		CoreController::Interrupter hold(controller);
		auto* sourceGba = static_cast<GBA*>(original->board);
		romCache[QString::fromLatin1(romHash(original).toHex())] = QByteArray(reinterpret_cast<const char*>(sourceGba->memory.rom), original->romSize(original));
		cores[slot] = original;
		for (unsigned i = 0; i < participants; ++i) if (i != slot) {
			auto& peer = peers[i]; const auto& bytes = peer.incoming;
			if (digest(bytes) != peer.incomingDigest || bytes.size() < 12 || bytes.size() > MaxBlob) { error(tr("Invalid linked-game snapshot")); return; }
			unsigned stateSize = qFromBigEndian<quint32>(bytes.constData());
			unsigned saveSize = qFromBigEndian<quint32>(bytes.constData() + 4);
			unsigned type = qFromBigEndian<quint32>(bytes.constData() + 8);
			if (stateSize != original->stateSize(original) || stateSize != unsigned(peer.info["state"].toInt()) || saveSize > GBA_SIZE_FLASH1M || (type > GBA_SAVEDATA_SRAM512 && type != 0xFFFFFFFFU) || quint64(stateSize) + saveSize + 12 != quint64(bytes.size())) { error(tr("Incompatible linked-game snapshot")); return; }
			if (peer.info["bios"].toInt() != int(sourceGba->biosChecksum)) { error(tr("The PCs use different GBA BIOS configurations")); return; }
			if (!createShadow(i, bytes.mid(12, stateSize), bytes.mid(12 + stateSize, saveSize), type)) {
				error(tr("Cannot load player %1's game. Select its matching ROM in Private Online Room before connecting.").arg(i + 1)); return;
			}
			cores[i] = shadows[i];
			delay = std::max(delay, unsigned(peer.info["delay"].toInt()));
		}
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
			// Learned idle-loop caches are not part of a raw GBA state. Exclude
			// that heuristic only in this session; restore the user's policy on exit.
			auto* logical = static_cast<GBA*>(cores[i]->board);
			logical->idleOptimization = IDLE_LOOP_IGNORE; logical->haltPending = false;
		}
		if (cable) { GBASIOLockstepCoordinatorInit(&coordinator); coordinatorReady = true; }
		else { GBARFURoomInit(&radioRoom); radioReady = true; }
		for (unsigned i = 0; i < participants; ++i) {
			if (cable) {
				users[i].id = i;
				users[i].requestedId = [](mLockstepUser* u) { return int(static_cast<User*>(u)->id); };
				users[i].sleep = [](mLockstepUser* u) { static_cast<User*>(u)->asleep = true; };
				users[i].wake = [](mLockstepUser* u) { static_cast<User*>(u)->asleep = false; };
				GBASIOLockstepDriverCreate(&drivers[i], &users[i]);
				users[i].owner = this;
				users[i].finishMulti = drivers[i].d.finishMultiplayer;
				users[i].finish8 = drivers[i].d.finishNormal8; users[i].finish32 = drivers[i].d.finishNormal32;
				drivers[i].d.finishMultiplayer = [](GBASIODriver* d, uint16_t words[4]) {
					auto* u = static_cast<User*>(reinterpret_cast<GBASIOLockstepDriver*>(d)->user);
					++u->owner->cableCompletions; u->finishMulti(d, words);
				};
				drivers[i].d.finishNormal8 = [](GBASIODriver* d) {
					auto* u = static_cast<User*>(reinterpret_cast<GBASIOLockstepDriver*>(d)->user);
					++u->owner->cableCompletions; return u->finish8(d);
				};
				drivers[i].d.finishNormal32 = [](GBASIODriver* d) {
					auto* u = static_cast<User*>(reinterpret_cast<GBASIOLockstepDriver*>(d)->user);
					++u->owner->cableCompletions; return u->finish32(d);
				};
				GBASIOLockstepCoordinatorAttach(&coordinator, &drivers[i]);
				cores[i]->setPeripheral(cores[i], mPERIPH_GBA_LINK_PORT, &drivers[i].d);
			} else {
				if (!GBASIORFUCreate(&radios[i], &radioRoom)) { error(tr("Cannot initialize the replicated radios")); return; }
				cores[i]->setPeripheral(cores[i], mPERIPH_GBA_LINK_PORT, &radios[i].d);
			}
			attached[i] = true;
		}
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
			if (cable && drivers[i].d.saveState) {
				void* data = nullptr; size_t size = 0;
				drivers[i].d.saveState(&drivers[i].d, &data, &size);
				hash.addData(QByteArrayView(static_cast<const char*>(data), qsizetype(size))); free(data);
			}
			if (!cable) {
				const auto& radio = radios[i];
				// Fixed-layout SPI fields contain no pointers. Include the adapter,
				// not just game RAM and the radio medium, in every state check.
				hash.addData(QByteArrayView(reinterpret_cast<const char*>(&radio.phase), offsetof(GBASIORFU, event) - offsetof(GBASIORFU, phase)));
				QByteArray event(5, '\0');
				auto* gba = static_cast<GBA*>(cores[i]->board);
				qToLittleEndian(quint32(radio.event.when - mTimingCurrentTime(&gba->timing)), event.data());
				event[4] = mTimingIsScheduled(&gba->timing, &radios[i].event) ? 1 : 0; hash.addData(event);
			}
		}
		if (!cable) {
			auto bytes = QByteArrayView(reinterpret_cast<const char*>(radioRoom.peers), sizeof(radioRoom.peers)); hash.addData(bytes);
			if (!diagnosticPath.isEmpty()) { QFile file(diagnosticPath + "/replica-radio.bin"); if (file.open(QIODevice::WriteOnly)) file.write(bytes.data(), bytes.size()); }
			QByteArray next(2, '\0'); qToLittleEndian(quint16(radioRoom.nextId), next.data()); hash.addData(next);
		}
		return hash.result();
	}
	bool persist(const Snapshot& snapshot) {
		auto* gba = static_cast<GBA*>(original->board);
		auto* backing = gba->memory.savedata.realVf;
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
				if (cable ? users[i].asleep : complete[i]) continue;
				if (i == slot) runOriginal(original); else cores[i]->runLoop(cores[i]);
				ran = true;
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
	void detachDrivers() {
		for (unsigned i = 0; i < participants; ++i) if (attached[i]) {
			cores[i]->setPeripheral(cores[i], mPERIPH_GBA_LINK_PORT, nullptr);
			if (cable) GBASIOLockstepCoordinatorDetach(&coordinator, &drivers[i]);
			else GBASIORFUDestroy(&radios[i]);
			attached[i] = false;
		}
	}
	void restoreOriginal(bool reattach) {
		if (!original || !coreAlive) return;
		detachDrivers();
		original->runLoop = runOriginal; original->setKeys = setOriginal;
		original->addKeys = addOriginal; original->clearKeys = clearOriginal;
		original->getKeys = getOriginal; original->reset = resetOriginal;
		if (controller) controller->thread()->cleanCallback = cleanOriginal;
		{ std::lock_guard<std::mutex> lock(registryMutex); registry.erase(original); }
		auto* gba = static_cast<GBA*>(original->board);
		GBASavedataUnmask(&gba->memory.savedata);
		if (!confirmed.state.isEmpty()) original->loadState(original, confirmed.state.constData());
		if (!confirmed.save.isEmpty()) original->savedataRestore(original, confirmed.save.constData(), size_t(confirmed.save.size()), true);
		original->rtc = originalRtc;
		gba->idleOptimization = originalIdle;
		original->setSync(original, &controller->thread()->impl->sync);
		mAudioBufferClear(original->getAudioBuffer(original));
		setOriginal(original, liveKeys);
		if (controller) owner->releaseOnlinePlayer(controller);
		if (reattach && controller) owner->attachGame(controller);
		coreAlive = false;
	}
	void tick() {
		if (!joined || faulted) return;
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
			quint32 size, stateSize, buffer;
			auto hash = QByteArray::fromHex(object["hash"].toString().toLatin1());
			auto rom = QByteArray::fromHex(object["rom"].toString().toLatin1());
			if (object["runtime"].toString() != RuntimeAbi) { error(tr("Online runtime builds differ; update both PCs to the same package")); return; }
			if (!object["bios"].isDouble() || !object["vba"].isBool() || !object["opposing"].isBool() || !object["fixedRtc"].isBool()
				|| !peer.info.isEmpty() || !integer(object["bytes"], size, MaxBlob) || !size || hash.size() != 32 || rom.size() != 32
				|| !integer(object["state"], stateSize, MaxBlob) || !stateSize || !integer(object["delay"], buffer, 12) || buffer < 2
				|| !object["epoch"].isDouble() || object["epoch"].toDouble() < 0 || object["epoch"].toDouble() > 1e14) { error(tr("Invalid game setup metadata")); return; }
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
			quint32 number; auto hash = QByteArray::fromHex(object["hash"].toString().toLatin1());
			std::lock_guard<std::mutex> lock(mutex);
			if (!installed || !integer(object["frame"], number) || !number || number % VerifyInterval || hash.size() != 32
				|| !peer.hash.isEmpty() || number < completed.load() || number > completed.load() + VerifyInterval) { error(tr("Invalid game verification checkpoint")); return; }
			peer.hashFrame = number; peer.hash = hash; return;
		}
		error(tr("Invalid replicated session message"));
	}
};

std::mutex OnlineReplica::Impl::registryMutex;
std::map<mCore*, OnlineReplica::Impl*> OnlineReplica::Impl::registry;

OnlineReplica::OnlineReplica(MultiplayerController* owner, QObject* parent) : QObject(parent), m(new Impl(this, owner)) {}
OnlineReplica::~OnlineReplica() { stop(); }
void OnlineReplica::setPartnerRom(const QString& path) { m->partnerRom = path; setProperty("partnerRom", path); }
void OnlineReplica::join(unsigned slot, bool cable, const QString& session, unsigned participants) {
	stop(); auto path = m->partnerRom;
	m.reset(new Impl(this, m->owner)); m->partnerRom = path;
	if (participants < 2 || participants > (cable ? 4U : MaxPlayers) || slot >= participants) { emit failed(tr("Invalid replicated room size")); return; }
	m->participants = participants; m->slot = slot; m->cable = cable; m->session = session; m->joined = true;
	m->joinedAt = m->clock.elapsed(); m->timer.start();
}
void OnlineReplica::membership(unsigned count, unsigned epoch) {
	auto previous = m->people;
	m->people = count;
	if (count != m->participants && m->localFinished) { if (!m->finishSignalled) { m->finishSignalled = true; emit finished(); } return; }
	if (count != m->participants && m->prepared) m->error(tr("The other player left; the linked session has ended"));
	else if (!m->prepared && epoch != m->membershipEpoch) { m->resetHandshake(); m->membershipEpoch = epoch; }
}
void OnlineReplica::receive(unsigned sender, const QJsonObject& object) { m->receive(sender, object); }
bool OnlineReplica::running() const { return m->active; }
bool OnlineReplica::verifiedEnding() const { return m->localFinished; }
void OnlineReplica::requestLeave() {
	if (!m->active) return;
	if (m->slot == 0) m->startFinish(); else m->emitPacket({{"op", "leave-request"}});
}
QJsonObject OnlineReplica::diagnostics() const {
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
void OnlineReplica::stop() {
	m->active = false; m->timer.stop(); m->joined = false;
	if (m->controller && m->coreAlive && !m->cleanInProgress) {
		CoreController::Interrupter hold(m->controller); m->restoreOriginal(true);
	}
	if (m->coordinatorReady) { GBASIOLockstepCoordinatorDeinit(&m->coordinator); m->coordinatorReady = false; }
	if (m->radioReady) { GBARFURoomDeinit(&m->radioRoom); m->radioReady = false; }
	for (auto& shadow : m->shadows) if (shadow) { mCoreConfigDeinit(&shadow->config); shadow->deinit(shadow); shadow = nullptr; }
}
}
