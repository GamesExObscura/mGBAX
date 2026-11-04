/* SPDX-License-Identifier: MPL-2.0
 * Local interactive headless reproduction helper. No game or save is bundled.
 * Inputs: frames <count> <key-mask>, screenshot <path>, status, reset, quit.
 * Use workspace COPIES of game/save files. Screenshots use uncompressed PPM.
 */
#include <mgba/internal/gba/sio/rfu.h>
#include <mgba/internal/gba/sio.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/gba/core.h>
#include <mgba/core/core.h>
#include <mgba-util/vfs.h>
#include <stdio.h>

static uint16_t (*baseSio)(struct GBASIODriver*, uint16_t);
static uint16_t (*baseRcnt)(struct GBASIODriver*, uint16_t);
static unsigned traceCount, frame;
static FILE* trace;

static uint16_t observeSio(struct GBASIODriver* d, uint16_t value) {
	struct GBASIORFU* r = (struct GBASIORFU*) d;
	uint16_t old = d->p->siocnt;
	uint16_t result = baseSio(d, value);
	if (trace && traceCount++ < 10000)
		fprintf(trace, "frame=%u PC=%08X SIOCNT=%04X->%04X result=%04X DATA=%04X%04X phase=%u pending=%u\n",
			frame, d->p->p->cpu->gprs[15], old, value, result,
			d->p->p->memory.io[GBA_REG(SIODATA32_HI)], d->p->p->memory.io[GBA_REG(SIODATA32_LO)], r->phase, r->pendingTransfer);
	return result;
}
static uint16_t observeRcnt(struct GBASIODriver* d, uint16_t value) {
	uint16_t result = baseRcnt(d, value);
	if (trace && traceCount++ < 10000)
		fprintf(trace,"frame=%u PC=%08X RCNT=%04X\n", frame, d->p->p->cpu->gprs[15], value);
	return result;
}
static void quiet(struct mLogger* logger, int category, enum mLogLevel level, const char* format, va_list args) {
	UNUSED(logger); UNUSED(category); UNUSED(level); UNUSED(format); UNUSED(args);
}
int main(int argc, char** argv) {
	if (argc != 4) { fprintf(stderr,"Usage: rfu-probe GAME_COPY SAVE_COPY TRACE_PATH\n"); return 2; }
	struct mLogger logger = {0}; logger.log = quiet; mLogSetDefaultLogger(&logger);
	struct mCore* core = GBACoreCreate();
	if (!core || !core->init(core)) return 3;
	mCoreInitConfig(core,NULL);
	core->opts.skipBios = true;
	core->opts.useBios = false;
	mColor* pixels = calloc(240 * 160,sizeof(*pixels));
	core->setVideoBuffer(core,pixels,240);
	if (!core->loadROM(core,VFileOpen(argv[1],O_RDONLY))) return 4;
	if (!mCoreLoadSaveFile(core,argv[2],true)) return 5;
	struct GBARFURoom room;
	struct GBASIORFU r;
	GBARFURoomInit(&room);
	if (!GBASIORFUCreate(&r,&room)) return 6;
	baseSio=r.d.writeSIOCNT; r.d.writeSIOCNT=observeSio;
	baseRcnt=r.d.writeRCNT; r.d.writeRCNT=observeRcnt;
	core->setPeripheral(core,mPERIPH_GBA_LINK_PORT,&r.d);
	trace=fopen(argv[3],"w");
	core->reset(core);
	char line[1024], path[900];
	puts("Ready. Keys A=1 B=2 SELECT=4 START=8 RIGHT=16 LEFT=32 UP=64 DOWN=128."); fflush(stdout);
	while (fgets(line,sizeof(line),stdin)) {
		unsigned count=0, keys=0;
		if (sscanf(line,"frames %u %u",&count,&keys)==2 && count<=100000) {
			core->setKeys(core,keys);
			for (unsigned i=0;i<count;++i,++frame) core->runFrame(core);
		} else if (sscanf(line,"screenshot %899[^\r\n]",path)==1) {
			FILE* image=fopen(path,"wb");
			if (image) {
				fprintf(image,"P6\n240 160\n255\n");
				for (unsigned i=0;i<240*160;++i) {
					unsigned char rgb[]={(uint8_t)pixels[i],(uint8_t)(pixels[i]>>8),(uint8_t)(pixels[i]>>16)};
					fwrite(rgb,1,3,image);
				}
				fclose(image);
			}
		} else if (!strncmp(line,"reset",5)) { core->reset(core); frame=0; }
		else if (!strncmp(line,"quit",4)) break;
		struct GBA* gba=core->board;
		printf("frame=%u PC=%08X SIOCNT=%04X RFU_phase=%u first=%u cmd=%02X pending=%u\n",frame,gba->cpu->gprs[15],gba->sio.siocnt,r.phase,r.firstWord,r.command,r.pendingTransfer);
		fflush(stdout); if(trace) fflush(trace);
	}
	if(trace) fclose(trace);
	core->setPeripheral(core,mPERIPH_GBA_LINK_PORT,NULL);
	GBASIORFUDestroy(&r); GBARFURoomDeinit(&room);
	mCoreConfigDeinit(&core->config); core->deinit(core); free(pixels);
	return 0;
}
