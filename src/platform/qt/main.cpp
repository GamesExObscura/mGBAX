#include "PokemonRadio.h"
#include "OnlineGbCable.h"
/* Copyright (c) 2013-2014 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// This must be defined before anything else is included.
#define SDL_MAIN_HANDLED

#include "ConfigController.h"
#include "GBAApp.h"
#include "Window.h"
#include "CoreController.h"
#include "RfuGameTest.h"
#include "OnlineWireless.h"
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>
#include <mgba/internal/gba/gba.h>

#include <mgba/core/version.h>
#include "MgbaxUpdate.h"
#include <mgba/gba/interface.h>

#ifdef BUILD_SDL
#define SDL_MAIN_HANDLED
#include "platform/sdl/sdl-events.h"
#if SDL_VERSION_ATLEAST(3, 0, 0)
#include <SDL_main.h>
#endif
#endif

#include <QLibraryInfo>
#include <QTranslator>

#ifdef BUILD_GLES2
#include <QSurfaceFormat>
#endif

#ifdef QT_STATIC
#include <QtPlugin>
#ifdef Q_OS_WIN
Q_IMPORT_PLUGIN(QJpegPlugin);
Q_IMPORT_PLUGIN(QWindowsIntegrationPlugin);
Q_IMPORT_PLUGIN(QWindowsVistaStylePlugin);
#ifdef BUILD_QT_MULTIMEDIA
Q_IMPORT_PLUGIN(QWindowsAudioPlugin);
Q_IMPORT_PLUGIN(DSServicePlugin);
#endif
#elif defined(Q_OS_MAC)
Q_IMPORT_PLUGIN(QCocoaIntegrationPlugin);
#ifdef BUILD_QT_MULTIMEDIA
Q_IMPORT_PLUGIN(CoreAudioPlugin);
Q_IMPORT_PLUGIN(AVFServicePlugin);
#endif
#elif defined(Q_OS_UNIX)
Q_IMPORT_PLUGIN(QXcbIntegrationPlugin);
Q_IMPORT_PLUGIN(QWaylandIntegrationPlugin);
#endif
#endif

#ifdef Q_OS_WIN
#include <process.h>
#include <wincon.h>
extern "C" __declspec (dllexport) DWORD NoHotPatch = 0x1;
#else
#include <unistd.h>
#endif

using namespace QGBA;

int main(int argc, char* argv[]) {
	// mGBAX.exe -v: print the version and leave before anything is created
	if (argc == 2 && MgbaxUpdate::isVersionFlag(argv[1])) {
		MgbaxUpdate::printVersion();
		return 0;
	}
#ifdef Q_OS_WIN
	AttachConsole(ATTACH_PARENT_PROCESS);
#endif
#ifdef BUILD_SDL
#if SDL_VERSION_ATLEAST(2, 0, 0) // CPP does not shortcut function lookup
	SDL_SetMainReady();
#endif
#endif

	bool rfuSelfTest = argc == 4 && strcmp(argv[1], "--rfu-self-test") == 0;
	bool rfuGameTest = argc == 3 && strcmp(argv[1], "--rfu-game-test") == 0;
	bool rfuLoadingTest = argc == 4 && strcmp(argv[1], "--rfu-loading-test") == 0;
	bool pokemonRadioTest = argc == 2 && strcmp(argv[1], "--pokemon-radio-test") == 0;
	bool gbCableTest = argc == 2 && strcmp(argv[1], "--gb-cable-test") == 0;
	bool rfuDeviceTest = argc == 6 && strcmp(argv[1], "--rfu-device-test") == 0;
	ConfigController configController;

	QLocale locale;
	if (!configController.getQtOption("language").isNull()) {
		locale = QLocale(configController.getQtOption("language").toString());
		QLocale::setDefault(locale);
	}

	if (rfuSelfTest || rfuGameTest || rfuLoadingTest || rfuDeviceTest || pokemonRadioTest || gbCableTest) {
		// The self test opens only the supplied, original diagnostic ROMs.
	} else if (configController.parseArguments(argc, argv)) {
		if (configController.args()->showHelp) {
			configController.usage(argv[0]);
			return 0;
		}
		if (configController.args()->showVersion) {
			version(argv[0]);
			return 0;
		}
	} else {
		configController.usage(argv[0]);
		return 1;
	}

	QApplication::setApplicationName(projectName);
	QApplication::setApplicationVersion(projectVersion);
#if (QT_VERSION < QT_VERSION_CHECK(6, 0, 0))
	QApplication::setAttribute(Qt::AA_UseHighDpiPixmaps, true);
#endif

#ifdef BUILD_GLES2
	QSurfaceFormat format;
	format.setVersion(3, 0);
	QSurfaceFormat::setDefaultFormat(format);
#endif

	GBAApp application(argc, argv, &configController);
	if (rfuGameTest) return runRfuGameTest(application, configController, argv[2]);
	if (rfuLoadingTest) return runRfuLoadingTest(application, configController, argv[2], argv[3]);
	if (pokemonRadioTest) return runPokemonRadioTest();
	if (gbCableTest) return runGbCableTest();
	if (rfuDeviceTest) return runRfuDeviceTest(application, configController, argv);
	if (rfuSelfTest) {
		application.setQuitOnLastWindowClosed(false);
		configController.setQtOption("pauseOnFocusLost", false);
		CoreManager manager;
		manager.setConfig(configController.config());
		manager.setMultiplayerController(application.multiplayerController());
		Window* windows[] = {application.newWindow(), application.newWindow()};
		bool menuOk = true;
		application.multiplayerController()->setWireless(false);
		for (Window* window : windows) {
			for (QAction* action : window->findChildren<QAction*>()) {
				if (action->text().contains("GBA Wireless Adapter")) menuOk = menuOk && !action->isChecked();
			}
		}
		application.multiplayerController()->setWireless(true);
		for (Window* window : windows) {
			bool found = false;
			for (QAction* action : window->findChildren<QAction*>()) {
				if (action->text().contains("GBA Wireless Adapter")) found = action->isChecked() && action->isEnabled();
			}
			menuOk = menuOk && found;
		}
		windows[0]->setController(manager.loadGame(QString::fromUtf8(argv[2])));
		windows[1]->setController(manager.loadGame(QString::fromUtf8(argv[3])));
		QTimer timer;
		int polls = 0;
		QObject::connect(&timer, &QTimer::timeout, &application, [&]() {
			bool passed = menuOk;
			QJsonObject report;
			report["menu"] = menuOk;
			for (int i = 0; i < 2; ++i) {
				auto controller = windows[i]->controller();
				if (!controller || !mCoreThreadIsActive(controller->thread())) { passed = false; continue; }
				CoreController::Interrupter interrupt(controller.get());
				mCore* core = controller->thread()->core;
				unsigned stage = core->busRead32(core, 0x02000000);
				unsigned packets = core->busRead32(core, 0x02000004);
				unsigned error = core->busRead32(core, 0x0200000C);
				report[QString("stage%1").arg(i)] = (int) stage;
				report[QString("packets%1").arg(i)] = (int) packets;
				report[QString("error%1").arg(i)] = (int) error;
				passed = passed && stage == 3 && packets > 10 && !error;
				for (QAction* action : windows[i]->findChildren<QAction*>()) {
					if (action->text().contains("GBA Wireless Adapter")) passed = passed && action->isChecked() && action->isEnabled();
				}
			}
			if (!passed && ++polls < 100) return;
			timer.stop();
			report["passed"] = passed;
			QFile output(QCoreApplication::applicationDirPath() + "/wireless-self-test.json");
			if (output.open(QIODevice::WriteOnly)) output.write(QJsonDocument(report).toJson());
			windows[0]->close();
			windows[1]->close();
			QTimer::singleShot(200, &application, [&application, passed]() { application.exit(passed ? 0 : 1); });
		});
		timer.start(100);
		return application.exec();
	}

#ifndef Q_OS_MAC
	QApplication::setWindowIcon(QIcon(":/res/mgbax-256.png"));
#endif

#ifdef Q_OS_UNIX
	QApplication::setDesktopFileName(QString("io.mgba.mGBA"));
#endif

	QTranslator qtTranslator;
#if (QT_VERSION < QT_VERSION_CHECK(6, 0, 0))
	if (qtTranslator.load(locale, "qt", "_", QLibraryInfo::location(QLibraryInfo::TranslationsPath))) {
#else
	if (qtTranslator.load(locale, "qt", "_", QLibraryInfo::path(QLibraryInfo::TranslationsPath))) {
#endif
		application.installTranslator(&qtTranslator);
	}

#ifdef QT_STATIC
	QTranslator qtStaticTranslator;
	qtStaticTranslator.load(locale, "qtbase", "_", ":/translations/");
	application.installTranslator(&qtStaticTranslator);
#endif

	QTranslator langTranslator;
	if (langTranslator.load(locale, binaryName, "-", ":/translations/")) {
		application.installTranslator(&langTranslator);
	}

	Window* w = application.newWindow();
	w->argumentsPassed();

	application.initMultiplayer();

	int ret = application.exec();
	if (ret != 0) {
		return ret;
	}
	QString invoke = application.invokeOnExit();
	if (!invoke.isNull()) {
		QByteArray proc = invoke.toUtf8();
#ifdef Q_OS_WIN
		_execl(proc.constData(), proc.constData(), NULL);
#else
		execl(proc.constData(), proc.constData(), NULL);
#endif
	}

	return ret;
}

#ifdef _WIN32
#include <mgba-util/string.h>
#include <vector>

extern "C"
int wmain(int argc, wchar_t* argv[]) {
	std::vector<char*> argv8;
	for (int i = 0; i < argc; ++i) {
		argv8.push_back(utf16to8(reinterpret_cast<uint16_t*>(argv[i]), wcslen(argv[i]) * 2));
	}
	__argv = argv8.data();
	int ret = main(argc, argv8.data());
	for (char* ptr : argv8) {
		free(ptr);
	}
	return ret;
}
#endif
