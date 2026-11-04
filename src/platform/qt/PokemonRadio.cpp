/* SPDX-License-Identifier: MPL-2.0
 * Online-only RFU radio medium. The shared RFU SPI parser and all local drivers
 * are reused unchanged. Socket work is queued outside the emulation thread.
 */
#include "PokemonRadio.h"
#include "PokemonGameSync.h"
#include "CoreController.h"
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QCoreApplication>
#include <QFile>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/sio/rfu.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <chrono>

namespace QGBA {
namespace {
constexpr unsigned Players = 5, QueueLimit = 64;
constexpr uint64_t DrainCycles = 280896 * 2;
bool number(QJsonValue v, quint32& out, quint32 limit = 0x7fffffff) {
	double n = v.toDouble(-1);
	if (!v.isDouble() || !std::isfinite(n) || n < 0 || n > limit || std::floor(n) != n) return false;
	out = quint32(n); return true;
}
bool bytes(QJsonValue value, QByteArray& out, unsigned limit) {
	if (!value.isString() || value.toString().size() > 120) return false;
	auto decoded = QByteArray::fromBase64Encoding(value.toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
	if (!decoded || decoded.decoded.size() > limit) return false;
	out = decoded.decoded; return true;
}
}
struct PokemonRadio::Impl {
	PokemonRadio* q;
	CoreController* controller;
	std::condition_variable ready;
	void (*previousFrame)(mCoreThread*)=nullptr;
	std::chrono::steady_clock::time_point deadline;
	bool paced=false,clockStarted=false;
	std::atomic<bool> unlimited{false},restoreAudio{false},restoreVideo{false};
	static void frame(mCoreThread* thread) {
		auto* driver=static_cast<GBA*>(thread->core->board)->sio.driver;
		auto* self=static_cast<Radio*>(reinterpret_cast<GBASIORFU*>(driver))->owner;
		if(self->previousFrame)self->previousFrame(thread);
		self->pace(thread);
	}
	void attachPacer() {
		if(!controller||paced||controller->property("rfuUseOriginalPacing").toBool())return;auto* thread=controller->thread();
		restoreAudio=thread->impl->sync.audioWait;restoreVideo=thread->impl->sync.videoFrameWait;
		unlimited=(controller->isFastForwarding()&&!restoreAudio&&!restoreVideo)||(!controller->audioSync()&&!controller->videoSync());
		previousFrame=thread->frameCallback;thread->frameCallback=frame;paced=true;
		thread->impl->sync.audioWait=false;thread->impl->sync.videoFrameWait=false;
	}
	void detachPacer() {
		if(!controller||!paced)return;auto* thread=controller->thread();
		if(thread->frameCallback==frame)thread->frameCallback=previousFrame;
		if(controller->isFastForwarding()){thread->impl->sync.audioWait=restoreAudio;thread->impl->sync.videoFrameWait=restoreVideo;}
		else controller->setSync(true);
		paced=false;clockStarted=false;
	}
	void pace(mCoreThread* thread) {
		thread->impl->sync.audioWait=false;thread->impl->sync.videoFrameWait=false;
		if(unlimited||stopped){clockStarted=false;pump();return;}
		auto now=std::chrono::steady_clock::now();double fps=thread->impl->sync.fpsTarget;
		if(!std::isfinite(fps)||fps<=0){clockStarted=false;return;}
		if(!clockStarted||now-deadline>std::chrono::milliseconds(100)){deadline=now;clockStarted=true;}
		deadline+=std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0/fps));
		while(!stopped && std::chrono::steady_clock::now()<deadline){
			std::unique_lock<std::mutex> lock(inboxMutex);
			ready.wait_until(lock,deadline,[this](){return stopped||!inbox.empty();});
			lock.unlock();pump();
		}
	}
	unsigned slot;
	QString session;
	GBARFURoom room{};
	PokemonGameSync gameSync;
	std::array<PokemonFieldSyncState,5> peerGames{};
	struct Radio : GBASIORFU {
		Impl* owner = nullptr;
		uint16_t (*write)(GBASIODriver*, uint16_t) = nullptr;
		uint16_t (*rcnt)(GBASIODriver*, uint16_t) = nullptr;
		void (*reset)(GBASIODriver*) = nullptr;
		bool (*initialize)(GBASIODriver*) = nullptr;
		void (*deinitialize)(GBASIODriver*) = nullptr;
		void (*eventFn)(mTiming*, void*, uint32_t) = nullptr;
	} radios[Players]{};
	mTimingEvent service{};
	void scheduleService() {
		if (!radio().d.p) return;
		auto* timing=&radio().d.p->p->timing;
		mTimingDeschedule(timing,&service);mTimingSchedule(timing,&service,4096);
	}
	std::mutex inboxMutex;
	struct Incoming { unsigned sender; QJsonObject data; bool acknowledged=false; };
	std::deque<Incoming> inbox;
	unsigned lastMembership = 0;
	std::atomic<bool> stopped{false}, faulted{false};
	std::atomic<quint64> commands{0}, published{0}, framesSent{0}, framesReceived{0}, returnsSent{0}, returnsReceived{0};
	std::atomic<unsigned> queueHighWater{0}, members{0};
 std::atomic<quint64> airAcknowledgements{0}, roundTrips{0}, roundTripUs{0}, maxRoundTripUs{0};
 std::atomic<quint64> transportReturns{0},transportUs{0},serviceTicks{0},sentAtUs{0};
 std::atomic<unsigned> sentSequence{0};
	QElapsedTimer clock;
	unsigned generation = 0, nextFrame = 0;
	quint16 ownId = 0;
	QByteArray lastState;
	struct ParentFrame {
		unsigned sequence = 0, mask = 0, acknowledged = 0;
		quint16 ids[4]{};
		QByteArray data, replies[4];
		bool sent = false, nonWaiting = false;
		qint64 opened = 0, openedUs = 0;
	};
	struct ChildFrame { unsigned source, sequence; quint16 id; QByteArray data; bool acknowledged=false; };
	std::deque<ParentFrame> outgoing;
	std::deque<QByteArray> parentReplies[4];
	struct ChildTx { QByteArray data; bool nonWaiting; };
	std::deque<ChildTx> childTx;
 // Adapter-side air mailbox: network acknowledgement must not wait for the
 // GBA to poll SPI. This mutex protects only byte buffers and radio IDs; the
 // GUI never accesses the emulated GBA or modifies the RFU command parser.
 std::mutex airMutex;
 unsigned airParent=Players, airChannel=0, airLastSequence=0;
 quint16 airId=0, airParentId=0;
 // Four adapter-owned FIFO slots absorb network/game-poll phase differences.
 // Acknowledgement means the payload is owned here, never that a game read it.
 // The C SPI mailbox remains one packet; only 0x26 drains each stored packet.
 unsigned airOccupied=0;
 void clearAir() { std::lock_guard<std::mutex> l(airMutex);childTx.clear();airParent=Players;airOccupied=0;airLastSequence=0; }
 void connectAir() { std::lock_guard<std::mutex> l(airMutex);auto& p=own();airParent=unsigned(p.host);airChannel=unsigned(p.slot);airId=p.id;airParentId=room.peers[p.host].id;airOccupied=0;airLastSequence=0; }
 void releaseAir() { std::lock_guard<std::mutex> l(airMutex);if(airOccupied)--airOccupied; }
 QJsonObject acknowledge(const ChildFrame& f) {
  std::lock_guard<std::mutex> l(airMutex);
  if(airOccupied>=4 || f.source!=airParent || f.id!=airParentId || f.sequence<=airLastSequence)return {};
  ++airOccupied;airLastSequence=f.sequence;QByteArray reply;
  if(!childTx.empty()){reply=childTx.front().data;childTx.pop_front();}
  return {{"session",session},{"id",int(airId)},{"to",int(f.source)},{"target",int(f.id)},{"op","return"},{"sequence",double(f.sequence)},{"data",QString::fromLatin1(reply.toBase64())}};
 }
 bool acknowledgeAir(unsigned sender,const QJsonObject& o) {
  {std::lock_guard<std::mutex> l(airMutex);if(o["target"].toInt()!=airId||o["slot"].toInt()!=int(airChannel))return false;}
  ChildFrame f{sender,unsigned(o["sequence"].toDouble()),quint16(o["id"].toInt()),{}};
  auto ack=acknowledge(f);if(ack.isEmpty())return false;
  ++airAcknowledgements;++returnsSent;emit q->packet(ack);return true;
 }
	std::deque<ChildFrame> incoming;
	bool childDelivered = false;
	unsigned lastReceived[Players]{};
	QJsonObject deferred[Players];
	uint64_t drainAt[Players]{}, readAt[Players]{};
	bool hasRead[Players]{}, dropOnDrain[Players]{};
	bool joinPending = false;
	quint16 joinId = 0;
	unsigned joinPeer = 0;
	GBARFURadio& own() { return room.peers[slot]; }
	Radio& radio() { return radios[slot]; }
	Impl(PokemonRadio* parent, unsigned s, const QString& id, CoreController* c) : q(parent),controller(c), slot(s), session(id) {
		clock.start(); GBARFURoomInit(&room);
		for (unsigned i = 0; i < Players; ++i) {
			GBASIORFUCreate(&radios[i], &room); radios[i].owner = this;
		}
		for (unsigned i = 0; i < Players; ++i) if (i != slot) room.peers[i].present = false;
		auto& r = radio(); r.write = r.d.writeSIOCNT; r.rcnt = r.d.writeRCNT; r.reset = r.d.reset; r.eventFn = r.event.callback;
		r.d.writeSIOCNT = [](GBASIODriver* d, uint16_t value) {
			auto* r = static_cast<Radio*>(reinterpret_cast<GBASIORFU*>(d)); auto* self = r->owner;
			self->pump(); auto before = self->own(); auto phase = r->phase;
			// The radio parent allocates slots; a client cannot allocate one from
			// a cached advertisement while a connect request is still in flight.
			bool hidden[Players]{};
			if (self->joinPending && !self->own().connected) for (unsigned i = 0; i < Players; ++i) if (i != self->slot) {
				hidden[i] = self->room.peers[i].hosting; self->room.peers[i].hosting = false;
			}
			auto result = r->write(d, value);
			for (unsigned i = 0; i < Players; ++i) if (hidden[i]) self->room.peers[i].hosting = true;
			if ((phase == RFU_COMMAND || phase == RFU_ARGUMENTS) && r->phase == RFU_REPLY) self->completed(before);
			return result;
		};
		service.context=this;service.name="Online RFU radio";service.priority=0x70;
		service.callback=[](mTiming* timing,void* context,uint32_t) {
			auto* self=static_cast<Impl*>(context);if(self->stopped||self->faulted)return;
			++self->serviceTicks;self->pump();mTimingSchedule(timing,&self->service,4096);
		};
		r.initialize=r.d.init;r.deinitialize=r.d.deinit;
		r.d.init=[](GBASIODriver* d){auto* r=static_cast<Radio*>(reinterpret_cast<GBASIORFU*>(d));if(r->initialize&&!r->initialize(d))return false;r->owner->scheduleService();r->owner->attachPacer();return true;};
		r.d.deinit=[](GBASIODriver* d){auto* r=static_cast<Radio*>(reinterpret_cast<GBASIORFU*>(d));r->owner->detachPacer();if(d->p)mTimingDeschedule(&d->p->p->timing,&r->owner->service);if(r->deinitialize)r->deinitialize(d);};
		r.d.writeRCNT = [](GBASIODriver* d, uint16_t value) {
			auto* r = static_cast<Radio*>(reinterpret_cast<GBASIORFU*>(d)); r->owner->pump();
			auto result = r->rcnt(d, value); r->owner->normalize(); return result;
		};
		r.d.reset = [](GBASIODriver* d) {
			auto* r = static_cast<Radio*>(reinterpret_cast<GBASIORFU*>(d)); r->reset(d); r->owner->normalize(); r->owner->scheduleService();
		};
		r.event.callback = [](mTiming* timing, void* context, uint32_t late) {
			auto* r = static_cast<Radio*>(static_cast<GBASIORFU*>(context)); auto* self = r->owner;
			self->pump();
			// Only an outstanding on-air exchange extends the adapter wait. Idle
			// polling/configuration retains the existing RFU timeout behavior.
			if (!self->outgoing.empty()) r->waitStarted = r->cycles;
			r->eventFn(timing, context, late);
		};
		normalize();
	}
	~Impl() { for (auto& r : radios) GBASIORFUDestroy(&r); GBARFURoomDeinit(&room); }
	void error(const QString& text) {
		if (faulted.exchange(true)) return;
		QMetaObject::invokeMethod(q, [parent=q,text]() { emit parent->failed(text); }, Qt::QueuedConnection);
	}
	void send(QJsonObject object, int target = -1, quint16 targetId = 0) {
		if (stopped || faulted) return;
		object["session"] = session; object["id"] = int(own().id);
		object["to"] = target; if (target >= 0) object["target"] = int(targetId);
		emit q->packet(object);
	}
	void state(bool force = false) {
		const auto& p = own(); QJsonArray broadcast, children;
		for (auto word : p.broadcast) broadcast.append(double(word));
		for (auto child : p.children) children.append(child);
		QJsonObject object{{"op","state"},{"hosting",p.hosting},{"open",p.open},{"config",double(p.config)},{"broadcast",broadcast},{"children",children}};
		if (radio().d.p) { auto game = gameSync.state(radio().d.p->p); if (!game.isEmpty()) object["game"] = game; }
		auto encoded = QJsonDocument(object).toJson(QJsonDocument::Compact);
		if (!force && encoded == lastState) return;
		lastState = encoded; ++published; send(object);
	}
	void normalize() {
		if (ownId == own().id) return;
		outgoing.clear(); incoming.clear(); childDelivered = false; joinPending = false;
		clearAir();
		for (auto& replies : parentReplies) replies.clear();
		for (unsigned i = 0; i < Players; ++i) { deferred[i] = {}; drainAt[i] = readAt[i] = 0; hasRead[i] = dropOnDrain[i] = false; }
		ownId = quint16(0x1000 | ((++generation & 511) << 3) | (slot + 1)); own().id = ownId;
		lastState.clear(); state(true);
	}
	void disconnected(unsigned peer) {
		peerGames[peer] = {};
		deferred[peer] = {}; drainAt[peer] = 0; hasRead[peer] = dropOnDrain[peer] = false;
		auto& p = own(); bool affected = false;
		if (p.connected && p.host == int(peer)) { p.connected = p.connecting = false; p.host = p.slot = -1; p.rxSize[0] = 0; affected = true; incoming.clear(); clearAir(); childDelivered = false; }
		for (unsigned i = 0; i < 4; ++i) if (p.children[i] == int(peer)) { p.children[i] = -1; p.rxSize[i] = 0; parentReplies[i].clear(); affected = true; }
		if (affected) { outgoing.clear(); p.disconnected = true; state(); }
		if (joinPending && joinPeer == peer) joinPending = false;
	}
	void startFrame() {
		if (outgoing.empty() || outgoing.front().sent) return;
		auto& f = outgoing.front(); auto& p = own(); f.sent = true; f.opened = clock.elapsed(); f.openedUs=clock.nsecsElapsed()/1000;
		sentAtUs=quint64(f.openedUs);sentSequence=f.sequence;
		for (unsigned i = 0; i < 4; ++i) if (p.children[i] >= 0) {
			unsigned peer = unsigned(p.children[i]); if (!room.peers[peer].present) continue;
			f.mask |= 1U << i; f.ids[i] = room.peers[peer].id;
			send({{"op","frame"},{"sequence",double(f.sequence)},{"slot",int(i)},{"data",QString::fromLatin1(f.data.toBase64())}}, int(peer), f.ids[i]); ++framesSent;
		}
		if (!f.mask) finishFrame();
	}
	void finishFrame() {
		auto& p = own(); auto& f = outgoing.front();
  quint64 duration=quint64(clock.nsecsElapsed()/1000-f.openedUs);++roundTrips;roundTripUs+=duration;maxRoundTripUs=std::max(maxRoundTripUs.load(),duration);
		for (unsigned i = 0; i < 4; ++i) if (!f.replies[i].isEmpty()) {
			if (parentReplies[i].size() >= QueueLimit) { error(tr("Pokemon radio parent receive queue overflow")); return; }
			parentReplies[i].push_back(f.replies[i]);
		}
		loadParentMailbox();
		outgoing.pop_front();
		// A waiting send completes only after ITS transmission, including every
		// earlier queued send. Exposing an older acknowledgement here lets the
		// game shut down before its final ready-to-close packet reaches peers.
		if (outgoing.empty()) p.dataEvent = true;
		else startFrame();
	}
	void loadParentMailbox() {
		auto& p = own();
		for (unsigned i = 0; i < 4; ++i) if (!p.rxSize[i] && !parentReplies[i].empty()) {
			auto data = parentReplies[i].front(); parentReplies[i].pop_front();
			memcpy(p.rx[i], data.constData(), size_t(data.size())); p.rxSize[i] = uint8_t(data.size());
		}
	}
	void deliverChild() {
		if (childDelivered || incoming.empty()) return;
		auto& f = incoming.front(); auto& p = own();
		memcpy(p.rx[0], f.data.constData(), size_t(f.data.size())); p.rxSize[0] = uint8_t(f.data.size()); p.dataEvent = true; childDelivered = true;
		// The adapter acknowledges on-air reception. The GBA's later 0x26 read
		// is not a second network round trip. Keep this mailbox until that read;
		// a following frame cannot be acknowledged over an unread mailbox.
		if (!f.acknowledged) {
   auto ack=acknowledge(f);
   if(!ack.isEmpty()){++returnsSent;emit q->packet(ack);}
  }
	}
	void completed(const GBARFURadio& before) {
		++commands; normalize(); auto& r = radio(); auto& p = own();
		if ((r.output[0] & 255) == 0xee) { state(); return; }
		switch (r.command) {
		case 0x1f:
			for (unsigned i = 0; i < Players; ++i) if (i != slot && room.peers[i].present && room.peers[i].id == p.target) {
				joinPending = true; joinPeer = i; joinId = p.target; send({{"op","join"}}, int(i), joinId); break;
			}
			break;
		case 0x24: case 0x25: case 0x37:
			if (p.hosting) {
				// RFU non-waiting sends update the pending transmit mailbox. A
				// 60 Hz game must not accumulate stale unsent broadcasts behind a
				// slower network exchange. Never replace the in-flight/readable one.
				if (r.command == 0x24 && outgoing.size() > 1 && !outgoing.back().sent && outgoing.back().nonWaiting) outgoing.pop_back();
				if (outgoing.size() >= QueueLimit) { error(tr("Pokemon radio transmit queue overflow")); break; }
				ParentFrame f; f.sequence = ++nextFrame; f.nonWaiting = r.command == 0x24; f.data = QByteArray(reinterpret_cast<const char*>(p.tx), p.txSize);
				outgoing.push_back(f); queueHighWater = std::max(queueHighWater.load(), unsigned(outgoing.size()));
				// The shared local _send has already prepared a data event. This
				// online exchange completes only after remote radios acknowledge it.
				p.dataEvent = r.command == 0x24 && before.dataEvent;
				startFrame();
			} else if (p.connected && p.txSize) {
    std::lock_guard<std::mutex> airLock(airMutex);
				if (r.command == 0x24 && !childTx.empty() && childTx.back().nonWaiting) childTx.pop_back();
				if (childTx.size() >= QueueLimit) { error(tr("Pokemon radio child transmit queue overflow")); break; }
				childTx.push_back({QByteArray(reinterpret_cast<const char*>(p.tx), p.txSize),r.command == 0x24});
				p.txSize = 0;
				queueHighWater = std::max(queueHighWater.load(),unsigned(childTx.size()));
			}
			break;
		case 0x26:
			if (p.hosting) loadParentMailbox();
			if (childDelivered && !incoming.empty()) {
				auto f = incoming.front(); incoming.pop_front(); childDelivered = false; releaseAir();
				readAt[f.source] = radio().cycles; hasRead[f.source] = true;
				if (!deferred[f.source].isEmpty()) drainAt[f.source] = radio().cycles + DrainCycles;
				deliverChild();
			}
			break;
		case 0x30:
			if (before.connected && !p.connected && before.host >= 0) send({{"op","drop"}}, before.host, room.peers[before.host].id);
			for (unsigned i = 0; i < 4; ++i) if (before.children[i] >= 0 && p.children[i] < 0) send({{"op","drop"}}, before.children[i], room.peers[before.children[i]].id);
			outgoing.clear(); incoming.clear(); childDelivered = false; joinPending = false;
			clearAir();
			for (auto& replies : parentReplies) replies.clear();
			break;
		default: break;
		}
		state();
	}
	void apply(unsigned sender, const QJsonObject& object, bool drained = false, bool acknowledged = false) {
		auto op = object["op"].toString(); auto& p = own(); auto& other = room.peers[sender];
		unsigned id = unsigned(object["id"].toInt());
		// An acknowledged final frame must remain readable even if the parent
		// immediately disconnects/resets. Deliver link loss after its pending
		// mailbox and two local frames for the game's completion callback.
		if (!drained && p.connected && p.host == int(sender) &&
			(op == "drop" || (op == "state" && other.id != id) || !deferred[sender].isEmpty()) &&
			(op == "state" || op == "drop")) {
			bool unread = !incoming.empty();
			bool recent = hasRead[sender] && radio().cycles - readAt[sender] < DrainCycles;
			if (unread || recent || !deferred[sender].isEmpty()) {
				if (op == "drop") dropOnDrain[sender] = true;
				deferred[sender] = object;
				if (!unread && !drainAt[sender]) drainAt[sender] = readAt[sender] + DrainCycles;
				return;
			}
		}
		if (op == "state") {
			if (other.id != id) { disconnected(sender); lastReceived[sender] = 0; }
			other.present = true; other.id = uint16_t(id); other.hosting = object["hosting"].toBool(); other.open = object["open"].toBool(); other.config = quint32(object["config"].toDouble());
			auto broadcast = object["broadcast"].toArray(), children = object["children"].toArray();
			for (unsigned i = 0; i < 6; ++i) other.broadcast[i] = quint32(broadcast[int(i)].toDouble());
			for (unsigned i = 0; i < 4; ++i) other.children[i] = children[int(i)].toInt();
			peerGames[sender] = PokemonGameSync::decode(object["game"].toObject());
			return;
		}
		if (id != other.id || !other.present || unsigned(object["target"].toInt()) != p.id) return; // stale radio generation
		if (op == "join") {
			if (!p.hosting || !p.open) return;
			int allocated = -1;
			for (unsigned i = 0; i < 4 - ((p.config >> 16) & 3); ++i) if (p.children[i] == int(sender)) { allocated = int(i); break; }
			if (allocated < 0) for (unsigned i = 0; i < 4 - ((p.config >> 16) & 3); ++i) if (p.children[i] < 0) { allocated = int(i); break; }
			if (allocated < 0) return;
			p.children[allocated] = int(sender); other.host = int(slot); other.slot = allocated; other.connected = true;
			send({{"op","accept"},{"slot",allocated}}, int(sender), other.id); state(); return;
		}
		if (op == "accept") {
			if (!joinPending || joinPeer != sender || joinId != id) return;
			p.host = int(sender); p.slot = object["slot"].toInt(); p.connected = true; other.children[p.slot] = int(slot); joinPending = false; connectAir(); return;
		}
		if (op == "drop") { disconnected(sender); return; }
		if (op == "frame") {
			if (!p.connected || p.host != int(sender) || p.slot != object["slot"].toInt()) return;
			unsigned sequence = unsigned(object["sequence"].toDouble());
			if (sequence <= lastReceived[sender]) { error(tr("Repeated Pokemon radio frame")); return; }
			if (incoming.size() >= QueueLimit) { error(tr("Pokemon radio receive queue overflow")); return; }
			lastReceived[sender] = sequence; QByteArray data; bytes(object["data"], data, 87);
			incoming.push_back({sender,sequence,uint16_t(id),data,acknowledged}); ++framesReceived; deliverChild(); return;
		}
		if (op == "return") {
			if (!p.hosting || outgoing.empty()) return;
			auto& f = outgoing.front(); if (unsigned(object["sequence"].toDouble()) != f.sequence) { error(tr("Out-of-order Pokemon radio acknowledgement")); return; }
			int channel = -1;
			for (unsigned i = 0; i < 4; ++i) if (p.children[i] == int(sender) && f.ids[i] == id && (f.mask & (1U << i))) channel = int(i);
			if (channel < 0 || (f.acknowledged & (1U << channel))) { error(tr("Invalid Pokemon radio acknowledgement")); return; }
			bytes(object["data"], f.replies[channel], 16); f.acknowledged |= 1U << channel; ++returnsReceived;
			if (f.acknowledged == f.mask) {
				finishFrame();
			}
		}
	}
	void pump() {
		if (stopped || faulted) return;
		std::deque<Incoming> pending;
		{ std::lock_guard<std::mutex> lock(inboxMutex); pending.swap(inbox); }
		for (const auto& message : pending) {
			if (message.sender == Players) {
				unsigned mask = unsigned(message.data["mask"].toInt()); members = mask;
				for (unsigned i = 0; i < Players; ++i) if (i != slot && !(mask & (1U << i))) { disconnected(i); room.peers[i].present = false; lastReceived[i] = 0; }
				state(true);
			} else apply(message.sender, message.data, false, message.acknowledged);
		}
		for (unsigned i = 0; i < Players; ++i) if (!deferred[i].isEmpty() && drainAt[i] && radio().cycles >= drainAt[i] && incoming.empty()) {
			auto object = deferred[i]; bool dropped = dropOnDrain[i]; deferred[i] = {}; drainAt[i] = 0; dropOnDrain[i] = false;
			if (dropped) disconnected(i);
			apply(i, object, true);
		}
		unsigned linked = 0; auto& p = own();
		if (p.connected && p.host >= 0) linked |= 1U << unsigned(p.host);
		if (p.hosting) for (int child : p.children) if (child >= 0) linked |= 1U << unsigned(child);
		if (radio().d.p && gameSync.tick(radio().d.p->p,peerGames,linked)) state(true);
		if (!outgoing.empty() && outgoing.front().sent && clock.elapsed() - outgoing.front().opened > 5000) error(tr("Pokemon radio exchange timed out waiting for the other game"));
	}
};
PokemonRadio::PokemonRadio(unsigned slot, const QString& session, QObject* parent,CoreController* c) : QObject(parent), m(new Impl(this,slot,session,c)) {
 if(c)connect(c,&CoreController::fastForwardChanged,this,[this,c](bool enabled){if(!m->paced)return;CoreController::Interrupter held(c);auto& sync=c->thread()->impl->sync;m->restoreAudio=sync.audioWait;m->restoreVideo=sync.videoFrameWait;m->unlimited=(enabled&&!sync.audioWait&&!sync.videoFrameWait)||(!c->audioSync()&&!c->videoSync());sync.audioWait=false;sync.videoFrameWait=false;m->ready.notify_all();});
}
PokemonRadio::~PokemonRadio() = default;
GBASIODriver* PokemonRadio::driver() { return &m->radio().d; }
void PokemonRadio::stop() { m->stopped = true; m->ready.notify_all(); }
bool PokemonRadio::validPacket(const QJsonObject& o) {
	quint32 id, target, value; if (!number(o["id"], id, 65535) || !id || o["session"].toString().size() != 64) return false;
	auto op = o["op"].toString();
	if (op == "state") {
		if (o.contains("game") && (!o["game"].isObject() || !PokemonGameSync::valid(o["game"].toObject()))) return false;
		if (o["to"].toInt(0) != -1 || !o["hosting"].isBool() || !o["open"].isBool() || !number(o["config"], value, 0xffffffff)) return false;
		auto b = o["broadcast"].toArray(), c = o["children"].toArray(); if (b.size() != 6 || c.size() != 4) return false;
		for (auto word : b) if (!number(word, value, 0xffffffff)) return false;
		unsigned mask = 0;
		for (auto child : c) { double n = child.toDouble(-2); if (!child.isDouble() || std::floor(n) != n || n < -1 || n >= Players) return false; if (n >= 0) { if (mask & (1U << int(n))) return false; mask |= 1U << int(n); } }
		return true;
	}
	if (!number(o["to"], target, Players-1) || !number(o["target"], value, 65535) || !value) return false;
	if (op == "join" || op == "drop") return true;
	if (op == "accept") return number(o["slot"], value, 3);
	if (op != "frame" && op != "return") return false;
	if (!number(o["sequence"], value) || !value) return false;
	if (op == "frame" && !number(o["slot"], value, 3)) return false;
	QByteArray data; return bytes(o["data"], data, op == "frame" ? 87 : 16);
}
void PokemonRadio::receive(unsigned sender, const QJsonObject& object) {
	if (m->stopped || sender >= Players || sender == m->slot) return;
	if (!validPacket(object) || object["session"].toString() != m->session) { m->error(tr("Invalid Pokemon radio packet")); return; }
	if(object["op"].toString()=="return"&&unsigned(object["sequence"].toDouble())==m->sentSequence.load()){++m->transportReturns;m->transportUs+=quint64(m->clock.nsecsElapsed()/1000)-m->sentAtUs.load();}
	std::lock_guard<std::mutex> lock(m->inboxMutex);
	// A game stops touching its adapter during menus, saving and solo play.
	// Advertisements describe the current radio; they are not a FIFO of game
	// packets. Keep the newest one until the next SPI access. Do not move a
	// state update across a data packet from that sender (generation ordering).
	if (object["op"].toString() == "state") {
		for (auto it = m->inbox.end(); it != m->inbox.begin();) {
			--it;
			if (it->sender != sender) continue;
			if (it->data["op"].toString() == "state") m->inbox.erase(it);
			break;
		}
	}
	if (m->inbox.size() >= 512) { m->error(tr("Pokemon radio input queue overflow")); return; }
	bool acknowledged=object["op"].toString()=="frame" && m->acknowledgeAir(sender,object);
 m->inbox.push_back({sender,object,acknowledged});
 m->ready.notify_one();
}
void PokemonRadio::membership(unsigned mask) {
	std::lock_guard<std::mutex> lock(m->inboxMutex);
	// Deduplicate repeats, but retain leave/rejoin transitions even if both
	// arrive while the game is saving. A replacement may reuse a radio ID.
	if (m->lastMembership == mask) return;
	m->lastMembership = mask;
	if (m->inbox.size() >= 512) { m->error(tr("Pokemon radio input queue overflow")); return; }
	m->inbox.push_back({Players,{{"mask",int(mask)}}});
	m->ready.notify_one();
}
QJsonObject PokemonRadio::diagnostics() const {
	return {{"running",!m->stopped && !m->faulted},{"emulatedConsoles",1},{"slot",int(m->slot)},{"membersMask",int(m->members.load())},
		{"fieldBarrierAssists",int(m->gameSync.assists())},
		{"frameClock",m->paced},
  {"airAcknowledgements",double(m->airAcknowledgements.load())},{"radioRoundTrips",double(m->roundTrips.load())},
  {"radioMeanRttMs",m->roundTrips ? double(m->roundTripUs.load())/m->roundTrips.load()/1000.0 : 0.0},
  {"radioMaxRttMs",double(m->maxRoundTripUs.load())/1000.0},
  {"transportMeanMs",m->transportReturns ? double(m->transportUs.load())/m->transportReturns.load()/1000.0 : 0.0},{"serviceTicks",double(m->serviceTicks.load())},
		{"commands",double(m->commands.load())},{"advertisements",double(m->published.load())},{"framesSent",double(m->framesSent.load())},
		{"framesReceived",double(m->framesReceived.load())},{"returnsSent",double(m->returnsSent.load())},{"returnsReceived",double(m->returnsReceived.load())},{"queueHighWater",int(m->queueHighWater.load())}};
}
void PokemonRadio::diagnosticPump() { m->pump(); }
QVector<uint32_t> PokemonRadio::diagnosticCommand(unsigned command, const QVector<uint32_t>& args) {
	m->pump(); auto before = m->own(); auto& r = m->radio(); r.phase = RFU_COMMAND;
	bool hidden[Players]{};
	if (m->joinPending && !m->own().connected) for (unsigned i = 0; i < Players; ++i) if (i != m->slot) { hidden[i] = m->room.peers[i].hosting; m->room.peers[i].hosting = false; }
	GBARFUExchange(&r, 0x99660000 | unsigned(args.size()) << 8 | command);
	for (auto word : args) GBARFUExchange(&r, word);
	for (unsigned i = 0; i < Players; ++i) if (hidden[i]) m->room.peers[i].hosting = true;
	m->completed(before);
	QVector<uint32_t> result; while (r.phase == RFU_REPLY) result.append(GBARFUExchange(&r, 0x80000000)); return result;
}
}
