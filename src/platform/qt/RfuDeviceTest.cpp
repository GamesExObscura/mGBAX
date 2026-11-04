/* SPDX-License-Identifier: MPL-2.0 */
#include "GBAApp.h"
#include "ConfigController.h"
#include "CoreController.h"
#include "RfuTestTimerGuard.h"
#include "Window.h"
#include "OnlineWireless.h"
#include "OnlineReplica.h"
#include "InputController.h"
#include "GBAKeyEditor.h"
#include "SettingsView.h"
#if defined(BUILD_SDL_INPUT)
#include "input/SDLInputDriver.h"
#endif
#include "ShortcutController.h"
#include <QAction>
#include <QDialog>
#include <QDir>
#include <QComboBox>
#include <QClipboard>
#include <QGuiApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>
#include <QMimeData>
#include <QPushButton>
#include <QMenu>
#include <QMessageBox>
#include <QSpinBox>
#include <QTimer>
#include <QTemporaryDir>
#include <QTcpServer>
#include <QUuid>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/sio/net-cable.h>
#include <mgba/internal/gb/gb.h>

namespace QGBA {
int runRfuDeviceTest(GBAApp& app, ConfigController& config, char** argv) {
    RfuTestTimerGuard timerGuard(&app);
    app.setQuitOnLastWindowClosed(false);
    config.setQtOption("pauseOnFocusLost", false);
    config.setOption("audioSync", 0); config.setOption("videoSync", 0); config.setOption("mute", 1);
    config.setOption("skipBios", 1); config.setOption("useBios", 0);
#if defined(BUILD_SDL_INPUT)
    SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
    SDL_VirtualJoystickDesc descriptor{};
    descriptor.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    descriptor.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
    descriptor.naxes = SDL_CONTROLLER_AXIS_MAX;
    descriptor.nbuttons = SDL_CONTROLLER_BUTTON_MAX;
    descriptor.nhats = 1;
    descriptor.name = "mGBA Controller Test";
    int virtualIndex = SDL_JoystickAttachVirtualEx(&descriptor);
    SDL_Joystick* virtualPad = virtualIndex >= 0 ? SDL_JoystickOpen(virtualIndex) : nullptr;
#endif
    Window* windows[] = {app.newWindow(), app.newWindow()};
    auto* multiplayer = app.multiplayerController();
    bool replicatedDefault = multiplayer->online()->replicated();
    multiplayer->online()->setReplicated(true);
    multiplayer->setWireless(true);
    for (int i = 0; i < 2; ++i) { windows[i]->openROM(QString::fromUtf8(argv[2 + i])); windows[i]->controller()->forceFastForward(true); }
    QJsonObject report;
    bool passed = true;
    auto check = [&](const char* name, bool value) {
        report[name] = value; passed &= value;
        QFile trace(QCoreApplication::applicationDirPath() + "/wireless-device-checks.txt");
        if (trace.open(QIODevice::WriteOnly | QIODevice::Append)) trace.write(QByteArray(name) + (value ? " PASS\n" : " FAIL\n"));
    };
    check("replicatedModeIsDefault", replicatedDefault);
    auto action = [&](const char* name) { return windows[0]->findChild<QAction*>(name); };
    mCore* cores[2]{}; QString saves[2]; int saveIds[2]{}; unsigned counts[2]{};
    auto remember = [&]() {
        for (int i = 0; i < 2; ++i) {
            auto c = windows[i]->controller(); CoreController::Interrupter hold(c);
            cores[i] = c->thread()->core; saves[i] = c->savePath(); saveIds[i] = multiplayer->saveId(c.get());
            cores[i]->busWrite32(cores[i], 0x02000400, 0xC0DEC0DE);
            counts[i] = cores[i]->busRead32(cores[i], 0x02000004);
        }
    };
    auto preserved = [&](int count) {
        bool ok = true;
        for (int i = 0; i < count; ++i) {
            auto c = windows[i]->controller(); CoreController::Interrupter hold(c);
            ok &= cores[i] == c->thread()->core && saves[i] == c->savePath()
                && saveIds[i] == multiplayer->saveId(c.get()) && cores[i]->busRead32(cores[i], 0x02000400) == 0xC0DEC0DE;
        }
        return ok;
    };
    auto exchanged = [&](bool after) {
        bool ok = true;
        for (int i = 0; i < 2; ++i) {
            auto c = windows[i]->controller(); if (!c) return false;
            CoreController::Interrupter hold(c); auto* core = c->thread()->core;
            ok &= core->busRead32(core, 0x02000000) == 3 && core->busRead32(core, 0x02000004) > (after ? counts[i] + 10 : 10);
        }
        return ok;
    };
    QElapsedTimer elapsed; elapsed.start(); QTimer timer; int stage = 0;
    QList<CoreController::Interrupter> cableSwapHold;
    QPointer<QDialog> roomDialog;
    mCore* gbCore=nullptr;QString gbSave;int gbSaveId=0;GBSIODriver* gbLocal=nullptr;
    void (*gbFrame)(mCoreThread*)=nullptr;
    QTemporaryDir gbFixture(QCoreApplication::applicationDirPath()+"/gb-ui-XXXXXX");
    QTcpServer portProbe;portProbe.listen(QHostAddress::LocalHost,0);const auto testPort=portProbe.serverPort();portProbe.close();
    bool clipboardChecked = true;
    auto finish = [&]() {
        timer.stop(); report["passed"] = passed;
        report["stage"] = stage;
        report["onlineStatus"] = multiplayer->online()->status();
        for (int i = 0; i < 2; ++i) if (windows[i] && windows[i]->controller()) {
            auto c = windows[i]->controller(); CoreController::Interrupter hold(c); auto* core = c->thread()->core;
            if(core->platform(core)!=mPLATFORM_GBA)continue;
            for (int j = 0; j < 4; ++j) report[QString("status%1_%2").arg(i).arg(j)] = double(core->busRead32(core, 0x02000000 + j * 4));
            report[QString("sio%1").arg(i)] = int(core->busRead16(core, 0x04000128));
            report[QString("irq%1").arg(i)] = int(core->busRead16(core, 0x04000202));
            report[QString("multi%1").arg(i)] = double(core->busRead32(core, 0x04000120));
        }
        QFile file(QCoreApplication::applicationDirPath() + "/wireless-device-test.json");
        if (file.open(QIODevice::WriteOnly)) file.write(QJsonDocument(report).toJson());
        if (roomDialog) roomDialog->close();
        if (windows[1]) windows[1]->close(); windows[0]->close();
        QTimer::singleShot(200, &app, [&app, passed]() { app.exit(passed ? 0 : 1); });
    };
    QTimer modalWatch;
    QObject::connect(&modalWatch,&QTimer::timeout,&app,[&](){for(auto* widget:QApplication::topLevelWidgets())if(auto* box=qobject_cast<QMessageBox*>(widget)){report["unexpectedDialog"]=box->text();check("noUnexpectedDialog",false);box->done(QMessageBox::Ignore);}});
    modalWatch.start(100);
    QObject::connect(&timer, &QTimer::timeout, &app, [&]() {
        // SDL can dispatch Windows timer messages while its global input lock
        // is held. Do not interrupt a core from that nested message loop: the
        // core may itself be polling the same controller lock.
        for (auto* window : windows) if (window && window->inputController()->gamepadDriver()
            && !window->inputController()->gamepadDriver()->supportsPolling()) return;
        QFile trace(QCoreApplication::applicationDirPath() + "/wireless-device-stage.txt");
        if (trace.open(QIODevice::WriteOnly)) trace.write(QByteArray::number(stage));
        if (elapsed.elapsed() > 25000 || !passed) { if (passed) check("timeout", false); finish(); return; }
        switch (stage) {
        case 0: {
            if (!exchanged(false)) return;
            check("wirelessExchange", true); remember();
#if defined(BUILD_SDL_INPUT)
            auto* input = windows[0]->inputController();
            check("sdlControllerBackendAvailable", input->gamepadDriver() && input->gamepadDriver()->visibleName() == "SDL");
            check("virtualControllerDetected", virtualPad && input->connectedGamepads().contains("mGBA Controller Test"));
            if (virtualPad) {
                input->setGamepad(virtualIndex);
                mInputBindKey(input->map(), SDL_BINDING_CONTROLLER, SDL_CONTROLLER_BUTTON_A, GBA_KEY_A);
                SDL_JoystickSetVirtualButton(virtualPad, SDL_CONTROLLER_BUTTON_A, 1);
                input->gamepadDriver()->update();
                check("controllerButtonPressMapped", input->pollEvents() & (1 << GBA_KEY_A));
                SDL_JoystickSetVirtualButton(virtualPad, SDL_CONTROLLER_BUTTON_A, 0);
                input->gamepadDriver()->update();
                check("controllerButtonReleaseMapped", !(input->pollEvents() & (1 << GBA_KEY_A)));
            }
            windows[0]->openSettingsWindow(SettingsView::Page::CONTROLLERS);
            bool controllersPage = false;
            for (auto* top : QApplication::topLevelWidgets()) {
                auto* settings = qobject_cast<SettingsView*>(top);
                if (!settings) continue;
                for (auto* editor : settings->findChildren<GBAKeyEditor*>())
                    for (auto* combo : editor->findChildren<QComboBox*>())
                        controllersPage |= combo->findText("mGBA Controller Test") >= 0 && editor->isVisible();
                settings->close();
            }
            check("controllersSettingsPageAvailable", controllersPage);
            check("qtAudioStillSelected", config.getQtOption("audioDriver").isNull() || config.getQtOption("audioDriver").toInt() == 0);
#endif
            check("redundantMultiplayerItemsRemoved", !action("rfuHotkey") && !action("mpLoadGame"));
            auto* shortcuts = windows[0]->findChild<ShortcutController*>();
            check("adapterAvailableInShortcutsModel", shortcuts && shortcuts->shortcut("rfu")); if (!shortcuts) return;
            bool shownInMenu = false;
            for (auto* menu : windows[0]->findChildren<QMenu*>()) for (auto* entry : menu->actions()) shownInMenu |= entry->objectName() == "rfu";
            check("adapterToggleRemovedFromMenu", !shownInMenu && action("rfu"));
            shortcuts->updateKey("rfu", QKeySequence("Ctrl+Alt+F8")[0].toCombined()); config.write();
            bool configured = true;
            for (auto* window : windows) { auto* toggle = window->findChild<QAction*>("rfu"); configured &= toggle && toggle->shortcut() == QKeySequence("Ctrl+Alt+F8") && !toggle->autoRepeat() && toggle->shortcutContext() == Qt::WindowShortcut; }
            check("programmableHotkeyInBothWindows", configured);
            check("hotkeySaved", config.getQtOption("rfu", "shortcutKey").toString() == "Ctrl+Alt+F8");
            action("rfu")->trigger(); ++stage; break;
        }
        case 1:
            check("hotUnplugPreservesCoreRamSave", !multiplayer->wireless() && preserved(2));
            for (int i = 0; i < 2; ++i) { windows[i]->openROM(QString::fromUtf8(argv[4 + i])); windows[i]->controller()->forceFastForward(true); }
            ++stage; break;
        case 2:
            if (!exchanged(false)) return;
            check("cableMultiplayerExchange", true);
            // This cable-only diagnostic waits on a cable IRQ and cannot speak
            // RFU. Pause it across the reversible peripheral-identity check;
            // running its cable protocol against RFU can intentionally strand
            // that diagnostic before the adapter is changed back.
            for (auto* window : windows) cableSwapHold.append(window->controller());
            remember(); action("rfu")->trigger(); ++stage; break;
        case 3:
            check("hotPlugPreservesCableGame", multiplayer->wireless() && preserved(2));
            action("rfu")->trigger(); cableSwapHold.clear(); ++stage; break;
        case 4:
            if (!exchanged(true)) return;
            check("cableExchangeResumesWithoutReset", !multiplayer->wireless() && preserved(2));
            windows[1]->close(); windows[1] = nullptr; ++stage; break;
        case 5: {
            if (!multiplayer->canUseOnlineRoom()) return;
            auto* c = windows[0]->controller().get(); int saveId = multiplayer->saveId(c);
            multiplayer->reserveOnlinePlayer(c, 1, saveId);
            check("onlineIdentityResolvesWithoutLocalLookup", multiplayer->playerId(c) == 1 && multiplayer->saveId(c) == saveId);
            multiplayer->releaseOnlinePlayer(c);
            multiplayer->online()->showDialog(windows[0]);
            roomDialog = windows[0]->findChild<QDialog*>("wirelessRoomDialog");
            check("directHostDialog", bool(roomDialog)); if (!roomDialog) return;
            check("legacySelectorRemoved", !roomDialog->findChild<QComboBox*>("roomEngine"));
            auto* connections = roomDialog->findChild<QComboBox*>("roomDevice");
            check("connectionLabelsAreConcise", connections && connections->count() == 5
                && connections->itemText(2) == "Pokemon Wireless"
                && connections->itemText(3) == "GB Link Cable"
                && connections->itemText(4) == "GBC Link Cable");
            auto* ip = roomDialog->findChild<QComboBox*>("hostIp");
            check("hostIpDisplayed", ip && ip->count() > 0);
            auto* copy = roomDialog->findChild<QPushButton*>("copyHostIp");
            auto* refresh = roomDialog->findChild<QPushButton*>("refreshHostIp");
            if (ip && !ip->currentData().toString().isEmpty() && copy && refresh) {
                auto* clipboard = QGuiApplication::clipboard();
                auto original = std::make_shared<QMimeData>();
                if (const auto* mime = clipboard->mimeData()) for (const auto& format : mime->formats()) original->setData(format, mime->data(format));
                clipboardChecked = false;
                // Clipboard ownership crosses a Windows message boundary. Verify
                // after returning to the event loop, preserving every old format.
                QTimer::singleShot(20, &app, [&, original, clipboard, copy]() {
                    copy->click();
                    QTimer::singleShot(50, &app, [&, original, clipboard]() {
                        auto* currentIp = roomDialog->findChild<QComboBox*>("hostIp");
                        bool copied = clipboard->text() == currentIp->currentData().toString();
                        check("hostIpCopy", copied);
                        if (copied) {
                            auto* restore = new QMimeData;
                            for (const auto& format : original->formats()) restore->setData(format, original->data(format));
                            clipboard->setMimeData(restore);
                        }
                        clipboardChecked = true;
                    });
                });
                auto selected = ip->currentData(); refresh->click();
                check("hostIpRefreshPreservesSelection", ip->currentData() == selected);
            } else check("hostIpControls", ip && copy && refresh && copy->isEnabled() == !ip->currentData().toString().isEmpty());
            roomDialog->findChild<QSpinBox*>("hostPort")->setValue(testPort);
            roomDialog->findChild<QComboBox*>("roomDevice")->setCurrentIndex(1);
            roomDialog->findChild<QSpinBox*>("roomPlayers")->setValue(5);
            check("wirelessRoomAllowsFive", roomDialog->findChild<QSpinBox*>("roomPlayers")->maximum() == 5);
            roomDialog->findChild<QLineEdit*>("hostPassphrase")->setText(QUuid::createUuid().toString());
            roomDialog->grab().save(QCoreApplication::applicationDirPath() + "/wireless-room-host.png");
            roomDialog->findChild<QPushButton*>("hostRoomButton")->click(); ++stage; break;
        }
        case 6:
            if (!clipboardChecked) return;
            if (!multiplayer->online()->connected()) return;
            check("hostWorksWithGameAlreadyLoaded", multiplayer->wireless() && preserved(1));
            check("replicatedWirelessCapacityFive", multiplayer->online()->status().contains("1 / 5"));
            check("adapterToggleAvailableOnline", action("rfu")->isEnabled());
            action("rfu")->trigger(); ++stage; break;
        case 7:
            check("hotUnplugLeavesRoomAndRestoresCable", !multiplayer->online()->connected() && !multiplayer->wireless() && preserved(1));
            roomDialog->findChild<QComboBox*>("roomDevice")->setCurrentIndex(0);
            check("cableRoomAllowsFour", roomDialog->findChild<QSpinBox*>("roomPlayers")->value() == 4 && roomDialog->findChild<QSpinBox*>("roomPlayers")->maximum() == 4);
            roomDialog->findChild<QPushButton*>("hostRoomButton")->click(); ++stage; break;
        case 8:
            if (!multiplayer->online()->connected()) return;
            check("onlineCableSelectedFromHostDialog", multiplayer->online()->cable() && !multiplayer->wireless() && preserved(1));
            check("replicatedCableCapacityFour", multiplayer->online()->status().contains("1 / 4"));
            check("replicaWaitsForOtherPc", !multiplayer->online()->replica()->running() && !multiplayer->onlineCable() && multiplayer->onlineController() == windows[0]->controller().get());
            multiplayer->online()->leave(); ++stage; break;
        case 9:
            check("leavingOnlineCablePreservesLocalCableGame", !multiplayer->online()->connected() && !multiplayer->onlineCable() && !multiplayer->wireless() && preserved(1));
            multiplayer->online()->setReplicated(false);
            check("legacyBackendAvailableForInternalTests", !multiplayer->online()->replicated());
            check("standardDoesNotRequestPartnerRom", roomDialog->findChild<QLineEdit*>("partnerRom")->isHidden());
            multiplayer->online()->hostRoom({}, testPort, QUuid::createUuid().toString(), true, 4); ++stage; break;
        case 10:
            if (!multiplayer->online()->connected()) return;
            check("standardCableCapacityFour", multiplayer->online()->status().contains("1 / 4") && multiplayer->onlineCable() && preserved(1));
            multiplayer->online()->leave();
            roomDialog->findChild<QComboBox*>("roomDevice")->setCurrentIndex(1);
            multiplayer->online()->hostRoom({}, testPort, QUuid::createUuid().toString(), false, 5); ++stage; break;
        case 11:
            if (!multiplayer->online()->connected()) return;
            check("standardWirelessCapacityFive", multiplayer->online()->status().contains("1 / 5") && multiplayer->wireless() && preserved(1));
            multiplayer->online()->leave(); ++stage; break;
        case 12:
            check("standardLeavePreservesGame", !multiplayer->online()->connected() && preserved(1));
            multiplayer->online()->setReplicated(true);
            roomDialog->findChild<QComboBox*>("roomDevice")->setCurrentIndex(2);
            check("pokemonDoesNotRequestPartnerRom", roomDialog->findChild<QLineEdit*>("partnerRom")->isHidden());
            check("pokemonCapacityFive", roomDialog->findChild<QSpinBox*>("roomPlayers")->value() == 5);
            roomDialog->findChild<QPushButton*>("hostRoomButton")->click();
            check("pokemonRejectsOtherGamesWithoutChangingThem", !multiplayer->online()->connected() && multiplayer->online()->status().contains("Load your Pokemon") && preserved(1));
            ++stage; break;
        case 13: {
            roomDialog->close();
            // Use ordinary frame pacing for the GB lifecycle fixture, rather
            // than the unbounded cable diagnostic's fast-forward configuration.
            config.setOption("audioSync", 1);
            for(const char* option:{"savegamePath","savestatePath","screenshotPath","cheatsPath"})config.setOption(option,gbFixture.path());
            QByteArray rom(32768,'\0');rom[0x100]=char(0x18);rom[0x101]=char(0xfe);rom[0x143]=char(0x80);
            const auto logo=QByteArray::fromHex("ceed6666");
            rom.replace(0x104,logo.size(),logo);
            unsigned checksum=0;for(int i=0x134;i<=0x14c;++i)checksum=checksum-unsigned(uint8_t(rom[i]))-1;rom[0x14d]=char(checksum);
            QString path=gbFixture.filePath("online-ui.gb");QFile file(path);
            check("gbUiFixtureCreated",file.open(QIODevice::WriteOnly)&&file.write(rom)==rom.size());file.close();
            if(!gbFixture.isValid())report["gbFixtureError"]=gbFixture.errorString();
            windows[0]->openROM(path);++stage;break;
        }
        case 14: {
            auto c=windows[0]->controller();report["gbLoadedPlatform"]=c?int(c->platform()):-9;if(!c||c->platform()!=mPLATFORM_GB)return;
            {CoreController::Interrupter hold(c);gbCore=c->thread()->core;gbSave=c->savePath();gbSaveId=multiplayer->saveId(c.get());gbLocal=static_cast<GB*>(gbCore->board)->sio.driver;gbFrame=c->thread()->frameCallback;gbCore->busWrite8(gbCore,0xc100,0x6b);}
            multiplayer->online()->showDialog(windows[0]);roomDialog=windows[0]->findChild<QDialog*>("wirelessRoomDialog");if(!roomDialog)return;
            auto* device=roomDialog->findChild<QComboBox*>("roomDevice");auto* players=roomDialog->findChild<QSpinBox*>("roomPlayers");
            check("gbRoomAvailableWithGbLoaded",multiplayer->canUseOnlineRoom()&&device->currentIndex()==3&&roomDialog->findChild<QPushButton*>("hostRoomButton")->isEnabled());
            check("gbRoomTwoOwnGames",players->maximum()==2&&players->value()==2&&roomDialog->findChild<QLineEdit*>("partnerRom")->isHidden());
            device->setCurrentIndex(4);check("gbcRoomAlsoTwoOwnGames",players->maximum()==2&&roomDialog->findChild<QLineEdit*>("partnerRom")->isHidden());
            roomDialog->findChild<QSpinBox*>("hostPort")->setValue(testPort);roomDialog->findChild<QLineEdit*>("hostPassphrase")->setText(QUuid::createUuid().toString());roomDialog->findChild<QPushButton*>("hostRoomButton")->click();++stage;break;
        }
        case 15: {
            if(!multiplayer->online()->connected())return;auto c=windows[0]->controller();
            {CoreController::Interrupter hold(c);check("gbOnlinePreservesCoreRamSaveIdentity",c->thread()->core==gbCore&&c->savePath()==gbSave&&multiplayer->saveId(c.get())==gbSaveId&&gbCore->busRead8(gbCore,0xc100)==0x6b&&static_cast<GB*>(gbCore->board)->sio.driver!=gbLocal);}
            multiplayer->online()->leave();
            {CoreController::Interrupter hold(c);check("gbLeaveRestoresOriginalLocalDriverAndFrameCallback",static_cast<GB*>(gbCore->board)->sio.driver==gbLocal&&c->thread()->frameCallback==gbFrame&&c->thread()->core==gbCore&&c->savePath()==gbSave&&gbCore->busRead8(gbCore,0xc100)==0x6b);}
            ++stage;break;
        }
        default:
            finish();
        }
    });
    timer.start(100);
    int result = app.exec();
#if defined(BUILD_SDL_INPUT)
    if (virtualPad) SDL_JoystickClose(virtualPad);
    if (virtualIndex >= 0) SDL_JoystickDetachVirtual(virtualIndex);
    SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
#endif
    return result;
}
}
