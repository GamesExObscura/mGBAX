/* SPDX-License-Identifier: MPL-2.0 */
#ifndef GBA_SIO_NET_CABLE_H
#define GBA_SIO_NET_CABLE_H
#include <mgba/internal/gba/sio.h>
#include <mgba-util/threading.h>
CXX_GUARD_START
enum GBANetCableOperation { NET_CABLE_ATTACH, NET_CABLE_DETACH, NET_CABLE_MODE, NET_CABLE_START, NET_CABLE_DATA, NET_CABLE_SYNC, NET_CABLE_FINISHED };
/* Transport state is protected by mutex; only the emulation thread accesses
 * its driver and timing events. The GUI never edits a running GBA's registers. */
struct GBANetCable {
    Mutex* mutex;
    void* context;
    void (*send)(void*, unsigned operation, unsigned token, uint32_t mode, uint32_t data, uint32_t control, uint32_t clock);
    void (*wait)(void*, bool);
    bool connected, ready;
    int index, players;
    unsigned sequence, syncReply;
    unsigned latch, latchMode, latchControl;
    unsigned advance, clockEpoch;
    uint32_t latchClock, advanceClock;
    unsigned reply, replyMode, replyControl;
    uint32_t words[4];
    bool error;
};
struct GBASIONetCable {
    struct GBASIODriver d;
    struct GBANetCable* net;
    struct mTimingEvent pollEvent, finishEvent;
    unsigned transfer, sync, seenLatch, transferMode, control;
    uint32_t words[4];
    uint32_t nextSync, clockOffset;
    unsigned seenAdvance, seenEpoch;
    unsigned barriers;
    bool startPending, syncPending, dataPending, transferError, ackPending, clockReady, parked;
};
void GBASIONetCableCreate(struct GBASIONetCable*, struct GBANetCable*);
CXX_GUARD_END
#endif
