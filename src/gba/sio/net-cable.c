/* SPDX-License-Identifier: MPL-2.0
 * Optional network cable. Local cable emulation remains in lockstep.c.
 * Transfers and timing barriers suspend emulated time while waiting for peers.
 * Network delivery is not a claim of cycle-accurate physical cable timing.
 */
#include <mgba/internal/gba/sio/net-cable.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#define POLL_CYCLES 2048
// Idle checkpoints are frame-sized. Children only run cycles which the parent
// has already executed, or the duration of a completed serial transfer.
#define SYNC_CYCLES 280896
static void _poll(struct mTiming*, void*, uint32_t);
static void _finish(struct mTiming*, void*, uint32_t);
static void _send(struct GBASIONetCable* r, unsigned op, unsigned token, uint32_t mode, uint32_t data, uint32_t control) {
    r->net->send(r->net->context, op, token, mode, data, control, (uint32_t) mTimingCurrentTime(&r->d.p->p->timing));
}
static void _schedule(struct GBASIONetCable* r, unsigned delay) {
    struct mTiming* timing = &r->d.p->p->timing;
    mTimingDeschedule(timing, &r->pollEvent);
    mTimingSchedule(timing, &r->pollEvent, delay);
}
static uint32_t _data(struct GBASIONetCable* r) {
    struct GBA* gba = r->d.p->p;
    switch (r->d.p->mode) {
    case GBA_SIO_MULTI: return gba->memory.io[GBA_REG(SIOMLT_SEND)];
    case GBA_SIO_NORMAL_8: return gba->memory.io[GBA_REG(SIODATA8)] & 255;
    case GBA_SIO_NORMAL_32: return gba->memory.io[GBA_REG(SIODATA32_LO)] | ((uint32_t) gba->memory.io[GBA_REG(SIODATA32_HI)] << 16);
    default: return 0xFFFFFFFF;
    }
}
static void _reset(struct GBASIODriver* d) {
    struct GBASIONetCable* r = (struct GBASIONetCable*) d;
    mTimingDeschedule(&d->p->p->timing, &r->pollEvent);
    mTimingDeschedule(&d->p->p->timing, &r->finishEvent);
    r->startPending = r->syncPending = r->dataPending = r->transferError = r->ackPending = false;
    r->transfer = r->sync = r->seenLatch = r->barriers = 0;
    r->seenAdvance = 0; r->clockReady = false; r->parked = r->net->index != 0;
    // globalCycles is only maintained in builds with ENABLE_DEBUGGERS.
    // Use the normal wrapping scheduler clock, with a signed deadline delta.
    r->nextSync = (uint32_t) mTimingCurrentTime(&d->p->p->timing) + SYNC_CYCLES;
    r->net->wait(r->net->context, false);
    MutexLock(r->net->mutex);
    r->net->reply = r->net->latch = r->net->syncReply = r->net->advance = 0;
    r->seenEpoch = r->net->clockEpoch;
    MutexUnlock(r->net->mutex);
    _send(r, NET_CABLE_ATTACH, 0, d->p->mode, 0, 0);
    _schedule(r, POLL_CYCLES);
}
static bool _init(struct GBASIODriver* d) { _reset(d); return true; }
static void _deinit(struct GBASIODriver* d) {
    struct GBASIONetCable* r = (struct GBASIONetCable*) d;
    mTimingDeschedule(&d->p->p->timing, &r->pollEvent);
    mTimingDeschedule(&d->p->p->timing, &r->finishEvent);
    r->net->wait(r->net->context, false);
    _send(r, NET_CABLE_DETACH, 0, 0, 0, 0);
}
static bool _handles(struct GBASIODriver* d, enum GBASIOMode mode) { UNUSED(d); return mode == GBA_SIO_MULTI || mode == GBA_SIO_NORMAL_8 || mode == GBA_SIO_NORMAL_32; }
static void _mode(struct GBASIODriver* d, enum GBASIOMode mode) {
    struct GBASIONetCable* r = (struct GBASIONetCable*) d;
    _send(r, NET_CABLE_MODE, 0, mode, 0, 0);
}
static int _index(struct GBASIODriver* d) { return ((struct GBASIONetCable*) d)->net->index; }
static int _connected(struct GBASIODriver* d) {
    struct GBANetCable* n = ((struct GBASIONetCable*) d)->net;
    MutexLock(n->mutex); int count = n->connected ? n->players : 1; MutexUnlock(n->mutex);
    return count > 0 ? count - 1 : 0;
}
static bool _start(struct GBASIODriver* d) {
    struct GBASIONetCable* r = (struct GBASIONetCable*) d;
    if (!r->net->index && !r->dataPending) r->startPending = true;
    _schedule(r, 1);
    return false;
}
static uint16_t _control(struct GBASIODriver* d, uint16_t value) {
    struct GBASIONetCable* r = (struct GBASIONetCable*) d;
    if (d->p->mode == GBA_SIO_MULTI) {
        value = GBASIOMultiplayerSetId(value, r->net->index);
        value = GBASIOMultiplayerSetSlave(value, r->net->index || !_connected(d));
        MutexLock(r->net->mutex); bool ready = r->net->ready; MutexUnlock(r->net->mutex);
        value = GBASIOMultiplayerSetReady(value, ready);
        value = GBASIOMultiplayerSetError(value, r->transferError);
    }
    return value;
}
static void _finish(struct mTiming* timing, void* context, uint32_t late) {
    UNUSED(timing);
    struct GBASIONetCable* r = context;
    struct GBASIO* sio = r->d.p;
    if ((unsigned) sio->mode != r->transferMode) {
        _send(r, NET_CABLE_FINISHED, r->transfer, 0, 0, 0);
        r->parked = r->net->index != 0;
        return;
    }
    switch (sio->mode) {
    case GBA_SIO_MULTI: {
        uint16_t words[4]; unsigned i;
        for (i = 0; i < 4; ++i) words[i] = (uint16_t) r->words[i];
        sio->siocnt = GBASIOMultiplayerSetError(sio->siocnt, r->transferError);
        GBASIOMultiplayerFinishTransfer(sio, words, late); break;
    }
    case GBA_SIO_NORMAL_8: GBASIONormal8FinishTransfer(sio, r->net->index ? (uint8_t) r->words[r->net->index - 1] : 255, late); break;
    case GBA_SIO_NORMAL_32: GBASIONormal32FinishTransfer(sio, r->net->index ? r->words[r->net->index - 1] : 0xFFFFFFFF, late); break;
    default: break;
    }
    sio->p->memory.io[GBA_REG(SIOCNT)] = sio->siocnt;
    // A raised IRQ is not yet consumed data. In particular the Pokemon serial
    // handler prepares the next outgoing word before returning from the IRQ.
    // Acknowledge from the next poll after that handler, before another latch.
    r->ackPending = true;
    r->nextSync = (uint32_t) mTimingCurrentTime(timing) + SYNC_CYCLES;
    mLOG(GBA_SIO, DEBUG, "Network cable %i finish %u at %u: mode=%u sio=%04X data=%08X,%08X,%08X,%08X error=%i",
        r->net->index, r->transfer, (uint32_t) mTimingCurrentTime(timing), r->transferMode, sio->siocnt,
        r->words[0], r->words[1], r->words[2], r->words[3], r->transferError);
}
static void _poll(struct mTiming* timing, void* context, uint32_t late) {
    UNUSED(late);
    struct GBASIONetCable* r = context;
    struct GBANetCable* n = r->net;
    struct GBASIO* sio = r->d.p;
    _schedule(r, POLL_CYCLES);
    MutexLock(n->mutex);
    bool connected = n->connected;
    uint32_t now = (uint32_t) mTimingCurrentTime(timing);
    if (r->seenEpoch != n->clockEpoch) {
        r->seenEpoch = n->clockEpoch; r->clockReady = false;
    }
    if (sio->mode == GBA_SIO_MULTI) {
        sio->siocnt = GBASIOMultiplayerSetReady(sio->siocnt, n->ready);
        sio->siocnt = GBASIOMultiplayerSetSlave(sio->siocnt, n->index || n->players < 2);
        sio->rcnt = GBASIORegisterRCNTSetSd(sio->rcnt, n->ready);
        sio->p->memory.io[GBA_REG(SIOCNT)] = sio->siocnt;
    }
    // IME can be temporarily masked while the pending serial IRQ still owns
    // the outgoing word. Do not acknowledge that word before it is consumed.
    bool irqPending = (sio->p->memory.io[GBA_REG(IME)] || (sio->siocnt & 0x4000))
        && (sio->p->memory.io[GBA_REG(IF)] & sio->p->memory.io[GBA_REG(IE)] & 0x80);
    if (r->ackPending && (r->startPending || (sio->p->cpu->cpsr.priv != MODE_IRQ && !irqPending))) {
        r->ackPending = false;
        r->parked = n->index != 0;
        unsigned token = r->transfer;
        MutexUnlock(n->mutex);
        _send(r, NET_CABLE_FINISHED, token, 0, 0, 0);
        MutexLock(n->mutex);
    }
    if (r->syncPending && n->syncReply == r->sync) r->syncPending = false;
    if (n->index && n->latch && n->latch != r->seenLatch && !r->ackPending && !mTimingIsScheduled(timing, &r->finishEvent)) {
        if (!r->clockReady) { r->clockOffset = n->latchClock - now; r->clockReady = true; }
        r->parked = false;
    }
    if (n->index && n->latch && n->latch != r->seenLatch && !r->ackPending && !mTimingIsScheduled(timing, &r->finishEvent)
        && (int32_t) (now - (n->latchClock - r->clockOffset)) >= 0) {
        r->seenLatch = r->transfer = n->latch;
        r->transferMode = n->latchMode; r->control = n->latchControl;
        r->dataPending = true;
        unsigned token = r->transfer, mode = sio->mode;
        uint32_t data = _data(r);
        if ((unsigned) sio->mode == r->transferMode) {
            sio->siocnt |= 0x80; sio->p->memory.io[GBA_REG(SIOCNT)] = sio->siocnt;
        }
        MutexUnlock(n->mutex);
        _send(r, NET_CABLE_DATA, token, mode, data, sio->siocnt);
        MutexLock(n->mutex);
    }
    if (r->startPending) {
        r->startPending = false; r->transferError = false;
        r->transfer = ++n->sequence; r->transferMode = sio->mode; r->control = sio->siocnt;
        r->dataPending = true;
        unsigned token = r->transfer, mode = r->transferMode;
        uint32_t data = _data(r), control = r->control;
        MutexUnlock(n->mutex);
        _send(r, NET_CABLE_START, token, mode, data, control);
        MutexLock(n->mutex);
    }
    if (r->dataPending && (n->reply == r->transfer || !connected)) {
        r->dataPending = false;
        unsigned i;
        for (i = 0; i < 4; ++i) r->words[i] = connected ? n->words[i] : 0xFFFFFFFF;
        r->transferError = !connected || n->error;
        int cycles = GBASIOTransferCycles((enum GBASIOMode) r->transferMode, r->control, n->players > 0 ? n->players - 1 : 0);
        mTimingDeschedule(timing, &r->finishEvent);
        mTimingSchedule(timing, &r->finishEvent, cycles > 0 ? cycles : 1);
    }
    if (connected && n->index && !r->dataPending && !r->ackPending && !mTimingIsScheduled(timing, &r->finishEvent)
        && n->advance && n->advance != r->seenAdvance && n->latch == r->seenLatch) {
        if (!r->clockReady) { r->clockOffset = n->advanceClock - now; r->clockReady = true; }
        r->parked = false;
        if ((int32_t) (now - (n->advanceClock - r->clockOffset)) >= 0) {
            r->seenAdvance = n->advance; r->parked = true; ++r->barriers;
            unsigned token = r->seenAdvance;
            MutexUnlock(n->mutex);
            _send(r, NET_CABLE_SYNC, token, 0, 0, 0);
            MutexLock(n->mutex);
        }
    }
    if (connected && !n->index && !r->dataPending && !r->ackPending && !r->syncPending && !mTimingIsScheduled(timing, &r->finishEvent) && (int32_t) (now - r->nextSync) >= 0) {
        r->nextSync = (uint32_t) mTimingCurrentTime(timing) + SYNC_CYCLES;
        ++r->barriers;
        r->sync = ++n->sequence; r->syncPending = true;
        unsigned token = r->sync;
        MutexUnlock(n->mutex);
        _send(r, NET_CABLE_SYNC, token, 0, 0, 0);
        MutexLock(n->mutex);
    }
    if (connected && (r->dataPending || r->syncPending || (n->index && r->parked && !r->ackPending && !mTimingIsScheduled(timing, &r->finishEvent)))) n->wait(n->context, true);
    MutexUnlock(n->mutex);
}
void GBASIONetCableCreate(struct GBASIONetCable* r, struct GBANetCable* net) {
    memset(r, 0, sizeof(*r)); r->net = net;
    r->d.init = _init; r->d.deinit = _deinit; r->d.reset = _reset;
    r->d.handlesMode = _handles; r->d.setMode = _mode; r->d.connectedDevices = _connected;
    r->d.deviceId = _index; r->d.writeSIOCNT = _control; r->d.start = _start;
    r->pollEvent.context = r; r->pollEvent.name = "Network cable poll"; r->pollEvent.callback = _poll; r->pollEvent.priority = 0x80;
    r->finishEvent.context = r; r->finishEvent.name = "Network cable transfer"; r->finishEvent.callback = _finish; r->finishEvent.priority = 0x80;
}
