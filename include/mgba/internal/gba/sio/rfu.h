/* SPDX-License-Identifier: MPL-2.0 */
#ifndef GBA_SIO_RFU_H
#define GBA_SIO_RFU_H

#include <mgba/gba/interface.h>
#include <mgba-util/threading.h>

CXX_GUARD_START

#define GBA_RFU_PLAYERS 5
#define GBA_RFU_LOCAL_PLAYERS 5
#define GBA_RFU_WORDS 32

/* Optional whole-command relay. The room mutex protects replies and events.
 * Socket I/O remains outside the emulation core. One local radio per client. */
struct GBARFUNetwork {
	void* context;
	void (*command)(void*, unsigned token, unsigned command, unsigned count, const uint32_t*);
	void (*wait)(void*, bool waiting);
	int index;
	unsigned sequence, replyToken, replySize;
	uint32_t reply[GBA_RFU_WORDS];
	uint32_t events[64];
	unsigned eventRead, eventWrite;
};

/* A room is an in-process radio medium. Its mutex protects every radio field;
 * serial state and timing events are owned by the individual emulation thread. */
struct GBARFURadio {
	bool present, hosting, open, searching, connecting, connected;
	uint16_t id, target;
	unsigned scanCursor;
	uint32_t config, broadcast[6];
	int host, slot, children[4];
	uint8_t tx[88], rx[4][88], txSize, rxSize[4];
	bool dataEvent, disconnected;
};

struct GBARFURoom {
	Mutex mutex;
	struct GBARFURadio peers[GBA_RFU_PLAYERS];
	uint16_t nextId;
	unsigned localLimit;
	struct GBARFUNetwork* network;
};

enum GBARFUPhase {
	RFU_HANDSHAKE, RFU_COMMAND, RFU_ARGUMENTS, RFU_REPLY, RFU_WAIT,
	RFU_EVENT_ACK
};

struct GBASIORFU {
	struct GBASIODriver d;
	struct GBARFURoom* room;
	int index;
	enum GBARFUPhase phase;
	uint32_t previous, input[GBA_RFU_WORDS], output[GBA_RFU_WORDS];
	unsigned command, expected, received, outputSize, outputPosition;
	unsigned eventCommand;
	bool firstWord, waitAfterReply, resetHigh, pendingTransfer;
	bool networkPending, networkReadWaiting;
	unsigned networkToken;
	uint64_t cycles, waitStarted;
	uint32_t transferData;
	struct mTimingEvent event;
};

void GBARFURoomInit(struct GBARFURoom*);
void GBARFURoomDeinit(struct GBARFURoom*);
bool GBASIORFUCreate(struct GBASIORFU*, struct GBARFURoom*);
void GBASIORFUDestroy(struct GBASIORFU*);
void GBASIORFUReset(struct GBASIORFU*);

/* Protocol entry points are also used by the hardware-register test harness. */
uint32_t GBARFUExchange(struct GBASIORFU*, uint32_t word);
bool GBARFUPoll(struct GBASIORFU*, uint32_t* word);
void GBARFUAdvance(struct GBASIORFU*, uint32_t cycles);

CXX_GUARD_END
#endif
