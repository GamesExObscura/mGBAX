/* SPDX-License-Identifier: MPL-2.0
 * Experimental local Wireless Adapter emulation. Protocol references and
 * limitations are recorded in doc/wireless-adapter.md. */
#include <mgba/internal/gba/sio/rfu.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/sio.h>

#define RFU_IDLE 0x80000000U
#define RFU_HEADER 0x99660000U
#define RFU_FRAME_CYCLES 280896U

static struct GBARFURadio* _radio(struct GBASIORFU* r) {
	return &r->room->peers[r->index];
}

static unsigned _capacity(const struct GBARFURadio* p) {
	return 4 - ((p->config >> 16) & 3);
}

static int _slot(const struct GBARFURadio* p) {
	if (!p->open) return 255;
	unsigned i;
	for (i = 0; i < _capacity(p); ++i) if (p->children[i] < 0) return i;
	return 255;
}

/* Must be called with the room locked. Peer indices never escape the room. */
static void _rfuDisconnect(struct GBASIORFU* r, unsigned mask) {
	struct GBARFURadio* p = _radio(r);
	if (!p->present) return;
	if (p->hosting) {
		unsigned i;
		for (i = 0; i < 4; ++i) {
			int child = p->children[i];
			if (!(mask & (1U << i)) || child < 0) continue;
			struct GBARFURadio* q = &r->room->peers[child];
			q->connected = false;
			q->host = -1;
			q->disconnected = true;
			q->txSize = q->rxSize[0] = 0;
			p->children[i] = -1;
			p->rxSize[i] = 0;
		}
	} else if (p->connected && p->host >= 0 && (mask & (1U << p->slot))) {
		struct GBARFURadio* host = &r->room->peers[p->host];
		host->children[p->slot] = -1;
		host->rxSize[p->slot] = 0;
		p->host = -1;
		p->connected = p->connecting = false;
		p->txSize = p->rxSize[0] = 0;
	}
}

static void _resetRadio(struct GBASIORFU* r) {
	struct GBARFURadio* p = _radio(r);
	_rfuDisconnect(r, 15);
	memset(p, 0, sizeof(*p));
	p->present = true;
	p->id = ++r->room->nextId;
	if (!p->id) p->id = ++r->room->nextId;
	p->host = -1;
	p->slot = -1;
	unsigned i;
	for (i = 0; i < 4; ++i) p->children[i] = -1;
}

void GBARFURoomInit(struct GBARFURoom* room) {
	memset(room, 0, sizeof(*room));
	MutexInit(&room->mutex);
	room->nextId = 0x1000;
	room->localLimit = GBA_RFU_LOCAL_PLAYERS;
}

void GBARFURoomDeinit(struct GBARFURoom* room) {
	MutexDeinit(&room->mutex);
}

void GBASIORFUReset(struct GBASIORFU* r) {
	if (r->d.p) mTimingDeschedule(&r->d.p->p->timing, &r->event);
	r->phase = RFU_HANDSHAKE;
	r->firstWord = true;
	r->previous = 0;
	r->expected = r->received = r->outputSize = r->outputPosition = 0;
	r->waitAfterReply = r->pendingTransfer = false;
	r->networkPending = r->networkReadWaiting = false;
	MutexLock(&r->room->mutex);
	_resetRadio(r);
	if (r->room->network) {
		struct GBARFUNetwork* net = r->room->network;
		net->replyToken = net->eventRead = net->eventWrite = 0;
		net->command(net->context, 0, 0xFFFF, 0, NULL);
	}
	MutexUnlock(&r->room->mutex);
}

void GBASIORFUDestroy(struct GBASIORFU* r) {
	if (!r->room || r->index < 0) return;
	if (r->d.p) mTimingDeschedule(&r->d.p->p->timing, &r->event);
	MutexLock(&r->room->mutex);
	_rfuDisconnect(r, 15);
	_radio(r)->present = false;
	MutexUnlock(&r->room->mutex);
	r->index = -1;
	r->room = NULL;
}

static void _error(struct GBASIORFU* r, unsigned reason) {
	r->output[0] = RFU_HEADER | 0x1EE;
	r->output[1] = reason;
	r->outputSize = 2;
	r->waitAfterReply = false;
}

static void _append(struct GBASIORFU* r, uint32_t word) {
	if (r->outputSize < GBA_RFU_WORDS) r->output[r->outputSize++] = word;
}

static void _slots(struct GBASIORFU* r, const struct GBARFURadio* p) {
	unsigned i;
	for (i = 0; i < 4; ++i) {
		int child = p->children[i];
		if (child >= 0 && r->room->peers[child].present) {
			_append(r, (i << 16) | r->room->peers[child].id);
		}
	}
}

static void _broadcasts(struct GBASIORFU* r) {
	unsigned i, j, count = 0;
	for (i = 0; i < GBA_RFU_PLAYERS && count < 4; ++i) {
		unsigned index = (_radio(r)->scanCursor + i) % GBA_RFU_PLAYERS;
		const struct GBARFURadio* p = &r->room->peers[index];
		if ((int) index == r->index || !p->present || !p->hosting || !p->open) continue;
		_append(r, p->id | ((unsigned) _slot(p) << 16));
		for (j = 0; j < 6; ++j) _append(r, p->broadcast[j]);
		++count;
	}
}

static void _send(struct GBASIORFU* r, struct GBARFURadio* p, bool repeat) {
	unsigned size = p->hosting ? (r->input[0] & 127) :
		(p->connected ? ((r->input[0] >> (8 + p->slot * 5)) & 31) : 0);
	if (repeat) size = p->txSize;
	if (size > (p->hosting ? 87U : 16U) || (!p->hosting && !p->connected)) {
		_error(r, 1);
		return;
	}
	if (!repeat) {
		unsigned supplied = (r->expected - 1) * 4;
		if (supplied < size && !(r->expected == 1 && size <= 4)) {
			_error(r, 1);
			return;
		}
		unsigned i;
		for (i = 0; i < size && i < supplied; ++i) p->tx[i] = r->input[1 + i / 4] >> ((i % 4) * 8);
		p->txSize = size;
	}
	if (!p->hosting) return; /* Client payload is clocked by the next host send. */
	unsigned i;
	for (i = 0; i < 4; ++i) {
		if (p->children[i] < 0) continue;
		struct GBARFURadio* q = &r->room->peers[p->children[i]];
		memcpy(q->rx[0], p->tx, size);
		q->rxSize[0] = size;
		q->dataEvent = true;
		if (q->txSize) {
			memcpy(p->rx[i], q->tx, q->txSize);
			p->rxSize[i] = q->txSize;
			q->txSize = 0;
		}
	}
	p->dataEvent = true;
}

static void _receive(struct GBASIORFU* r, struct GBARFURadio* p) {
	uint8_t bytes[4 * 88] = {0};
	uint32_t header = 0;
	unsigned size = 0, i;
	for (i = 0; i < (p->hosting ? 4U : 1U); ++i) {
		unsigned n = p->rxSize[i];
		header |= n << (p->hosting ? (8 + i * 5) : 0);
		memcpy(bytes + size, p->rx[i], n);
		size += n;
		p->rxSize[i] = 0;
	}
	_append(r, header);
	for (i = 0; i < size; i += 4) {
		_append(r, (uint32_t) bytes[i] | ((uint32_t) bytes[i + 1] << 8) |
			((uint32_t) bytes[i + 2] << 16) | ((uint32_t) bytes[i + 3] << 24));
	}
}

static bool _length(struct GBASIORFU* r, unsigned n) {
	if (r->expected == n) return true;
	_error(r, 1);
	return false;
}

/* Command execution happens only after the full argument list has arrived. */
static void _execute(struct GBASIORFU* r) {
	r->outputSize = 1;
	r->outputPosition = 0;
	r->output[0] = 0;
	r->waitAfterReply = false;
	r->phase = RFU_REPLY;
	if (r->room->network) {
		struct GBARFUNetwork* net = r->room->network;
		MutexLock(&r->room->mutex);
		r->networkToken = ++net->sequence;
		MutexUnlock(&r->room->mutex);
		r->networkPending = true;
		r->outputSize = 0;
		net->command(net->context, r->networkToken, r->command, r->expected, r->input);
		return;
	}
	MutexLock(&r->room->mutex);
	struct GBARFURadio* p = _radio(r);
	unsigned i;
	switch (r->command) {
	case 0x10:
		if (_length(r, 0)) _resetRadio(r);
		break;
	case 0x11: {
		uint32_t levels = 0;
		for (i = 0; i < 4; ++i) {
			if ((p->hosting && p->children[i] >= 0) || (p->connected && p->slot == (int) i)) levels |= 0xFFU << (8 * i);
		}
		_append(r, levels);
		break;
	}
	case 0x12: _append(r, 0x00830117); break;
	case 0x13:
		_append(r, p->hosting ? ((p->open ? 2U : 1U) << 24) | p->id :
			p->connected ? (5U << 24) | ((1U << p->slot) << 16) | p->id :
			p->connecting ? (4U << 24) | p->id : p->searching ? (3U << 24) : 0);
		break;
	case 0x14:
		_append(r, p->hosting ? _slot(p) : 255);
		if (p->hosting) _slots(r, p);
		break;
	case 0x15:
		for (i = 0; i < 6; ++i) _append(r, p->broadcast[i]);
		if (p->hosting) _append(r, p->config);
		_append(r, 0x101);
		break;
	case 0x16:
		if (_length(r, 6)) memcpy(p->broadcast, r->input, sizeof(p->broadcast));
		break;
	case 0x17:
		if (_length(r, 1)) p->config = r->input[0];
		break;
	case 0x19:
		if (p->connected || p->connecting || p->searching) _error(r, 1);
		else { p->hosting = p->open = true; }
		break;
	case 0x1A:
	case 0x1B:
		if (!p->hosting || !p->open) _error(r, 1);
		else {
			_slots(r, p);
			if (r->command == 0x1B) {
				p->open = false;
				if (r->outputSize == 1) p->hosting = false;
			}
		}
		break;
	case 0x1C:
		if (p->hosting || p->connected) _error(r, 1);
		else p->searching = true;
		break;
	case 0x1D:
	case 0x1E:
		if (!p->searching) _error(r, 1);
		else { _broadcasts(r); if (r->command == 0x1E) { p->searching = false; p->scanCursor = (p->scanCursor + 4) % GBA_RFU_PLAYERS; } }
		break;
	case 0x1F:
		if (!_length(r, 1)) break;
		if (p->hosting || p->searching || p->connected) { _error(r, 1); break; }
		p->target = r->input[0];
		p->connecting = true;
		break;
	case 0x20:
	case 0x21:
		if (!p->connecting && !p->connected) { _error(r, 1); break; }
		if (!p->connected) {
			for (i = 0; i < GBA_RFU_PLAYERS; ++i) {
				struct GBARFURadio* host = &r->room->peers[i];
				if ((int) i == r->index || !host->present || !host->hosting || host->id != p->target) continue;
				int slot = _slot(host);
				if (slot == 255) break;
				host->children[slot] = r->index;
				p->host = i;
				p->slot = slot;
				p->connected = true;
				break;
			}
		}
		_append(r, p->connected ? p->id | ((unsigned) p->slot << 16) : 0x01000000U);
		if (r->command == 0x21) p->connecting = false;
		break;
	case 0x24:
	case 0x25:
		if (!r->expected) { _error(r, 1); break; }
		_send(r, p, false);
		r->waitAfterReply = r->command == 0x25 && !r->output[0];
		break;
	case 0x26: _receive(r, p); break;
	case 0x27: r->waitAfterReply = true; break;
	case 0x37:
		if (!p->hosting) _error(r, 1);
		else { _send(r, p, true); r->waitAfterReply = true; }
		break;
	case 0x30:
		if (_length(r, 1)) _rfuDisconnect(r, r->input[0] & 15);
		break;
	case 0x3D:
		_resetRadio(r);
		break;
	default: _error(r, 2); break;
	}
	MutexUnlock(&r->room->mutex);
	if (!r->output[0]) r->output[0] = RFU_HEADER | ((r->outputSize - 1) << 8) | (r->command | 0x80);
}

uint32_t GBARFUExchange(struct GBASIORFU* r, uint32_t word) {
	switch (r->phase) {
	case RFU_HANDSHAKE: {
		/* Sio32IDInit may clock stale data before sending the first NI word.
		 * That dummy transfer must not consume the initial zero response. */
		if (r->firstWord) {
			if ((word & 0xFFFF) == 0x494E) {
				r->previous = word;
				r->firstWord = false;
			}
			return 0;
		}
		uint32_t reply = (word << 16) | ((~r->previous) & 0xFFFF);
		r->previous = word;
		if (word == 0xB0BB8001) r->phase = RFU_COMMAND;
		return reply;
	}
	case RFU_COMMAND:
		if ((word >> 16) != 0x9966) return RFU_IDLE;
		r->command = word & 255;
		r->expected = (word >> 8) & 255;
		r->received = 0;
		if (r->expected) r->phase = RFU_ARGUMENTS;
		else _execute(r);
		return RFU_IDLE;
	case RFU_ARGUMENTS:
		if (r->received < GBA_RFU_WORDS) r->input[r->received] = word;
		if (++r->received == r->expected) {
			if (r->expected > GBA_RFU_WORDS) {
				r->outputPosition = 0;
				_error(r, 1);
				r->phase = RFU_REPLY;
			} else _execute(r);
		}
		return RFU_IDLE;
	case RFU_REPLY: {
		uint32_t reply = r->output[r->outputPosition++];
		if (r->outputPosition == r->outputSize) {
			r->phase = r->waitAfterReply ? RFU_WAIT : RFU_COMMAND;
			r->waitStarted = r->cycles;
		}
		return reply;
	}
	case RFU_EVENT_ACK:
		if (word == (RFU_HEADER | (r->eventCommand | 0x80))) r->phase = RFU_COMMAND;
		return RFU_IDLE;
	case RFU_WAIT:
		return RFU_IDLE;
	}
	return RFU_IDLE;
}

void GBARFUAdvance(struct GBASIORFU* r, uint32_t cycles) { r->cycles += cycles; }

bool GBARFUPoll(struct GBASIORFU* r, uint32_t* word) {
	if (r->phase != RFU_WAIT) return false;
	if (r->room->network) {
		struct GBARFUNetwork* net = r->room->network;
		MutexLock(&r->room->mutex);
		bool available = net->eventRead != net->eventWrite;
		if (available) *word = net->events[net->eventRead++ % 64];
		MutexUnlock(&r->room->mutex);
		if (!available) return false;
		r->eventCommand = *word & 255;
		r->phase = RFU_EVENT_ACK;
		return true;
	}
	unsigned command = 0;
	MutexLock(&r->room->mutex);
	struct GBARFURadio* p = _radio(r);
	if (p->disconnected) { command = 0x29; p->disconnected = false; }
	else if (p->dataEvent) { command = 0x28; p->dataEvent = false; }
	else if ((p->config & 255) && r->cycles - r->waitStarted >= (uint64_t) (p->config & 255) * RFU_FRAME_CYCLES) command = 0x27;
	MutexUnlock(&r->room->mutex);
	if (!command) return false;
	r->eventCommand = command;
	r->phase = RFU_EVENT_ACK;
	*word = RFU_HEADER | command;
	return true;
}

static void _event(struct mTiming* timing, void* context, uint32_t late) {
	struct GBASIORFU* r = context;
	struct GBASIO* sio = r->d.p;
	if (!GBASIONormalIsStart(sio->siocnt) || sio->mode != GBA_SIO_NORMAL_32) {
		r->pendingTransfer = false;
		return;
	}
	if (r->networkReadWaiting) {
		struct GBARFUNetwork* net = r->room->network;
		if (!net) return;
		MutexLock(&r->room->mutex);
		if (net->replyToken != r->networkToken) {
			mTimingSchedule(timing, &r->event, 2048);
			net->wait(net->context, true);
			MutexUnlock(&r->room->mutex);
			return;
		}
		r->outputSize = net->replySize;
		memcpy(r->output, net->reply, r->outputSize * sizeof(uint32_t));
		MutexUnlock(&r->room->mutex);
		r->networkPending = r->networkReadWaiting = false;
		r->waitAfterReply = r->command == 0x25 || r->command == 0x27 || r->command == 0x37;
		if ((r->output[0] & 255) == 0xEE) r->waitAfterReply = false;
		r->transferData = GBARFUExchange(r, r->transferData);
		r->pendingTransfer = true;
	}
	if (!r->pendingTransfer) {
		GBARFUAdvance(r, 2048);
		if (!GBARFUPoll(r, &r->transferData)) {
			mTimingSchedule(timing, &r->event, 2048);
			return;
		}
	}
	r->pendingTransfer = false;
	/* With the adapter driving the clock the SDK waits for SI low first,
	 * then raises SO and waits for SI high. Master-clock transfers use the
	 * opposite first level. */
	sio->siocnt = (sio->siocnt & 1) ? GBASIONormalFillSi(sio->siocnt) : GBASIONormalClearSi(sio->siocnt);
	GBASIONormal32FinishTransfer(sio, r->transferData, late);
}

static bool _init(struct GBASIODriver* driver) { UNUSED(driver); return true; }
static void _deinit(struct GBASIODriver* driver) {
	struct GBASIORFU* r = (struct GBASIORFU*) driver;
	if (driver->p) mTimingDeschedule(&driver->p->p->timing, &r->event);
	if (r->room->network) r->room->network->wait(r->room->network->context, false);
}
static void _reset(struct GBASIODriver* driver) { GBASIORFUReset((struct GBASIORFU*) driver); }
static bool _handles(struct GBASIODriver* driver, enum GBASIOMode mode) {
	UNUSED(driver);
	return mode == GBA_SIO_NORMAL_32 || mode == GBA_SIO_GPIO;
}
static int _connected(struct GBASIODriver* driver) { UNUSED(driver); return 1; }
static bool _start(struct GBASIODriver* driver) { UNUSED(driver); return false; }
static uint16_t _rcnt(struct GBASIODriver* driver, uint16_t value) {
	struct GBASIORFU* r = (struct GBASIORFU*) driver;
	bool high = (value & 0x8022) == 0x8022;
	if (high && !r->resetHigh) GBASIORFUReset(r);
	r->resetHigh = high;
	return value;
}
static uint16_t _siocnt(struct GBASIODriver* driver, uint16_t value) {
	struct GBASIORFU* r = (struct GBASIORFU*) driver;
	struct GBASIO* sio = driver->p;
	if (sio->mode != GBA_SIO_NORMAL_32) return value;
	uint16_t old = sio->siocnt;
	value = (value & ~4) | (old & 4);
	if (value & 1) {
		if ((value & 8) && !(old & 8)) value &= ~4;
	} else {
		if ((value ^ old) & 8) value = (value & ~4) | ((value & 8) >> 1);
	}
	if (!(value & 0x80)) {
		mTimingDeschedule(&sio->p->timing, &r->event);
		r->pendingTransfer = false;
	} else if (!(old & 0x80) || ((value & 1) && !(old & 1) && !r->pendingTransfer)) {
		/* Nintendo arms START with external SC, then selects internal SC
		 * without clearing START. Replace the waiting external-clock event. */
		mTimingDeschedule(&sio->p->timing, &r->event);
		uint32_t word = sio->p->memory.io[GBA_REG(SIODATA32_LO)] | ((uint32_t) sio->p->memory.io[GBA_REG(SIODATA32_HI)] << 16);
		if (r->networkPending && r->phase == RFU_REPLY) {
			r->transferData = word;
			r->networkReadWaiting = true;
			r->pendingTransfer = false;
			mTimingSchedule(&sio->p->timing, &r->event, 256);
		} else if ((value & 1) || r->phase == RFU_EVENT_ACK) {
			r->transferData = GBARFUExchange(r, word);
			r->pendingTransfer = true;
			unsigned delay = value & 2 ? 256 : 2048;
			GBARFUAdvance(r, delay);
			mTimingSchedule(&sio->p->timing, &r->event, delay);
		} else {
			r->pendingTransfer = false;
			mTimingSchedule(&sio->p->timing, &r->event, 2048);
		}
	}
	return value;
}

bool GBASIORFUCreate(struct GBASIORFU* r, struct GBARFURoom* room) {
	memset(r, 0, sizeof(*r));
	r->index = -1;
	r->room = room;
	MutexLock(&room->mutex);
	unsigned i;
	if (room->network) {
		int index = room->network->index;
		if (index >= 0 && index < GBA_RFU_PLAYERS && !room->peers[index].present) r->index = index;
	} else {
		for (i = 0; i < room->localLimit; ++i) if (!room->peers[i].present) { r->index = i; break; }
	}
	if (r->index >= 0) _resetRadio(r);
	MutexUnlock(&room->mutex);
	if (r->index < 0) return false;
	r->phase = RFU_HANDSHAKE;
	r->firstWord = true;
	r->d.init = _init;
	r->d.deinit = _deinit;
	r->d.reset = _reset;
	r->d.handlesMode = _handles;
	r->d.connectedDevices = _connected;
	r->d.writeRCNT = _rcnt;
	r->d.writeSIOCNT = _siocnt;
	r->d.start = _start;
	r->event.context = r;
	r->event.name = "Wireless Adapter SPI";
	r->event.callback = _event;
	r->event.priority = 0x80;
	return true;
}

