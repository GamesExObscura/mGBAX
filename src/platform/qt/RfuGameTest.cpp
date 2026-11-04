/* SPDX-License-Identifier: MPL-2.0
 * Optional local-game replay through real Qt windows and emulation threads.
 * Scripts, ROMs, saves, and screenshots belong in a private test directory.
 */
#include "RfuGameTest.h"
#include "RfuTestTimerGuard.h"
#include "GBAApp.h"
#include "ConfigController.h"
#include "CoreController.h"
#include "InputController.h"
#include "Window.h"
#include "OnlineWireless.h"
#include "OnlineReplica.h"
#include "LogController.h"
#include <QDir>
#include <QAction>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gb/gb.h>
#include <mgba/internal/gb/io.h>
#include <mgba/internal/gba/sio/rfu.h>
#include <mgba/internal/gba/sio/net-cable.h>
#include <atomic>
#include <chrono>
#include <thread>
#include <mutex>
#include <cstdio>

namespace QGBA {
namespace {
struct Replay {
	std::shared_ptr<CoreController> controller;
	QJsonArray steps;
	QJsonArray stalls;
	unsigned nextStall = 0;
	QString output;
	FILE* trace = nullptr;
	void (*frameCallback)(mCoreThread*) = nullptr;
	uint16_t (*sioCallback)(GBASIODriver*, uint16_t) = nullptr;
	void (*gbSB)(GBSIODriver*,uint8_t)=nullptr;
	uint8_t (*gbSC)(GBSIODriver*,uint8_t)=nullptr;
	void (*gbBit)(mTiming*,void*,uint32_t)=nullptr;
	bool gbTrace=false;
	std::mutex controlsMutex;QJsonArray pendingControls;
	unsigned frame = 0, left = 0, step = 0, commands = 0;
	unsigned eventWrites = 0;
	int index = 0;
	bool started = false;
	bool realTime = false;
	unsigned frameMicros = 16667;
	std::chrono::steady_clock::time_point deadline;
	std::atomic<bool> done{false};
	std::atomic<unsigned> bootFrames{0};
};
std::atomic<Replay*> players[2] = {};
Replay* gbReplay(GB* gb){for(auto& entry:players){auto* p=entry.load();if(p&&p->controller->thread()->core->board==gb)return p;}return nullptr;}
void traceGbSB(GBSIODriver* d,uint8_t value){auto* p=gbReplay(d->p->p);if(!p)return;std::fprintf(p->trace,"frame=%u tick=%u sb=%02x\n",p->frame,uint32_t(mTimingCurrentTime(&d->p->p->timing)),value);std::fflush(p->trace);p->gbSB(d,value);}
uint8_t traceGbSC(GBSIODriver* d,uint8_t value){auto* p=gbReplay(d->p->p);if(!p)return value;std::fprintf(p->trace,"frame=%u tick=%u sc=%02x\n",p->frame,uint32_t(mTimingCurrentTime(&d->p->p->timing)),value);std::fflush(p->trace);return p->gbSC(d,value);}
void traceGbBit(mTiming* t,void* c,uint32_t late){auto* sio=static_cast<GBSIO*>(c);auto* p=gbReplay(sio->p);if(!p)return;p->gbBit(t,c,late);if(!sio->remainingBits){std::fprintf(p->trace,"frame=%u tick=%u rx=%02x\n",p->frame,uint32_t(mTimingCurrentTime(t)),sio->p->memory.io[GB_REG_SB]);std::fflush(p->trace);}}

uint16_t traceSio(GBASIODriver* d, uint16_t value) {
	Replay* p = nullptr;
	for (auto& slot : players) { auto* candidate = slot.load(); if (candidate && candidate->controller->thread()->core->board == d->p->p) p = candidate; }
	if (!p) return value;
	auto* r = reinterpret_cast<GBASIORFU*>(d);
	auto old = r->phase;
	auto result = p->sioCallback(d, value);
	if (p->trace && (old == RFU_WAIT || old == RFU_EVENT_ACK) && p->eventWrites++ < 1000) {
		std::fprintf(p->trace, "event frame=%u phase=%u->%u sio=%04X result=%04X data=%08X input=%04X%04X\n", p->frame, old, r->phase, value, result, r->transferData, d->p->p->memory.io[0x122 / 2], d->p->p->memory.io[0x120 / 2]);
	}
	if (p->trace && r->phase == RFU_REPLY && (old == RFU_COMMAND || old == RFU_ARGUMENTS) && p->commands++ < 200000) {
		std::fprintf(p->trace, "frame=%u cmd=%02X in=", p->frame, r->command);
		for (unsigned i = 0; i < r->expected && i < GBA_RFU_WORDS; ++i) std::fprintf(p->trace, "%08X,", r->input[i]);
		std::fprintf(p->trace, " out=");
		for (unsigned i = 0; i < r->outputSize; ++i) std::fprintf(p->trace, "%08X,", r->output[i]);
		std::fprintf(p->trace, "\n");
	}
	return result;
}

void frameEnded(mCoreThread* thread) {
	Replay* p = nullptr;
	for (auto& slot : players) { auto* candidate = slot.load(); if (candidate && candidate->controller->thread() == thread) p = candidate; }
	if (!p) return;
	p->frameCallback(thread);
	++p->bootFrames;
	if (!p->started) return;
	{std::lock_guard<std::mutex> held(p->controlsMutex);if(!p->pendingControls.isEmpty()){bool resume=p->done;for(const auto& step:p->pendingControls)p->steps.append(step);p->pendingControls={};if(resume){p->left=p->steps[int(p->step)].toArray()[0].toInt();p->done=false;}}}
	if(p->gbTrace){auto* gb=static_cast<GB*>(thread->core->board);auto* d=gb->sio.driver;if(d&&d->writeSB!=traceGbSB){p->gbSB=d->writeSB;p->gbSC=d->writeSC;d->writeSB=traceGbSB;d->writeSC=traceGbSC;p->gbBit=gb->sio.event.callback;gb->sio.event.callback=traceGbBit;}}
	if (p->realTime) {
		p->deadline += std::chrono::microseconds(p->frameMicros);
		auto now = std::chrono::steady_clock::now();
		if (now - p->deadline > std::chrono::milliseconds(100)) p->deadline = now;
		std::this_thread::sleep_until(p->deadline);
	}
	auto* gba = static_cast<GBA*>(thread->core->board);
	if (thread->core->platform(thread->core)==mPLATFORM_GBA && p->controller->multiplayerController()->wireless() && gba->sio.driver && gba->sio.driver->writeSIOCNT != traceSio) {
		p->sioCallback = gba->sio.driver->writeSIOCNT;
		gba->sio.driver->writeSIOCNT = traceSio;
	}
	if (thread->core->platform(thread->core)==mPLATFORM_GBA && p->trace && p->controller->multiplayerController()->onlineCable() && gba->sio.driver) {
		auto* r = reinterpret_cast<GBASIONetCable*>(gba->sio.driver);
		MutexLock(r->net->mutex);
		std::fprintf(p->trace, "frame=%u time=%u pc=%08X mode=%u sio=%04X irq=%04X ie=%04X ime=%04X cpu=%02X transfer=%u sync=%u pending=%i,%i,%i,%i reply=%u syncReply=%u words=%08X,%08X\n",
			p->frame, (uint32_t) mTimingCurrentTime(&gba->timing), gba->cpu->gprs[15], unsigned(gba->sio.mode), gba->sio.siocnt,
			gba->memory.io[0x202/2], gba->memory.io[0x200/2], gba->memory.io[0x208/2], gba->cpu->cpsr.priv,
			r->transfer, r->sync, r->startPending, r->syncPending, r->dataPending, r->ackPending, r->net->reply, r->net->syncReply, r->words[0], r->words[1]);
		MutexUnlock(r->net->mutex);
	}
	++p->frame;
	if (p->nextStall < unsigned(p->stalls.size())) {
		auto stall = p->stalls[int(p->nextStall)].toArray();
		if (p->frame >= unsigned(stall[0].toInt())) {
			++p->nextStall;
			std::this_thread::sleep_for(std::chrono::milliseconds(stall[1].toInt()));
		}
	}
	if (p->left) --p->left;
	if (!p->left && p->step < unsigned(p->steps.size())) {
		auto previous = p->steps[int(p->step)].toArray();
		if (previous.size() > 2) p->controller->getPixels().save(p->output + QString("/player-%1-").arg(p->index) + previous[2].toString() + ".png");
		++p->step;
		if (p->step < unsigned(p->steps.size())) p->left = p->steps[int(p->step)].toArray()[0].toInt();
	}
	if (p->step >= unsigned(p->steps.size())) p->done = true;
	thread->core->setKeys(thread->core, p->done ? 0 : p->steps[int(p->step)].toArray()[1].toInt());
}
}

int runRfuLoadingTest(GBAApp& app, ConfigController& config, const char* firstPath, const char* secondPath) {
	app.setQuitOnLastWindowClosed(false);
	config.setQtOption("pauseOnFocusLost", false);
	config.setOption("audioSync", 0); config.setOption("videoSync", 0); config.setOption("mute", 1);
	QString first = QDir::fromNativeSeparators(QString::fromUtf8(firstPath));
	QString second = QDir::fromNativeSeparators(QString::fromUtf8(secondPath));
	app.newWindow()->openROM(first);
	app.startMultiplayerSession(2, mPLATFORM_GBA);
	auto windows = app.windows();
	QJsonObject report;
	bool passed = true;
	int stage = 0;
	QTimer timer;
	auto matches = [&](int index, const QString& path) { return windows[index]->controller() && windows[index]->windowFilePath() == path; };
	auto check = [&](const char* name, bool result) { report[name] = result; passed &= result; };
	QObject::connect(&timer, &QTimer::timeout, &app, [&]() {
		switch (stage++) {
		case 0:
			check("sharedStartup", matches(0, first) && matches(1, first) && !app.separateMultiplayerGames());
			windows[0]->openROM(second); break;
		case 1:
			check("sharedReload", matches(0, second) && matches(1, second));
			app.broadcastRomLoad(windows[0], first);
			app.setSeparateMultiplayerGames(true); break;
		case 2:
			check("cancelQueuedSharedLoad", matches(1, second));
			windows[1]->openROM(first); break;
		case 3:
			check("independentSecondary", matches(0, second) && matches(1, first));
			windows[0]->openROM(first); break;
		case 4:
			windows[0]->openROM(second); break;
		case 5:
			check("independentPrimaryReload", matches(0, second) && matches(1, first));
			app.setSeparateMultiplayerGames(false); windows[0]->openROM(first); break;
		default:
			check("returnToShared", matches(0, first) && matches(1, first));
			timer.stop(); report["passed"] = passed;
			QFile file(QCoreApplication::applicationDirPath() + "/wireless-loading-test.json");
			if (file.open(QIODevice::WriteOnly)) file.write(QJsonDocument(report).toJson());
			windows[1]->close(); windows[0]->close();
			QTimer::singleShot(200, &app, [&app, passed]() { app.exit(passed ? 0 : 1); });
		}
	});
	timer.start(800);
	return app.exec();
}

int runRfuGameTest(GBAApp& app, ConfigController& config, const char* path) {
	RfuTestTimerGuard timerGuard(&app);
	QFile script(QString::fromUtf8(path));
	if (!script.open(QIODevice::ReadOnly)) return 2;
	auto root = QJsonDocument::fromJson(script.readAll()).object();
	if (root["network"].toObject()["device"].toString() == "pokemon" && !root.contains("networkAfterFrame")) root["networkAfterFrame"] = 30;
	auto roms = root["roms"].toArray();
	auto sequences = root["scripts"].toArray();
	QString output = root["output"].toString();
	int playerCount = roms.size();
	if ((playerCount != 1 && playerCount != 2) || sequences.size() != playerCount || output.isEmpty() || !QDir().mkpath(output)) return 2;
	app.setQuitOnLastWindowClosed(false);
	config.setQtOption("pauseOnFocusLost", false);
	config.setQtOption("pauseOnMinimize", false);
	config.setOption("skipBios", 1);
	config.setOption("useBios", 0);
	config.setOption("audioSync", root["audioSync"].toInt(0));
	config.setOption("videoSync", root["videoSync"].toInt(0));
	config.setOption("mute", root["mute"].toInt(1));
	config.setOption("volume", root["volume"].toInt(0x100));
	config.setOption("fpsTarget", QVariant(root["fpsTarget"].toDouble(60)));
	app.newWindow();
	if (playerCount == 2) app.startMultiplayerSession(2, root["platform"].toString()=="gb" ? mPLATFORM_GB : mPLATFORM_GBA);
	if(playerCount==2&&root["platform"]=="gb")app.setSeparateMultiplayerGames(true);
	auto windows = app.windows();
	if (root["serialLog"].toBool()) {
		auto* log = LogController::global();
		log->setLevels(mLOG_ALL, _mLOG_CAT_GBA_SIO);
		log->setLogFile(output + "/serial-log.txt"); log->logToFile(true);
	}
	app.multiplayerController()->setWireless(root["wirelessAtStart"].toBool(root["platform"].toString()!="gb"));
	Replay replay[2];
	for (int i = 0; i < playerCount; ++i) {
		auto& p = replay[i];
		p.index = i;
		p.gbTrace=root["diagnosticGbTrace"].toBool()&&root["platform"]=="gb"&&root["network"].toObject().isEmpty();
		p.steps = sequences[i].toArray();
		p.stalls = root["stalls"].toArray();
		for (auto entry : p.stalls) {
			auto stall = entry.toArray();
			if (stall.size() != 2 || stall[0].toInt() < 1 || stall[1].toInt() < 1 || stall[1].toInt() > 2000) return 2;
		}
		if (p.steps.isEmpty()) return 2;
		for (auto entry : p.steps) if (entry.toArray().size() < 2 || entry.toArray()[0].toInt() < 1) return 2;
		p.output = output;
		p.trace = std::fopen((output + QString("/radio-%1.txt").arg(i)).toUtf8().constData(), "w");
	}
	bool loaded = false, onlineAdapterLocked = false, networkStarted = false;
	bool onlineReset = false;
	unsigned runtimeAction = 0;
	unsigned controlSequence = 0;
	auto network = root["network"].toObject();
	auto* online = app.multiplayerController()->online();
	if(root["platform"].toString()=="gb"&&root["serialLog"].toBool())online->setProperty("gbDiagnosticOutput",output);
	if (!network.isEmpty()) online->setReplicated(network["engine"].toString() != "standard");
	online->replica()->setProperty("diagnosticOutput", output);
	if (network.contains("partnerRom")) online->setPartnerRom(network["partnerRom"].toString());
	auto startNetwork = [&]() {
		networkStarted = true;
		if (playerCount != 1) return 2;
		if (network.contains("host")) online->hostRoom(network["host"].toString(), quint16(network["port"].toInt(8765)), network["password"].toString(), network["device"].toString() == "cable", unsigned(network["players"].toInt(network["device"].toString()=="pokemon" ? 5 : 2)), network["device"].toString()=="pokemon", root["platform"].toString()=="gb" ? network["device"].toString() : QString());
		else online->connectRoom(network["address"].toString(), quint16(network["port"].toInt(8765)), network["password"].toString());
		return 0;
	};
	if (!network.isEmpty() && !root.contains("networkAfterFrame")) startNetwork();
	QElapsedTimer elapsed;
	elapsed.start();
	qint64 allDoneAt = -1;
	qint64 progressAt = 0;
	QTimer timer;
	QObject::connect(&timer, &QTimer::timeout, &app, [&]() {
		// SDL's Windows event pump can re-enter this private replay timer while
		// holding its input lock. Wait for the outer event pump before requesting
		// an emulation-thread interruption for controls or a progress snapshot.
		for (auto* window : windows) if (window && window->inputController()->gamepadDriver()
			&& !window->inputController()->gamepadDriver()->supportsPolling()) return;
		if (!loaded && (network.isEmpty() || root.contains("networkAfterFrame") || online->connected())) {
			if (!network.isEmpty()) for (auto* action : windows[0]->findChildren<QAction*>()) {
				if (action->text().contains("GBA Wireless Adapter")) onlineAdapterLocked = action->isChecked() && !action->isEnabled();
			}
			for (int i = 0; i < playerCount; ++i) {
				auto& p = replay[i];
				windows[i]->openROM(roms[i].toString());
				p.controller = windows[i]->controller();
				if (!p.controller) { app.exit(3); return; }
				p.controller->setProperty("rfuUseOriginalPacing",root["diagnosticOriginalAudioPacing"].toBool());
				if (root["serialLog"].toBool()) p.controller->setLogger(LogController::global());
				players[i] = &p;
				{
					CoreController::Interrupter interrupt(p.controller);
					p.frameCallback = p.controller->thread()->frameCallback;
					p.controller->thread()->frameCallback = frameEnded;
					p.left = p.steps[0].toArray()[0].toInt();
				}
				p.realTime = root["diagnosticPaced"].toBool() || (!network.isEmpty() && !root["normalSpeed"].toBool()); p.deadline = std::chrono::steady_clock::now();
				if (root.contains("replayFps")) p.frameMicros = 1000000 / qBound(1, root["replayFps"].toInt(60), 240);
				if (root["resetAfterStart"].toBool(true)) p.controller->reset();
				p.controller->forceFastForward(!root["normalSpeed"].toBool());
			}
			if (!root["waitForReplica"].toBool()&&!root["waitForGbReplica"].toBool()) for (int i = 0; i < playerCount; ++i) { CoreController::Interrupter interrupt(replay[i].controller); replay[i].started = true; }
			loaded = true;
			QFile connection(output + "/connection.json");
			if (connection.open(QIODevice::WriteOnly)) connection.write(QJsonDocument(QJsonObject{{"connected", online->connected()}, {"status", online->status()}}).toJson());
		}
		if (loaded && root["waitForReplica"].toBool() && online->replica()->running() && !replay[0].started) {
			for (int i = 0; i < playerCount; ++i) { CoreController::Interrupter interrupt(replay[i].controller); replay[i].deadline = std::chrono::steady_clock::now(); replay[i].started = true; }
		}
		if(loaded&&root["waitForGbReplica"].toBool()&&online->gbDiagnostics()["transport"]=="inputs"&&online->gbDiagnostics()["running"].toBool()&&!replay[0].started){for(int i=0;i<playerCount;++i){CoreController::Interrupter interrupt(replay[i].controller);replay[i].deadline=std::chrono::steady_clock::now();replay[i].started=true;}}
		if (loaded && !network.isEmpty() && !networkStarted && (root["waitForGbReplica"].toBool()?replay[0].bootFrames.load():replay[0].frame) >= unsigned(root["networkAfterFrame"].toInt())) startNetwork();
		if(loaded && online->connected() && !onlineReset && root["diagnosticResetOnline"].toBool()){onlineReset=true;for(int i=0;i<playerCount;++i)replay[i].controller->reset();}
		if (loaded && root.contains("controlFile")) {
            QFile control(root["controlFile"].toString());
            if (control.open(QIODevice::ReadOnly)) {
                auto command = QJsonDocument::fromJson(control.readAll()).object();
                auto sequence = unsigned(command["sequence"].toInt());
                auto steps = command["steps"].toArray();
                bool valid = sequence > controlSequence && !steps.isEmpty();
                for (auto step : steps) valid &= step.isArray() && step.toArray().size() >= 2 && step.toArray()[0].toInt() > 0;
                if (valid) {
                    for (int i = 0; i < playerCount; ++i) {
                        auto& p = replay[i];
                        if(root["platform"]=="gb"){std::lock_guard<std::mutex> held(p.controlsMutex);for(auto step:steps)p.pendingControls.append(step);continue;}
                        CoreController::Interrupter interrupt(p.controller);
                        bool resume = p.done; for (auto step : steps) p.steps.append(step);
                        if (resume) { p.left = p.steps[int(p.step)].toArray()[0].toInt(); p.done = false; }
                    }
                    controlSequence = sequence; allDoneAt = -1;
                    if (command["leaveRoom"].toBool()) online->leave();
                }
            }
        }
		if (loaded) {
			auto actions = root["runtimeActions"].toArray();
			if (runtimeAction < unsigned(actions.size())) {
				auto action = actions[int(runtimeAction)].toObject();
				if (replay[0].frame >= unsigned(action["frame"].toInt())) {
					for (int i = 0; i < playerCount; ++i) { CoreController::Interrupter interrupt(replay[i].controller); auto* gba = static_cast<GBA*>(replay[i].controller->thread()->core->board); if (replay[i].sioCallback && gba->sio.driver && gba->sio.driver->writeSIOCNT == traceSio) gba->sio.driver->writeSIOCNT = replay[i].sioCallback; replay[i].sioCallback = nullptr; }
					if (action["leaveRoom"].toBool()) online->leave();
					else app.multiplayerController()->setWireless(action["wireless"].toBool());
					++runtimeAction;
				}
			}
		}
		bool done = loaded;
		int progressInterval = root["progressIntervalMs"].toInt(1000);
		if (loaded && progressInterval > 0 && elapsed.elapsed() - progressAt > progressInterval) {
			progressAt = elapsed.elapsed(); QJsonObject progress;
			progress["replica"] = online->replica()->diagnostics();
			progress["pokemon"] = online->pokemonDiagnostics();
			progress["gbCable"] = online->gbDiagnostics();
			QFile connection(output + "/connection.json");
			if (connection.open(QIODevice::WriteOnly)) connection.write(QJsonDocument(QJsonObject{{"connected", online->connected()}, {"status", online->status()}}).toJson());
			for (int i = 0; i < playerCount; ++i) {
				auto& p = replay[i]; CoreController::Interrupter interrupt(p.controller);
				progress[QString("frame%1").arg(i)] = int(p.frame);
				progress[QString("step%1").arg(i)] = int(p.step);
				if (p.controller->thread()->core->platform(p.controller->thread()->core) != mPLATFORM_GBA) {
					auto* gb=static_cast<GB*>(p.controller->thread()->core->board);
                    progress[QString("serial%1").arg(i)] = QJsonObject{{"fpsTarget",p.controller->thread()->impl->sync.fpsTarget},{"audioWait",p.controller->thread()->impl->sync.audioWait},{"sb",gb->memory.io[GB_REG_SB]},{"sc",gb->memory.io[GB_REG_SC]},{"remainingBits",gb->sio.remainingBits},{"doubleSpeed",int(gb->doubleSpeed)},{"model",int(gb->model)}};
                    p.controller->getPixels().save(output+QString("/progress-%1.png").arg(i));
                    if(root["captureMemory"].toBool()){QByteArray ram(0x4000,'\0');
                        memcpy(ram.data(),gb->memory.wram,0x1000);memcpy(ram.data()+0x1000,gb->memory.wramBank,0x1000);
                        memcpy(ram.data()+0x2000,ram.constData(),0x1e00);memcpy(ram.data()+0x3f00,gb->memory.io,sizeof(gb->memory.io));memcpy(ram.data()+0x3f80,gb->memory.hram,sizeof(gb->memory.hram));
                        QFile f(output+QString("/gb-ram-%1.bin").arg(i));if(f.open(QIODevice::WriteOnly))f.write(ram);}
                    continue;
				}
				auto* gba = static_cast<GBA*>(p.controller->thread()->core->board);
				if (root["captureMemory"].toBool()) {
					QFile wram(output + QString("/wram-%1.bin").arg(i));
					if (wram.open(QIODevice::WriteOnly)) wram.write(reinterpret_cast<const char*>(gba->memory.wram), 0x40000);
					QFile iwram(output + QString("/iwram-%1.bin").arg(i));
					if (iwram.open(QIODevice::WriteOnly)) iwram.write(reinterpret_cast<const char*>(gba->memory.iwram), 0x8000);
				}
				QJsonObject serial{{"pc", double(gba->cpu->gprs[15])}, {"sio", gba->sio.siocnt}, {"rcnt", gba->sio.rcnt},
					{"time", double(uint32_t(mTimingCurrentTime(&gba->timing)))}, {"requests", p.controller->thread()->impl->requested}};
				serial["halted"] = gba->cpu->halted; serial["cpuCycles"] = gba->cpu->cycles; serial["nextEvent"] = gba->cpu->nextEvent;
				serial["audioWait"] = p.controller->thread()->impl->sync.audioWait;
                serial["fpsTarget"] = p.controller->thread()->impl->sync.fpsTarget;
				serial["coreAudioRate"] = int(p.controller->thread()->core->audioSampleRate(p.controller->thread()->core));
				serial["audioState"] = p.controller->property("qtAudioState").toInt();
				serial["audioError"] = p.controller->property("qtAudioError").toInt();
				serial["audioRecoveries"] = p.controller->property("qtAudioRecoveries").toInt();
				serial["audioSilenceReads"] = p.controller->property("qtAudioSilenceReads").toInt();
				serial["audioHighWater"] = double(p.controller->thread()->impl->sync.audioHighWater);
				serial["interruptDepth"] = p.controller->thread()->impl->interruptDepth;
				serial["timerRoot"] = gba->timing.root ? QString::fromUtf8(gba->timing.root->name) : QString();
				if (!MutexTryLock(&p.controller->thread()->impl->sync.audioBufferMutex)) {
					serial["audioSamples"] = double(mAudioBufferAvailable(p.controller->thread()->core->getAudioBuffer(p.controller->thread()->core)));
					MutexUnlock(&p.controller->thread()->impl->sync.audioBufferMutex);
				}
				if (app.multiplayerController()->wireless() && gba->sio.driver) {
					auto* radio = reinterpret_cast<GBASIORFU*>(gba->sio.driver);
					serial["phase"] = int(radio->phase); serial["command"] = int(radio->command);
					serial["pending"] = radio->networkPending; serial["reading"] = radio->networkReadWaiting;
					serial["token"] = int(radio->networkToken);
					serial["scheduled"] = bool(mTimingIsScheduled(&gba->timing, &radio->event));
					if (auto* net = radio->room->network) {
						MutexLock(&radio->room->mutex);
						serial["reply"] = int(net->replyToken); serial["sequence"] = int(net->sequence);
						serial["events"] = int(net->eventWrite - net->eventRead);
						MutexUnlock(&radio->room->mutex);
					}
				}
                if (app.multiplayerController()->onlineCable() && gba->sio.driver) {
                    auto* cable = reinterpret_cast<GBASIONetCable*>(gba->sio.driver);
                    auto* net = cable->net; MutexLock(net->mutex);
                    serial["startPending"] = cable->startPending; serial["dataPending"] = cable->dataPending;
                    serial["syncPending"] = cable->syncPending; serial["ackPending"] = cable->ackPending;
                    serial["parked"] = cable->parked; serial["clockReady"] = cable->clockReady;
                    serial["transfer"] = int(cable->transfer); serial["reply"] = int(net->reply);
                    serial["latch"] = int(net->latch); serial["seenLatch"] = int(cable->seenLatch);
                    serial["advance"] = int(net->advance); serial["seenAdvance"] = int(cable->seenAdvance);
                    serial["clockOffset"] = double(cable->clockOffset);
                    serial["ready"] = net->ready; serial["players"] = net->players;
                    MutexUnlock(net->mutex);
                }
				progress[QString("serial%1").arg(i)] = serial;
				p.controller->getPixels().save(output + QString("/progress-%1.png").arg(i));
				if (p.trace) std::fflush(p.trace);
			}
			QFile file(output + "/progress.json"); if (file.open(QIODevice::WriteOnly)) file.write(QJsonDocument(progress).toJson());
		}
		for (int i = 0; i < playerCount; ++i) done = done && replay[i].done;
		if (done && allDoneAt < 0) allDoneAt = elapsed.elapsed();
		if (!loaded && elapsed.elapsed() < 15000) return;
		if (loaded && !done && elapsed.elapsed() < root["timeoutMs"].toInt(network.isEmpty() ? 180000 : 600000)) return;
		if (done && elapsed.elapsed() - allDoneAt < root["holdMs"].toInt()) return;
		timer.stop();
		QJsonObject report;
		report["completed"] = done;
        report["elapsedMs"] = int(elapsed.elapsed());
		report["separateWindows"] = playerCount == 2 && windows[0] != windows[1];
		report["online"] = online->connected();
		report["onlineCable"] = online->connected() && online->cable();
		report["replica"] = online->replica()->diagnostics();
		report["onlineStatus"] = online->status();
		report["onlineAdapterLockedBeforeGameLoad"] = onlineAdapterLocked;
		report["automaticSeparateGames"] = app.separateMultiplayerGames();
		report["sameRadioRoom"] = false;
		GBARFURoom* room = nullptr;
		for (int i = 0; loaded && i < playerCount; ++i) {
			auto& p = replay[i];
			CoreController::Interrupter interrupt(p.controller);
			bool gbaPlatform = p.controller->thread()->core->platform(p.controller->thread()->core) == mPLATFORM_GBA;
			auto* gba = gbaPlatform ? static_cast<GBA*>(p.controller->thread()->core->board) : nullptr;
			auto* r = gba ? reinterpret_cast<GBASIORFU*>(gba->sio.driver) : nullptr;
			bool wireless = gba && app.multiplayerController()->wireless();
			if (wireless && !i) room = r->room;
			else if (wireless) report["sameRadioRoom"] = r->room == room;
			report[QString("game%1").arg(i)] = p.controller->title();
			report[QString("save%1").arg(i)] = p.controller->savePath();
			report[QString("frame%1").arg(i)] = int(p.frame);
			report[QString("audioRecoveries%1").arg(i)] = p.controller->property("qtAudioRecoveries").toInt();
			report[QString("audioSilenceReads%1").arg(i)] = p.controller->property("qtAudioSilenceReads").toInt();
			report[QString("phase%1").arg(i)] = wireless ? int(r->phase) : -1;
			report[QString("siocnt%1").arg(i)] = gba ? int(gba->sio.siocnt) : -1;
			report[QString("pc%1").arg(i)] = gba ? int(gba->cpu->gprs[15]) : -1;
			if (app.multiplayerController()->onlineCable() && gba->sio.driver) report[QString("cableBarriers%1").arg(i)] = double(reinterpret_cast<GBASIONetCable*>(gba->sio.driver)->barriers);
			if (root["diagnostic"].toBool()) for (int j = 0; j < 8; ++j) report[QString("diagnostic%1_%2").arg(i).arg(j)] = double(p.controller->thread()->core->busRead32(p.controller->thread()->core, 0x02000000 + j * 4));
			report[QString("eventScheduled%1").arg(i)] = wireless && bool(mTimingIsScheduled(&gba->timing, &r->event));
			p.controller->getPixels().save(output + QString("/final-game-%1.png").arg(i));
			windows[i]->grab().save(output + QString("/final-window-%1.png").arg(i));
			p.controller->thread()->frameCallback = p.frameCallback;
			if (p.sioCallback && gba && gba->sio.driver && gba->sio.driver->writeSIOCNT == traceSio) gba->sio.driver->writeSIOCNT = p.sioCallback;
			if (p.trace) { std::fclose(p.trace); p.trace = nullptr; }
		}
		QFile result(output + "/report.json");
		if (result.open(QIODevice::WriteOnly)) result.write(QJsonDocument(report).toJson());
		if (playerCount == 2) windows[1]->close();
		windows[0]->close();
		QTimer::singleShot(200, &app, [&app, report]() { app.exit(report["completed"].toBool() ? 0 : 1); });
	});
	timer.start(50);
	return app.exec();
}
}
