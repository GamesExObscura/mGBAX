/* Copyright (c) 2013-2016 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include <mgba/internal/gb/sio.h>

#include <mgba/internal/gb/gb.h>
#include <mgba/internal/gb/io.h>
#include <mgba/internal/gb/serialize.h>

mLOG_DEFINE_CATEGORY(GB_SIO, "GB Serial I/O", "gb.sio");

const int GBSIOCyclesPerTransfer[2] = {
	512,
	16
};

void _GBSIOProcessEvents(struct mTiming* timing, void* context, uint32_t cyclesLate);

static const char* _clockSourceName(bool shiftClock) {
	return shiftClock ? "internal" : "external";
}

void GBSIOInit(struct GBSIO* sio) {
	sio->pendingSB = 0xFF;
	sio->event.context = sio;
	sio->event.name = "GB SIO";
	sio->event.callback = _GBSIOProcessEvents;
	sio->event.priority = 0x30;

	sio->driver = NULL;
}

void GBSIOReset(struct GBSIO* sio) {
	sio->nextEvent = INT_MAX;
	sio->remainingBits = 0;
	mLOG(GB_SIO, DEBUG, "Reset SIO: SB=%02X SC=%02X pendingSB=%02X", sio->p->memory.io[GB_REG_SB], sio->p->memory.io[GB_REG_SC], sio->pendingSB);
	GBSIOSetDriver(sio, sio->driver);
}

void GBSIODeinit(struct GBSIO* sio) {
	UNUSED(sio);
	// Nothing to do yet
}

void GBSIOSetDriver(struct GBSIO* sio, struct GBSIODriver* driver) {
	if (sio->driver) {
		if (sio->driver->deinit) {
			sio->driver->deinit(sio->driver);
		}
	}
	if (driver) {
		driver->p = sio;

		if (driver->init) {
			if (!driver->init(driver)) {
				driver->deinit(driver);
				mLOG(GB_SIO, ERROR, "Could not initialize SIO driver");
				return;
			}
		}
	}
	sio->driver = driver;
}

void _GBSIOProcessEvents(struct mTiming* timing, void* context, uint32_t cyclesLate) {
	struct GBSIO* sio = context;
	bool doIRQ = false;
	mLOG(GB_SIO, DEBUG, "Process event: late=%u remainingBits=%d SB=%02X pendingSB=%02X SC=%02X", cyclesLate, sio->remainingBits, sio->p->memory.io[GB_REG_SB], sio->pendingSB, sio->p->memory.io[GB_REG_SC]);
	if (sio->remainingBits) {
		doIRQ = true;
		--sio->remainingBits;
		sio->p->memory.io[GB_REG_SB] &= ~(128 >> sio->remainingBits);
		sio->p->memory.io[GB_REG_SB] |= sio->pendingSB & (128 >> sio->remainingBits);
	}
	if (!sio->remainingBits) {
		sio->p->memory.io[GB_REG_SC] = GBRegisterSCClearEnable(sio->p->memory.io[GB_REG_SC]);
		if (doIRQ) {
			sio->p->memory.io[GB_REG_IF] |= (1 << GB_IRQ_SIO);
			GBUpdateIRQs(sio->p);
			mLOG(GB_SIO, DEBUG, "Transfer complete: SB=%02X SC=%02X IF=%02X pendingSB=%02X", sio->p->memory.io[GB_REG_SB], sio->p->memory.io[GB_REG_SC], sio->p->memory.io[GB_REG_IF], sio->pendingSB);
			sio->pendingSB = 0xFF;
		}
	} else {
		mLOG(GB_SIO, DEBUG, "Scheduling next bit: remainingBits=%d delay=%d", sio->remainingBits, sio->period * (2 - sio->p->doubleSpeed));
		mTimingSchedule(timing, &sio->event, sio->period * (2 - sio->p->doubleSpeed));
	}
}

void GBSIOWriteSB(struct GBSIO* sio, uint8_t sb) {
	if (!sio->driver) {
		return;
	}
	mLOG(GB_SIO, DEBUG, "Write SB=%02X currentSC=%02X pendingSB=%02X", sb, sio->p->memory.io[GB_REG_SC], sio->pendingSB);
	sio->driver->writeSB(sio->driver, sb);
}

void GBSIOWriteSC(struct GBSIO* sio, uint8_t sc) {
	sio->period = GBSIOCyclesPerTransfer[GBRegisterSCGetClockSpeed(sc)]; // TODO Shift Clock
	mLOG(GB_SIO, DEBUG, "Write SC=%02X enable=%d clock=%s speed=%d period=%d", sc,
		GBRegisterSCIsEnable(sc), _clockSourceName(GBRegisterSCIsShiftClock(sc)),
		GBRegisterSCGetClockSpeed(sc), sio->period);
	if (GBRegisterSCIsEnable(sc)) {
		if (GBRegisterSCIsShiftClock(sc)) {
			mTimingDeschedule(&sio->p->timing, &sio->event);
			mTimingSchedule(&sio->p->timing, &sio->event, sio->period * (2 - sio->p->doubleSpeed));
			sio->remainingBits = 8;
			mLOG(GB_SIO, DEBUG, "Master transfer armed: delay=%d remainingBits=%d", sio->period * (2 - sio->p->doubleSpeed), sio->remainingBits);
		}
	} else {
		mTimingDeschedule(&sio->p->timing, &sio->event);
		mLOG(GB_SIO, DEBUG, "Transfer disabled, event descheduled");
	}
	if (sio->driver) {
		sio->driver->writeSC(sio->driver, sc);
	}
}
