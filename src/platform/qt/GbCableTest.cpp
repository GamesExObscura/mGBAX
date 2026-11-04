/* SPDX-License-Identifier: MPL-2.0 */
#include "OnlineGbCable.h"
#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <array>
#include <cstdio>
#include <mgba-util/vfs.h>
#include <mgba/core/core.h>
#include <mgba/gb/core.h>
#include <mgba/internal/gb/gb.h>
#include <mgba/internal/gb/io.h>
#include <mgba/internal/sm83/sm83.h>
namespace QGBA {
int runGbCableTest() {
	QJsonObject result;
	bool passed = true;
	auto check = [&](const char* name, bool ok) {
		result[name] = ok;
		passed &= ok;
		if (!ok)
			std::fprintf(stderr, "FAIL: %s\n", name);
	};
	QString session(64, 'b');
	GbCableMedium medium;
	std::array<QJsonObject, 2> received;
	unsigned packets = 0;
	QObject::connect(&medium, &GbCableMedium::packet, &medium, [&](unsigned target, const QJsonObject& o) {
		received[target] = o;
		++packets;
	});
	quint64 clock = 0;
	auto send = [&](unsigned seat, QJsonObject o) {
		o["session"] = session;
		o["time"] = double(clock += 1024);
		return medium.receive(seat, o);
	};
	medium.membership(3);
	check("independentSbRegisters",
	      send(0, { { "op", "sb" }, { "id", 1 }, { "value", 0xc1 } }) &&
	          send(1, { { "op", "sb" }, { "id", 1 }, { "value", 0xc0 } }));
	send(1, { { "op", "sc" }, { "id", 1 }, { "value", 0x80 }, { "period", 1024 } });
	send(0, { { "op", "sc" }, { "id", 1 }, { "value", 0x81 }, { "period", 1024 } });
	check("clockWaitsForBothCpus", packets == 2 && received[0]["op"] == "clock" && received[0]["master"].toInt() == 0);
	auto id = received[0]["id"].toInt();
	send(0, { { "op", "ready" }, { "id", id }, { "value", 0xc1 } });
	check("oneReadyCannotLatchByte", packets == 2);
	send(1, { { "op", "ready" }, { "id", id }, { "value", 0xc0 } });
	check("firstClockMasterLatchesPartnerByte",
	      packets == 4 && received[0]["a"].toInt() == 0xc1 && received[0]["b"].toInt() == 0xc0);
	send(1, { { "op", "sb" }, { "id", 2 }, { "value", 0xc1 } });
	send(1, { { "op", "sc" }, { "id", 2 }, { "value", 0x81 }, { "period", 1024 } });
	check("competingClockDoesNotCreateSecondByte", packets == 4);
	send(0, { { "op", "ack" }, { "id", id } });
	check("bothHardwareCompletionsRequired", packets == 4);
	send(0, { { "op", "sb" }, { "id", 2 }, { "value", 0x37 } });
	send(0, { { "op", "sc" }, { "id", 2 }, { "value", 0x83 }, { "period", 16 } });
	check("nextStartWaitsForPreviousPeer", packets == 4);
	send(1, { { "op", "ack" }, { "id", id } });
	auto second = received[0]["id"].toInt();
	send(0, { { "op", "ready" }, { "id", second }, { "value", 0x37 } });
	send(1, { { "op", "ready" }, { "id", second }, { "value", 0x42 } });
	check("nextByteKeepsFreshDataAndCgbClock",
	      packets == 8 && received[0]["a"].toInt() == 0x37 && received[0]["b"].toInt() == 0x42 &&
	          received[0]["period"].toInt() == 16);
	check("duplicateReadyRejected", !send(1, { { "op", "ready" }, { "id", second }, { "value", 0x42 } }));
	check("staleAcknowledgementRejected", !send(1, { { "op", "ack" }, { "id", id } }));
	check("duplicateStartRejected", !send(0, { { "op", "sc" }, { "id", 2 }, { "value", 0x81 }, { "period", 1024 } }));
	QJsonObject bad { { "session", session }, { "op", "sc" }, { "id", 3 }, { "value", 0x81 }, { "period", 17 } };
	check("invalidClockRejected", !OnlineGbCable::validPacket(bad));
	bad["period"] = 1024;
	bad["value"] = 256;
	check("oversizeByteRejected", !OnlineGbCable::validPacket(bad));
	bad["value"] = 0x81;
	bad["id"] = -1;
	check("negativeSequenceRejected", !OnlineGbCable::validPacket(bad));
	{
		GbCableMedium stable;
		stable.membership(3);
		QJsonObject lastClock;
		QObject::connect(&stable,&GbCableMedium::packet,&stable,[&](unsigned,const QJsonObject& o){if(o["op"]=="clock")lastClock=o;});
		auto write=[&](unsigned seat,QJsonObject o){o["session"]=session;return stable.receive(seat,o);};
		write(0,{{"op","sc"},{"id",1},{"value",0x81},{"period",16},{"time",1000}});
		auto firstWire=lastClock["wire"].toDouble();
		for(unsigned i=0;i<2;++i)write(i,{{"op","ready"},{"id",1},{"value",0}});
		write(0,{{"op","ack"},{"id",1},{"time",1141}});
		write(1,{{"op","ack"},{"id",1},{"time",1139}});
		write(0,{{"op","sc"},{"id",2},{"value",0x81},{"period",16},{"time",2000}});
		check("clockEpochDoesNotAccumulateAckLateness",lastClock["wire"].toDouble()-firstWire==1000&&!lastClock["anchor"].toBool());
	}
	// Exercise the unchanged GB bit shifter/IRQ path on real freshly-created
	// cores. This is original test data, not a commercial ROM or save.
	for (unsigned fast = 0; fast < 2; ++fast) {
		std::array<unsigned char, 32768> rom {};
		rom[0x143] = 0x80;
		rom[0x147] = 0;
		rom[0x148] = 0;
		rom[0x149] = 0;
		auto* core = GBCoreCreate();
		bool ok = core && core->init(core);
		if (ok) {
			mCoreInitConfig(core, nullptr);
			core->loadConfig(core, &core->config);
		}
		if (ok) {
			auto* file = VFileMemChunk(rom.data(), rom.size());
			ok = core->loadROM(core, file);
			if (!ok)
				file->close(file);
		}
		if (ok) {
			core->reset(core);
			auto* gb = static_cast<GB*>(core->board);
			gb->memory.io[GB_REG_IF] = 0;
			GBIOWrite(gb, GB_REG_SB, 0xa5);
			GBIOWrite(gb, GB_REG_SC, 0x81 | (fast ? 2 : 0));
			gb->sio.pendingSB = 0x5a;
			for (unsigned i = 0; i < 32 && gb->sio.remainingBits; ++i)
				mTimingTick(&gb->timing, 1024);
			ok =
			    gb->memory.io[GB_REG_SB] == 0x5a && !(gb->memory.io[GB_REG_SC] & 128) && (gb->memory.io[GB_REG_IF] & 8);
		}
		check(fast ? "existingCgbFastShifterAndIrq" : "existingGbShifterAndIrq", ok);
		if (ok) {
			auto* gb = static_cast<GB*>(core->board);
			mTimingClear(&gb->timing);
			struct HaltProbe { GB* gb; mTimingEvent event{}; unsigned calls = 0; } probe{gb};
			probe.event.context = &probe;
			probe.event.callback = [](mTiming* timing, void* context, uint32_t) {
				auto* p = static_cast<HaltProbe*>(context);
				++p->calls;
				GBInterrupt(p->gb);
				// Bound the old one-cycle failure as well, so it reports a failed
				// assertion instead of hanging the unit-test process indefinitely.
				if (p->calls < 32) mTimingSchedule(timing, &p->event, OnlineGbCable::WaitPollCycles);
			};
			gb->cpu->halted = true;
			gb->cpu->executionState = SM83_CORE_IDLE_1;
			gb->cpu->cycles = 0;
			gb->cpu->tMultiplier = fast ? 1 : 2;
			gb->memory.ie = 8; gb->memory.ime = true;
			mTimingSchedule(&gb->timing, &probe.event, 0);
			gb->cpu->irqh.processEvents(gb->cpu);
			check(fast ? "cgbHaltCreditWaitReturnsToThread" : "gbHaltCreditWaitReturnsToThread",
			      probe.calls == 1 && gb->cpu->executionState == SM83_CORE_FETCH);
			mTimingDeschedule(&gb->timing, &probe.event);
		}
		if (core) {
			mCoreConfigDeinit(&core->config);
			core->deinit(core);
		}
	}
	result["packets"] = int(packets);
	result["passed"] = passed;
	QFile f(QCoreApplication::applicationDirPath() + "/gb-cable-test.json");
	if (f.open(QIODevice::WriteOnly))
		f.write(QJsonDocument(result).toJson());
	return passed ? 0 : 1;
}
}
