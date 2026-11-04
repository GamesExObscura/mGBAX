/* SPDX-License-Identifier: MPL-2.0 */
#include <mgba/internal/gba/sio/rfu.h>
#include <mgba/internal/gba/sio.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/gba/core.h>
#include <mgba/core/core.h>
#include <mgba-util/vfs.h>
#include <stdio.h>

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static void handshake(struct GBASIORFU* r) {
	const uint32_t sent[] = {0x7FFF494E,0xFFFF494E,0xB6B1494E,0xB6B1544E,0xABB1544E,0xABB14E45,0xB1BA4E45,0xB1BA4F44,0xB0BB4F44,0xB0BB8001};
	const uint32_t expected[] = {0,0x494EB6B1,0x494EB6B1,0x544EB6B1,0x544EABB1,0x4E45ABB1,0x4E45B1BA,0x4F44B1BA,0x4F44B0BB,0x8001B0BB};
	unsigned i;
	for (i = 0; i < 10; ++i) CHECK(GBARFUExchange(r, sent[i]) == expected[i]);
	CHECK(r->phase == RFU_COMMAND);
}

static unsigned command(struct GBASIORFU* r, unsigned cmd, unsigned n, const uint32_t* args, uint32_t* out) {
	CHECK(GBARFUExchange(r, 0x99660000 | (n << 8) | cmd) == 0x80000000);
	unsigned i;
	for (i = 0; i < n; ++i) CHECK(GBARFUExchange(r, args ? args[i] : 0) == 0x80000000);
	uint32_t header = GBARFUExchange(r, 0x80000000);
	CHECK((header >> 16) == 0x9966);
	unsigned size = (header >> 8) & 255;
	for (i = 0; i < size; ++i) {
		uint32_t word = GBARFUExchange(r, 0x80000000);
		if (out) out[i] = word;
	}
	return header;
}

static void protocol(void) {
	struct GBARFURoom room;
	struct GBASIORFU nodes[6];
	GBARFURoomInit(&room);
	unsigned i, j;
	for (i = 0; i < 5; ++i) { CHECK(GBASIORFUCreate(&nodes[i], &room)); handshake(&nodes[i]); }
	CHECK(!GBASIORFUCreate(&nodes[5], &room));
	uint32_t out[32], cfg = 0x003C0420, bcast[] = {1,2,3,4,5,6};
	CHECK(command(&nodes[0], 0x10, 0, NULL, out) == 0x99660090);
	CHECK(command(&nodes[0], 0x12, 0, NULL, out) == 0x99660192 && out[0] == 0x00830117);
	CHECK(command(&nodes[0], 0x17, 1, &cfg, out) == 0x99660097);
	CHECK(command(&nodes[0], 0x16, 6, bcast, out) == 0x99660096);
	CHECK(command(&nodes[0], 0x19, 0, NULL, out) == 0x99660099);
	CHECK(command(&nodes[0], 0x13, 0, NULL, out) == 0x99660193 && (out[0] >> 24) == 2);
	uint32_t hostId = out[0] & 65535;
	for (i = 1; i < 5; ++i) {
		CHECK(command(&nodes[i], 0x1D, 0, NULL, out) == 0x996601EE && out[0] == 1);
		CHECK(command(&nodes[i], 0x1C, 0, NULL, out) == 0x9966009C);
		CHECK(command(&nodes[i], 0x1D, 0, NULL, out) == 0x9966079D);
		CHECK((out[0] & 65535) == hostId);
		for (j = 0; j < 6; ++j) CHECK(out[j + 1] == bcast[j]);
		CHECK(command(&nodes[i], 0x1E, 0, NULL, out) == 0x9966079E);
		CHECK(command(&nodes[i], 0x1F, 1, &hostId, out) == 0x9966009F);
		CHECK(command(&nodes[i], 0x20, 0, NULL, out) == 0x996601A0 && ((out[0] >> 16) & 255) == i - 1);
		CHECK(command(&nodes[i], 0x21, 0, NULL, out) == 0x996601A1 && ((out[0] >> 16) & 255) == i - 1);
		CHECK(command(&nodes[i], 0x17, 1, &cfg, out) == 0x99660097);
	}
	CHECK(command(&nodes[0], 0x1A, 0, NULL, out) == 0x9966049A);
	CHECK(command(&nodes[0], 0x14, 0, NULL, out) == 0x99660594 && out[0] == 255);
	/* Every non-word-aligned host payload is sent verbatim, with zero padding. */
	unsigned size;
	for (size = 0; size <= 87; ++size) {
		uint32_t args[24] = {0};
		args[0] = size;
		for (j = 0; j < size; ++j) args[1 + j / 4] |= ((j * 31 + size) & 255U) << (8 * (j % 4));
		CHECK(command(&nodes[0], 0x24, 1 + (size + 3) / 4, args, out) == 0x996600A4);
		for (i = 1; i < 5; ++i) {
			CHECK(command(&nodes[i], 0x26, 0, NULL, out) == (0x996600A6 | ((1 + (size + 3) / 4) << 8)));
			CHECK(out[0] == size);
			for (j = 0; j < size; ++j) CHECK(((out[1 + j / 4] >> (8 * (j % 4))) & 255) == ((j * 31 + size) & 255));
			CHECK(command(&nodes[i], 0x26, 0, NULL, out) == 0x996601A6 && out[0] == 0);
		}
	}
	/* Four children queue packets; host concatenates bytes in slot order. */
	for (i = 1; i < 5; ++i) {
		uint32_t args[] = {(i + 1) << (8 + (i - 1) * 5), 0x44332211, 0x55};
		CHECK(command(&nodes[i], 0x24, 1 + (i + 4) / 4, args, out) == 0x996600A4);
	}
	uint32_t send[] = {1, 0x7A};
	CHECK(command(&nodes[0], 0x24, 2, send, out) == 0x996600A4);
	CHECK(command(&nodes[0], 0x26, 0, NULL, out) == 0x996605A6);
	CHECK(out[0] == (2U << 8 | 3U << 13 | 4U << 18 | 5U << 23));
	const uint8_t concat[] = {0x11,0x22,0x11,0x22,0x33,0x11,0x22,0x33,0x44,0x11,0x22,0x33,0x44,0x55};
	for (j = 0; j < sizeof(concat); ++j) CHECK(((out[1 + j / 4] >> (8 * (j % 4))) & 255) == concat[j]);
	uint32_t event;
	CHECK(command(&nodes[1], 0x27, 0, NULL, out) == 0x996600A7);
	CHECK(GBARFUPoll(&nodes[1], &event) && event == 0x99660028);
	CHECK(GBARFUExchange(&nodes[1], 0x996600A8) == 0x80000000 && nodes[1].phase == RFU_COMMAND);
	CHECK(command(&nodes[1], 0x27, 0, NULL, out) == 0x996600A7);
	CHECK(!GBARFUPoll(&nodes[1], &event));
	GBARFUAdvance(&nodes[1], 32 * 280896);
	CHECK(GBARFUPoll(&nodes[1], &event) && event == 0x99660027);
	GBARFUExchange(&nodes[1], 0x996600A7);
	CHECK(command(&nodes[0], 0x1B, 0, NULL, out) == 0x9966049B);
	CHECK(command(&nodes[0], 0x1A, 0, NULL, out) == 0x996601EE && out[0] == 1);
	CHECK(command(&nodes[0], 0x13, 0, NULL, out) == 0x99660193 && (out[0] >> 24) == 1);
	uint32_t mask = 1;
	CHECK(command(&nodes[0], 0x30, 1, &mask, out) == 0x996600B0);
	CHECK(command(&nodes[1], 0x27, 0, NULL, out) == 0x996600A7);
	CHECK(GBARFUPoll(&nodes[1], &event) && event == 0x99660029);
	GBARFUExchange(&nodes[1], 0x996600A9);
	CHECK(command(&nodes[1], 0x7F, 0, NULL, out) == 0x996601EE && out[0] == 2);
	uint32_t oversized[255] = {0};
	CHECK(command(&nodes[1], 0x16, 255, oversized, out) == 0x996601EE && out[0] == 1);
	GBASIORFUReset(&nodes[0]);
	CHECK(!room.peers[nodes[2].index].connected);
	for (i = 0; i < 5; ++i) GBASIORFUDestroy(&nodes[i]);
	CHECK(GBASIORFUCreate(&nodes[0], &room));
	GBASIORFUDestroy(&nodes[0]);
	GBARFURoomDeinit(&room);
}

static void lateJoin(void) {
	struct GBARFURoom room;
	struct GBASIORFU host, client, later;
	uint32_t out[32];
	GBARFURoomInit(&room);
	CHECK(GBASIORFUCreate(&host, &room));
	CHECK(GBASIORFUCreate(&client, &room));
	handshake(&host);
	handshake(&client);
	command(&host, 0x19, 0, NULL, out);
	uint32_t id = room.peers[host.index].id;
	command(&client, 0x1F, 1, &id, out);
	command(&client, 0x20, 0, NULL, out);
	CHECK(room.peers[host.index].children[0] == client.index);
	CHECK(GBASIORFUCreate(&later, &room));
	CHECK(room.peers[host.index].children[0] == client.index);
	GBASIORFUDestroy(&later);
	CHECK(room.peers[client.index].connected);
	GBASIORFUDestroy(&client);
	CHECK(room.peers[host.index].children[0] == -1);
	GBASIORFUDestroy(&host);
	GBARFURoomDeinit(&room);
}

static void fullRoom(void) {
	struct GBARFURoom room;
	struct GBASIORFU radios[GBA_RFU_PLAYERS + 1];
	uint32_t out[GBA_RFU_WORDS];
	GBARFURoomInit(&room);
	room.localLimit = GBA_RFU_PLAYERS; /* Central online host, not local windows. */
	unsigned i, j, round, found = 0;
	for (i = 0; i < GBA_RFU_PLAYERS; ++i) {
		CHECK(GBASIORFUCreate(&radios[i], &room)); handshake(&radios[i]);
		if (i) command(&radios[i], 0x19, 0, NULL, out);
	}
	CHECK(!GBASIORFUCreate(&radios[GBA_RFU_PLAYERS], &room));
	for (round = 0; round < 5; ++round) {
		command(&radios[0], 0x1C, 0, NULL, out);
		uint32_t header = command(&radios[0], 0x1D, 0, NULL, out);
		unsigned length = (header >> 8) & 255;
		CHECK(length <= 28 && length % 7 == 0);
		for (i = 0; i < length; i += 7) {
			for (j = 1; j < GBA_RFU_PLAYERS; ++j) if ((out[i] & 65535) == room.peers[j].id) found |= 1U << j;
		}
		command(&radios[0], 0x1E, 0, NULL, out);
	}
	CHECK(found == ((1U << GBA_RFU_PLAYERS) - 2));
	/* Five radios permit one parent and exactly four children. */
	command(&radios[0], 0x19, 0, NULL, out);
	uint32_t id = room.peers[0].id;
	for (i = 1; i < GBA_RFU_PLAYERS; ++i) {
		command(&radios[i], 0x1B, 0, NULL, out);
		command(&radios[i], 0x1F, 1, &id, out);
		command(&radios[i], 0x20, 0, NULL, out);
		CHECK(((out[0] >> 16) & 255) == i - 1);
	}
	CHECK(command(&radios[0], 0x14, 0, NULL, out) == 0x99660594 && out[0] == 255);
	for (i = 0; i < GBA_RFU_PLAYERS; ++i) GBASIORFUDestroy(&radios[i]);
	GBARFURoomDeinit(&room);
}

static uint32_t spi(struct mCore* core, uint32_t word, bool fast) {
	struct GBA* gba = core->board;
	core->busWrite16(core, 0x04000128, fast ? 0x5003 : 0x5001);
	core->busWrite32(core, 0x04000120, word);
	core->busWrite16(core, 0x04000128, fast ? 0x5083 : 0x5081);
	CHECK(gba->sio.siocnt & 0x80);
	int delay = (fast ? 256 : 2048) + gba->cpu->cycles;
	gba->cpu->cycles = 0;
	mTimingTick(&gba->timing, 0); /* Restore events after GBAInterrupt's early exit. */
	mTimingTick(&gba->timing, delay);
	mTimingTick(&gba->timing, 0);
	if (gba->sio.siocnt & 0x80) fprintf(stderr, "SPI stalled: cnt=%04X mode=%d delay=%d now=%d event=%u scheduled=%d\n", gba->sio.siocnt, gba->sio.mode, delay, mTimingCurrentTime(&gba->timing), ((struct GBASIORFU*) gba->sio.driver)->event.when, mTimingIsScheduled(&gba->timing, &((struct GBASIORFU*) gba->sio.driver)->event));
	CHECK(!(gba->sio.siocnt & 0x80));
	CHECK(gba->sio.siocnt & 4);
	uint32_t reply = core->busRead32(core, 0x04000120);
	core->busWrite16(core, 0x04000128, fast ? 0x500B : 0x5009);
	CHECK(!(gba->sio.siocnt & 4));
	core->busWrite16(core, 0x04000128, fast ? 0x5003 : 0x5001);
	return reply;
}

static void sdkStartup(void) {
	struct mCore* core = GBACoreCreate();
	CHECK(core && core->init(core));
	mCoreInitConfig(core, NULL);
	core->reset(core);
	struct GBA* gba = core->board;
	struct GBARFURoom room;
	struct GBASIORFU r;
	GBARFURoomInit(&room);
	CHECK(GBASIORFUCreate(&r, &room));
	core->setPeripheral(core, mPERIPH_GBA_LINK_PORT, &r.d);
	core->busWrite16(core, 0x04000134, 0x80A0);
	core->busWrite16(core, 0x04000134, 0x80A2);
	core->busWrite16(core, 0x04000134, 0x80A0);
	core->busWrite16(core, 0x04000134, 0);
	/* Nintendo Sio32IDInit arms an external-clock transfer; Sio32IDMain
	 * changes SC to internal while START is still asserted. */
	core->busWrite32(core, 0x04000120, 0);
	core->busWrite16(core, 0x04000128, 0x5000);
	core->busWrite16(core, 0x04000128, 0x5080);
	CHECK(!r.pendingTransfer);
	core->busWrite16(core, 0x04000128, 0x5081);
	CHECK(r.pendingTransfer);
	int cycles = 2048 + gba->cpu->cycles;
	gba->cpu->cycles = 0;
	mTimingTick(&gba->timing, 0);
	mTimingTick(&gba->timing, cycles);
	mTimingTick(&gba->timing, 0);
	CHECK(!(gba->sio.siocnt & 0x80));
	CHECK(core->busRead32(core, 0x04000120) == 0);
	/* Dummy startup words do not consume the first Nintendo exchange. */
	CHECK(r.firstWord);
	CHECK(spi(core, 0x7FFF494E, false) == 0);
	CHECK(spi(core, 0xFFFF494E, false) == 0x494EB6B1);
	core->setPeripheral(core, mPERIPH_GBA_LINK_PORT, NULL);
	GBASIORFUDestroy(&r);
	GBARFURoomDeinit(&room);
	mCoreConfigDeinit(&core->config);
	core->deinit(core);
}

static void hardware(void) {
	struct mCore* core = GBACoreCreate();
	CHECK(core && core->init(core));
	mCoreInitConfig(core, NULL);
	core->reset(core);
	struct GBA* gba = core->board;
	struct GBARFURoom room;
	struct GBASIORFU r;
	GBARFURoomInit(&room);
	CHECK(GBASIORFUCreate(&r, &room));
	core->setPeripheral(core, mPERIPH_GBA_LINK_PORT, &r.d);
	core->busWrite16(core, 0x04000134, 0x8022);
	core->busWrite16(core, 0x04000134, 0);
	CHECK(spi(core, 0x7FFF494E, false) == 0);
	CHECK(spi(core, 0xB0BB8001, false) == 0x8001B6B1);
	CHECK(spi(core, 0x99660012, true) == 0x80000000);
	CHECK(spi(core, 0x80000000, true) == 0x99660192);
	CHECK(spi(core, 0x80000000, true) == 0x00830117);
	CHECK(gba->memory.io[GBA_REG(IF)] & (1 << GBA_IRQ_SIO));
	CHECK(!mTimingIsScheduled(&gba->timing, &gba->sio.completeEvent));
	/* External-clock timeout and ACK exercise the adapter-owned clock path. */
	CHECK(spi(core, 0x99660117, true) == 0x80000000);
	CHECK(spi(core, 1, true) == 0x80000000);
	CHECK(spi(core, 0x80000000, true) == 0x99660097);
	CHECK(spi(core, 0x99660027, true) == 0x80000000);
	CHECK(spi(core, 0x80000000, true) == 0x996600A7);
	core->busWrite32(core, 0x04000120, 0x80000000);
	core->busWrite16(core, 0x04000128, 0x5080);
	unsigned i;
	for (i = 0; i < 140 && (gba->sio.siocnt & 0x80); ++i) {
		int cycles = 2048 + gba->cpu->cycles;
		gba->cpu->cycles = 0;
		mTimingTick(&gba->timing, 0);
		mTimingTick(&gba->timing, cycles);
		mTimingTick(&gba->timing, 0);
	}
	CHECK(!(gba->sio.siocnt & 0x80));
	CHECK(core->busRead32(core, 0x04000120) == 0x99660027);
	/* SDK slave ISR: wait SI low, raise SO, wait SI high, then lower SO. */
	CHECK(!(gba->sio.siocnt & 4));
	core->busWrite16(core, 0x04000128, 0x500A);
	CHECK(gba->sio.siocnt & 4);
	core->busWrite16(core, 0x04000128, 0x5002);
	CHECK(!(gba->sio.siocnt & 4));
	core->busWrite32(core, 0x04000120, 0x996600A7);
	core->busWrite16(core, 0x04000128, 0x5080);
	mTimingTick(&gba->timing, 2048);
	CHECK(r.phase == RFU_COMMAND && !(gba->sio.siocnt & 0x80));
	/* Detaching cancels all callbacks; no dangling peripheral pointer. */
	core->setPeripheral(core, mPERIPH_GBA_LINK_PORT, NULL);
	CHECK(!mTimingIsScheduled(&gba->timing, &r.event));
	GBASIORFUDestroy(&r);
	GBARFURoomDeinit(&room);
	mCoreConfigDeinit(&core->config);
	core->deinit(core);
}

struct RelayProbe { unsigned token, command, count, waits, cancels; };
static void relayCommand(void* context, unsigned token, unsigned commandId, unsigned count, const uint32_t* args) {
	UNUSED(args);
	struct RelayProbe* probe = context;
	probe->token = token; probe->command = commandId; probe->count = count;
}
static void relayWait(void* context, bool waiting) {
	struct RelayProbe* probe = context;
	if (waiting) ++probe->waits; else ++probe->cancels;
}
static void relayHardware(void) {
	struct mCore* core = GBACoreCreate();
	CHECK(core && core->init(core)); mCoreInitConfig(core, NULL); core->reset(core);
	struct GBA* gba = core->board;
	struct GBARFURoom room;
	struct GBASIORFU r;
	struct RelayProbe probe = {0};
	struct GBARFUNetwork net = {0};
	net.context = &probe; net.command = relayCommand; net.wait = relayWait; net.index = 3;
	GBARFURoomInit(&room); room.network = &net;
	CHECK(GBASIORFUCreate(&r, &room) && r.index == 3);
	core->setPeripheral(core, mPERIPH_GBA_LINK_PORT, &r.d);
	core->busWrite16(core, 0x04000134, 0);
	CHECK(spi(core, 0x7FFF494E, false) == 0);
	CHECK(spi(core, 0xB0BB8001, false) == 0x8001B6B1);
	CHECK(spi(core, 0x99660012, true) == 0x80000000);
	CHECK(probe.token && probe.command == 0x12 && !probe.count);
	core->busWrite32(core, 0x04000120, 0x80000000);
	core->busWrite16(core, 0x04000128, 0x5083);
	int cycles = 256 + gba->cpu->cycles; gba->cpu->cycles = 0;
	mTimingTick(&gba->timing, 0); mTimingTick(&gba->timing, cycles); mTimingTick(&gba->timing, 0);
	CHECK(r.networkReadWaiting && (gba->sio.siocnt & 0x80) && probe.waits);
	/* An asynchronous response completes the original busy transfer once. */
	net.replyToken = probe.token; net.replySize = 2;
	net.reply[0] = 0x99660192; net.reply[1] = 0x00830117;
	mTimingTick(&gba->timing, 2048);
	CHECK(!(gba->sio.siocnt & 0x80));
	CHECK(core->busRead32(core, 0x04000120) == 0x99660192);
	core->busWrite16(core, 0x04000128, 0x500B);
	core->busWrite16(core, 0x04000128, 0x5003);
	CHECK(spi(core, 0x80000000, true) == 0x00830117 && r.phase == RFU_COMMAND);
	r.phase = RFU_WAIT;
	net.events[net.eventWrite++ % 64] = 0x99660028;
	uint32_t event;
	CHECK(GBARFUPoll(&r, &event) && event == 0x99660028);
	CHECK(GBARFUExchange(&r, 0x996600A8) == 0x80000000 && r.phase == RFU_COMMAND);
	core->setPeripheral(core, mPERIPH_GBA_LINK_PORT, NULL);
	CHECK(probe.cancels);
	GBASIORFUDestroy(&r); GBARFURoomDeinit(&room);
	mCoreConfigDeinit(&core->config); core->deinit(core);
}

static void quiet(struct mLogger* logger, int category, enum mLogLevel level, const char* format, va_list args) {
	UNUSED(logger); UNUSED(category); UNUSED(level); UNUSED(format); UNUSED(args);
}

static void cpuSmoke(const char* hostRom, const char* clientRom) {
	struct GBARFURoom room;
	struct GBASIORFU radios[2];
	struct mCore* cores[2];
	mColor* pixels[2];
	const char* paths[] = {hostRom, clientRom};
	GBARFURoomInit(&room);
	unsigned i, frame;
	for (i = 0; i < 2; ++i) {
		cores[i] = GBACoreCreate();
		CHECK(cores[i] && cores[i]->init(cores[i]));
		mCoreInitConfig(cores[i], NULL);
		cores[i]->opts.skipBios = true;
		cores[i]->opts.useBios = false;
		pixels[i] = calloc(240 * 160, sizeof(mColor));
		CHECK(pixels[i]);
		cores[i]->setVideoBuffer(cores[i], pixels[i], 240);
		CHECK(cores[i]->loadROM(cores[i], VFileOpen(paths[i], O_RDONLY)));
		CHECK(GBASIORFUCreate(&radios[i], &room));
		cores[i]->setPeripheral(cores[i], mPERIPH_GBA_LINK_PORT, &radios[i].d);
		cores[i]->reset(cores[i]);
	}
	for (frame = 0; frame < 180; ++frame) {
		for (i = 0; i < 2; ++i) {
			cores[i]->runFrame(cores[i]);
			if (cores[i]->busRead32(cores[i], 0x0200000C)) fprintf(stderr, "ARM failure: frame=%u core=%u error=%08X stage=%08X PC=%08X\n", frame, i, cores[i]->busRead32(cores[i], 0x0200000C), cores[i]->busRead32(cores[i], 0x02000000), ((struct GBA*) cores[i]->board)->cpu->gprs[15]);
			CHECK(cores[i]->busRead32(cores[i], 0x0200000C) == 0);
		}
	}
	for (i = 0; i < 2; ++i) {
		fprintf(stdout, "ARM diagnostic %u: stage=%u received=%u sent=%u\n", i,
			cores[i]->busRead32(cores[i], 0x02000000), cores[i]->busRead32(cores[i], 0x02000004), cores[i]->busRead32(cores[i], 0x02000008));
		CHECK(cores[i]->busRead32(cores[i], 0x02000000) == 3);
		CHECK(cores[i]->busRead32(cores[i], 0x02000004) > 10);
		cores[i]->setPeripheral(cores[i], mPERIPH_GBA_LINK_PORT, NULL);
		GBASIORFUDestroy(&radios[i]);
		mCoreConfigDeinit(&cores[i]->config);
		cores[i]->deinit(cores[i]);
		free(pixels[i]);
	}
	GBARFURoomDeinit(&room);
}

int main(int argc, char** argv) {
	struct mLogger logger = {0};
	logger.log = quiet;
	mLogSetDefaultLogger(&logger);
	protocol();
	lateJoin();
	fullRoom();
	sdkStartup();
	hardware();
	relayHardware();
	if (argc == 3) cpuSmoke(argv[1], argv[2]);
	printf("PASS: %u RFU checks (protocol, five-radio rooms, byte payloads, SPI registers, IRQ, external clock, async network, cleanup)\n", checks);
	return 0;
}
