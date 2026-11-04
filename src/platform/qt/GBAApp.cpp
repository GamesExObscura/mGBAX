/* Copyright (c) 2013-2014 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "GBAApp.h"
#include "MgbaxUpdate.h"
#include <QTimer>

#include "AudioProcessor.h"
#include "CoreController.h"
#include "CoreManager.h"
#include "ConfigController.h"
#include "Display.h"
#include "LogController.h"
#include "VFileDevice.h"
#include "Window.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileOpenEvent>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QIcon>
#include <QPalette>
#include <QScreen>
#include <QTextStream>
#include <QVector>
#include <QWindow>

#include "InputController.h"

#include <mgba/core/version.h>
#include <mgba/feature/updater.h>
#include <mgba-util/socket.h>
#include <mgba-util/vfs.h>

#ifdef USE_SQLITE3
#include "feature/sqlite3/no-intro.h"
#endif

#ifdef USE_DISCORD_RPC
#include "DiscordCoordinator.h"
#endif

#ifdef BUILD_SDL
#include "input/SDLInputDriver.h"
#endif

using namespace QGBA;

static GBAApp* g_app = nullptr;

GBAApp::GBAApp(int& argc, char* argv[], ConfigController* config)
	: QApplication(argc, argv)
	, m_configController(config)
	, m_updater(config)
	, m_monospace(QFontDatabase::systemFont(QFontDatabase::FixedFont))
{
	g_app = this;
	setAttribute(Qt::AA_DontCreateNativeWidgetSiblings);

#ifdef BUILD_SDL
#if !SDL_VERSION_ATLEAST(2, 0, 0)
	SDL_Init(SDL_INIT_NOPARACHUTE);
#else
	SDL_Init(0);
#endif
#endif

	SocketSubsystemInit();
	qRegisterMetaType<const uint32_t*>("const uint32_t*");
	qRegisterMetaType<mCoreThread*>("mCoreThread*");

	if (!m_configController->getQtOption("displayDriver").isNull()) {
		Display::setDriver(static_cast<Display::Driver>(m_configController->getQtOption("displayDriver").toInt()));
	}

	reloadGameDB();

	m_manager.setConfig(m_configController->config());
	m_manager.setMultiplayerController(&m_multiplayer);

	if (!m_configController->getQtOption("audioDriver").isNull()) {
		AudioProcessor::setDriver(static_cast<AudioProcessor::Driver>(m_configController->getQtOption("audioDriver").toInt()));
	}

	LogController::installMessageHandler();
	LogController::global()->load(m_configController);

#ifdef USE_DISCORD_RPC
	ConfigOption* useDiscordPresence = m_configController->addOption("useDiscordPresence");
	useDiscordPresence->addBoolean(tr("Enable Discord Rich Presence"));
	useDiscordPresence->connect([](const QVariant& value) {
		if (value.toBool()) {
			DiscordCoordinator::init();
		} else {
			DiscordCoordinator::deinit();
		}
	}, this);
	m_configController->updateOption("useDiscordPresence");
#endif

#if (QT_VERSION >= QT_VERSION_CHECK(5, 9, 0))
	m_netman.setRedirectPolicy(QNetworkRequest::NoLessSafeRedirectPolicy);
#endif

	cleanupAfterUpdate();

	connect(this, &GBAApp::aboutToQuit, this, &GBAApp::cleanup);
	// mGBAX checks its own GitHub releases, not the upstream mGBA feed. Left for
	// a few seconds so a game started from the command line is already loaded.
	if (m_configController->getOption("updateAutoCheck", 1).toInt()) {
		QTimer::singleShot(4000, this, []() { MgbaxUpdate::check(nullptr, false); });
	}
}

void GBAApp::cleanup() {
	m_workerThreads.waitForDone();

	while (!m_workerJobs.isEmpty()) {
		finishJob(m_workerJobs.firstKey());
	}

#ifdef USE_SQLITE3
	if (m_db) {
		NoIntroDBDestroy(m_db);
	}
#endif

#ifdef USE_DISCORD_RPC
	DiscordCoordinator::deinit();
#endif
}

bool GBAApp::event(QEvent* event) {
	if (event->type() == QEvent::FileOpen) {
		CoreController* core = m_manager.loadGame(static_cast<QFileOpenEvent*>(event)->file());
		m_windows[0]->setController(core);
		return true;
	}
	return QApplication::event(event);
}

Window* GBAApp::newWindowInternal() {
	if (m_windows.count() >= MAX_GBAS) {
		return nullptr;
	}
	Window* w = new Window(&m_manager, m_configController, m_windows.count());
	connect(w, &Window::destroyed, [this, w]() {
		m_windows.removeAll(w);
		for (Window* w : m_windows) {
			w->updateMultiplayerStatus(m_windows.count() < MAX_GBAS);
		}
	});
	m_windows.append(w);
	w->setAttribute(Qt::WA_DeleteOnClose);
	w->loadConfig();
	return w;
}

Window* GBAApp::newWindow() {
	Window* w = newWindowInternal();
	if (!w) {
		return nullptr;
	}
	w->show();
	w->multiplayerChanged();
	for (Window* w : m_windows) {
		w->updateMultiplayerStatus(m_windows.count() < MAX_GBAS);
	}
	return w;
}

GBAApp* GBAApp::app() {
	return g_app;
}

void GBAApp::pauseAll(QList<Window*>* paused) {
	for (auto& window : m_windows) {
		if (!window->controller() || window->controller()->isPaused()) {
			continue;
		}
		window->controller()->setPaused(true);
		paused->append(window);
	}
}

void GBAApp::continueAll(const QList<Window*>& paused) {
	for (auto& window : paused) {
		if (window->controller()) {
			window->controller()->setPaused(false);
		}
	}
}

QString GBAApp::getOpenFileName(QWidget* owner, const QString& title, const QString& filter, const QString& path) {
	QList<Window*> paused;
	QString base(path);
	if (base.isNull()) {
		base = m_configController->getOption("lastDirectory");
	}
	pauseAll(&paused);
	QString filename = QFileDialog::getOpenFileName(owner, title, base, filter);
	continueAll(paused);
	if (!filename.isEmpty()) {
		m_configController->setOption("lastDirectory", QFileInfo(filename).dir().canonicalPath());
	}
	return filename;
}

QStringList GBAApp::getOpenFileNames(QWidget* owner, const QString& title, const QString& filter, const QString& path) {
	QList<Window*> paused;
	QString base(path);
	if (base.isNull()) {
		base = m_configController->getOption("lastDirectory");
	}
	pauseAll(&paused);
	QStringList filenames = QFileDialog::getOpenFileNames(owner, title, base, filter);
	continueAll(paused);
	if (!filenames.isEmpty()) {
		m_configController->setOption("lastDirectory", QFileInfo(filenames.at(0)).dir().canonicalPath());
	}
	return filenames;
}

QString GBAApp::getSaveFileName(QWidget* owner, const QString& title, const QString& filter, const QString& path) {
	QList<Window*> paused;
	QString base(path);
	if (base.isNull()) {
		base = m_configController->getOption("lastDirectory");
	}
	pauseAll(&paused);
	QString filename = QFileDialog::getSaveFileName(owner, title, base, filter);
	continueAll(paused);
	if (!filename.isEmpty()) {
		m_configController->setOption("lastDirectory", QFileInfo(filename).dir().canonicalPath());
	}
	return filename;
}

QString GBAApp::getOpenDirectoryName(QWidget* owner, const QString& title, const QString& path) {
	QList<Window*> paused;
	pauseAll(&paused);
	QString filename = QFileDialog::getExistingDirectory(owner, title, !path.isNull() ? path : m_configController->getOption("lastDirectory"));
	continueAll(paused);
	if (path.isNull() && !filename.isEmpty()) {
		m_configController->setOption("lastDirectory", QFileInfo(filename).dir().canonicalPath());
	}
	return filename;
}

QString GBAApp::dataDir() {
#ifdef DATADIR
	QString path = QString::fromUtf8(DATADIR);
	if (path.startsWith("./") || path.startsWith("../")) {
		path = QCoreApplication::applicationDirPath() + "/" + path;
	}
#else
	QString path = QCoreApplication::applicationDirPath();
#ifdef Q_OS_MAC
	path += QLatin1String("/../Resources");
#endif
#endif
	return path;
}

#ifdef USE_SQLITE3
bool GBAApp::reloadGameDB() {
	NoIntroDB* db = nullptr;
	db = NoIntroDBLoad((ConfigController::configDir() + "/nointro.sqlite3").toUtf8().constData());
	if (db && m_db) {
		NoIntroDBDestroy(m_db);
	}
	if (db) {
		std::shared_ptr<GameDBParser> parser = std::make_shared<GameDBParser>(db);
		submitWorkerJob(std::bind(&GameDBParser::parseNoIntroDB, parser));
		m_db = db;
		return true;
	}
	return false;
}
#else
bool GBAApp::reloadGameDB() {
	return false;
}
#endif

QNetworkAccessManager* GBAApp::netman() {
	return &m_netman;
}

QNetworkReply* GBAApp::httpGet(const QUrl& url) {
	QNetworkRequest req(url);
	req.setHeader(QNetworkRequest::UserAgentHeader,
	              QString("%1/%2 (+https://mgba.io) is definitely not Mozilla/5.0")
	              .arg(projectName)
	              .arg(projectVersion));
	return m_netman.get(req);
}

qint64 GBAApp::submitWorkerJob(std::function<void ()>&& job, std::function<void ()>&& callback) {
	return submitWorkerJob(std::move(job), nullptr, std::move(callback));
}

qint64 GBAApp::submitWorkerJob(std::function<void ()>&& job, QObject* context, std::function<void ()>&& callback) {
	qint64 jobId = m_nextJob;
	++m_nextJob;
	WorkerJob* jobRunnable = new WorkerJob(jobId, std::move(job), this);
	m_workerJobs.insert(jobId, jobRunnable);
	if (callback) {
		waitOnJob(jobId, context, std::move(callback));
	}
	m_workerThreads.start(jobRunnable);
	return jobId;
}

bool GBAApp::removeWorkerJob(qint64 jobId) {
	for (auto& job : m_workerJobCallbacks.values(jobId)) {
		disconnect(job);
	}
	m_workerJobCallbacks.remove(jobId);
	if (!m_workerJobs.contains(jobId)) {
		return true;
	}
	bool success = false;
#if (QT_VERSION >= QT_VERSION_CHECK(5, 9, 0))
	success = m_workerThreads.tryTake(m_workerJobs[jobId]);
#endif
	if (success) {
		m_workerJobs.remove(jobId);
	}
	return success;
}

bool GBAApp::waitOnJob(qint64 jobId, QObject* context, std::function<void ()>&& callback) {
	if (!m_workerJobs.contains(jobId)) {
		return false;
	}
	if (!context) {
		context = this;
	}
	QMetaObject::Connection connection = connect(this, &GBAApp::jobFinished, context,
	                                             [jobId, callback = std::move(callback)](qint64 testedJobId) {
		if (jobId != testedJobId) {
			return;
		}
		callback();
	});
	m_workerJobCallbacks.insert(m_nextJob, connection);
	return true;
}

void GBAApp::suspendScreensaver() {
#ifdef BUILD_SDL
	SDL::suspendScreensaver();
#endif
}

void GBAApp::resumeScreensaver() {
#ifdef BUILD_SDL
	SDL::resumeScreensaver();
#endif
}

void GBAApp::setScreensaverSuspendable(bool suspendable) {
	UNUSED(suspendable);
#ifdef BUILD_SDL
	SDL::setScreensaverSuspendable(suspendable);
#endif
}

void GBAApp::cleanupAfterUpdate() {
	// Remove leftover updater if there's one present
	QDir configDir(ConfigController::configDir());
	QString extractedPath = configDir.filePath(QLatin1String("updater"));
#ifdef Q_OS_WIN
	extractedPath += ".exe";
#endif
	QFile updater(extractedPath);
	if (updater.exists()) {
		updater.remove();
	}

#ifdef Q_OS_WIN
	// Remove the installer exe if we downloaded that too
	extractedPath = configDir.filePath(QLatin1String("update.exe"));
	QFile update(extractedPath);
	if (update.exists()) {
		update.remove();
	}
#endif
}

void GBAApp::restartForUpdate() {
	QFileInfo updaterPath(m_updater.updateInfo().url.path());
	QDir cacheDir(ConfigController::cacheDir());
	if (updaterPath.suffix() == "exe") {
		m_invokeOnExit = cacheDir.filePath(QLatin1String("update.exe"));
	} else {
		QFile updater(":/updater");
		QString extractedPath = cacheDir.filePath(QLatin1String("updater"));
	#ifdef Q_OS_WIN
		extractedPath += ".exe";
	#endif
		updater.copy(extractedPath);
	#ifndef Q_OS_WIN
		QFile(extractedPath).setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
	#endif
		m_invokeOnExit = std::move(extractedPath);
	}

	for (auto& window : m_windows) {
		window->deleteLater();
	}
	QMetaObject::invokeMethod(this, "quit", Qt::QueuedConnection);
}

void GBAApp::finishJob(qint64 jobId) {
	m_workerJobs.remove(jobId);
	emit jobFinished(jobId);
	m_workerJobCallbacks.remove(jobId);
}

void GBAApp::initMultiplayer() {
	QStringList fnames = m_configController->fileNames();
	if (fnames.count() < 2) {
		return;
	}

	Window* w = m_windows[0];
	for (const auto& fname : fnames) {
		if (!w) {
			w = newWindow();
		}
		if (!w) {
			break;
		}
		CoreController* core = m_manager.loadGame(fname);
		w->setController(core);
		w = nullptr;
	}
}

GBAApp::WorkerJob::WorkerJob(qint64 id, std::function<void ()>&& job, GBAApp* owner)
	: m_id(id)
	, m_job(std::move(job))
	, m_owner(owner)
{
	setAutoDelete(true);
}

void GBAApp::WorkerJob::run() {
	m_job();
	QMetaObject::invokeMethod(m_owner, "finishJob", Q_ARG(qint64, m_id));
}

QVector<QRect> GBAApp::computeMultiplayerLayout(const QRect& a, int playerCount) const {
	QVector<QRect> rects;
	if (playerCount <= 1) {
		rects.append(a);
		return rects;
	}
	if (playerCount == 2) {
		int halfW = a.width() / 2;
		rects.append(QRect(a.left(),          a.top(), halfW,             a.height()));
		rects.append(QRect(a.left() + halfW,  a.top(), a.width() - halfW, a.height()));
		return rects;
	}
	int halfW = a.width() / 2;
	int halfH = a.height() / 2;
	rects.append(QRect(a.left(),         a.top(),         halfW,             halfH));
	rects.append(QRect(a.left() + halfW, a.top(),         a.width() - halfW, halfH));
	rects.append(QRect(a.left(),         a.top() + halfH, halfW,             a.height() - halfH));
	rects.append(QRect(a.left() + halfW, a.top() + halfH, a.width() - halfW, a.height() - halfH));
	return rects;
}

void GBAApp::applyPerPlayerInputProfile(Window* window, int playerIndex) {
	if (!window) {
		return;
	}
	QString iniPath = QDir(ConfigController::configDir())
		.filePath(QStringLiteral("qt-mp-p%1.ini").arg(playerIndex + 1));
	QFileInfo fi(iniPath);
	if (!fi.exists()) {
		QFile f(iniPath);
		if (f.open(QIODevice::WriteOnly | QIODevice::Text)) {
			QTextStream out(&f);
			out << "; Per-window input config for multiplayer player " << (playerIndex + 1) << "\n";
			out << "; Edit gamepad/keyboard bindings here for this window only.\n";
			out << "[input]\n";
			f.close();
		}
	}
	InputController* ic = window->inputController();
	if (ic) {
		ic->loadInputOverlay(iniPath);
	}
}

bool GBAApp::startMultiplayerSession(int playerCount, mPlatform platform) {
	if (m_windows.isEmpty()) {
		return false;
	}
	if (playerCount < 2) {
		return false;
	}
	if (platform == mPLATFORM_GB && playerCount > 2) {
		playerCount = 2;
	}
	if (playerCount > MAX_GBAS) {
		playerCount = MAX_GBAS;
	}
	++m_multiplayerGeneration;

	Window* primary = m_windows.first();
	if (!m_multiplayerActive) {
		m_savedFirstGeometry = primary->geometry();
	}
	primary->setManagedMultiplayer(true);

	QScreen* screen = nullptr;
	if (primary->windowHandle()) {
		screen = primary->windowHandle()->screen();
	}
	if (!screen) {
		screen = QGuiApplication::primaryScreen();
	}
	QRect avail = screen ? screen->availableGeometry() : QRect(0, 0, 1280, 720);
	QVector<QRect> layout = computeMultiplayerLayout(avail, playerCount);

	primary->setGeometry(layout[0]);
	applyPerPlayerInputProfile(primary, 0);

	// Drop any stale (already-deleted) secondaries from prior sessions
	for (int i = m_secondaryWindows.size() - 1; i >= 0; --i) {
		if (!m_secondaryWindows[i]) {
			m_secondaryWindows.removeAt(i);
		}
	}

	// Close excess secondaries down to playerCount - 1
	while (m_secondaryWindows.size() > playerCount - 1) {
		QPointer<Window> wp = m_secondaryWindows.takeLast();
		if (wp) {
			wp->close();
		}
	}

	// Spawn additional secondaries up to playerCount - 1
	while (m_secondaryWindows.size() < playerCount - 1) {
		Window* w = newWindowInternal();
		if (!w) {
			break;
		}
		w->setManagedMultiplayer(true);
		applyPerPlayerInputProfile(w, m_secondaryWindows.size() + 1);
		m_secondaryWindows.append(w);
	}

	// Reposition all secondaries
	for (int i = 0; i < m_secondaryWindows.size(); ++i) {
		Window* w = m_secondaryWindows[i].data();
		if (!w) {
			continue;
		}
		w->setGeometry(layout[i + 1]);
		w->show();
		w->raise();
	}

	// Refresh black filler for 3-player layout
	if (m_blackFiller) {
		m_blackFiller->close();
		m_blackFiller = nullptr;
	}
	if (playerCount == 3 && layout.size() >= 4) {
		QWidget* filler = new QWidget(nullptr);
		filler->setWindowFlags(Qt::Tool | Qt::FramelessWindowHint);
		filler->setAttribute(Qt::WA_DeleteOnClose);
		filler->setAutoFillBackground(true);
		QPalette pal = filler->palette();
		pal.setColor(QPalette::Window, Qt::black);
		filler->setPalette(pal);
		filler->setWindowTitle(tr("(no player)"));
		filler->setGeometry(layout[3]);
		filler->show();
		m_blackFiller = filler;
	}

	m_multiplayerActive = true;
	m_multiplayerPlatform = platform;
	m_multiplayerCount = playerCount;
	if (primary->controller()) broadcastRomLoad(primary, primary->windowFilePath());
	emit multiplayerGameSelectionChanged();
	primary->raise();
	primary->activateWindow();
	return true;
}

void GBAApp::endMultiplayerSession() {
	if (!m_multiplayerActive) {
		return;
	}
	++m_multiplayerGeneration;
	for (QPointer<Window>& wp : m_secondaryWindows) {
		Window* w = wp.data();
		if (w) {
			w->close();
		}
	}
	m_secondaryWindows.clear();

	if (m_blackFiller) {
		m_blackFiller->close();
		m_blackFiller = nullptr;
	}

	if (!m_windows.isEmpty()) {
		Window* primary = m_windows.first();
		primary->setManagedMultiplayer(false);
		if (!m_savedFirstGeometry.isNull()) {
			primary->setGeometry(m_savedFirstGeometry);
		}
	}

	m_multiplayerActive = false;
	m_multiplayerPlatform = mPLATFORM_NONE;
	m_multiplayerCount = 1;
	m_savedFirstGeometry = QRect();
}

void GBAApp::broadcastRomLoad(const Window* source, const QString& path) {
	if (!m_multiplayerActive || path.isEmpty()) {
		return;
	}
	if (separateMultiplayerGames()) {
		return;
	}
	if (m_windows.isEmpty() || m_windows.first() != source) {
		return;
	}
	const quint64 generation = m_multiplayerGeneration;
	int delayMs = 0;
	for (QPointer<Window>& wp : m_secondaryWindows) {
		Window* w = wp.data();
		if (!w) {
			continue;
		}
		if (w->controller() && w->windowFilePath() == path) {
			continue;
		}
		QPointer<Window> target = w;
		delayMs += 150;
		QTimer::singleShot(delayMs, this, [this, target, path, generation]() {
			if (!m_multiplayerActive || generation != m_multiplayerGeneration || !target || separateMultiplayerGames()) {
				return;
			}
			if (target->controller() && target->windowFilePath() == path) {
				return;
			}
			CoreController* core = m_manager.loadGame(path);
			if (core) {
				target->setController(core);
			}
		});
	}
	QTimer::singleShot(delayMs + 50, this, [this, generation]() {
		if (!m_multiplayerActive || generation != m_multiplayerGeneration) {
			return;
		}
		focusPrimaryMultiplayerWindows();
	});
}

bool GBAApp::separateMultiplayerGames() const {
	if (m_separateMultiplayerGames >= 0) return m_separateMultiplayerGames;
	if (m_windows.isEmpty() || !m_windows.first()->controller()) return false;
	auto controller = m_windows.first()->controller();
	// Official GBA Pokemon cartridges, independent of file name or language.
	// Menu refreshes also run during pause/link reconfiguration. Cartridge
	// metadata is already cached when loading; querying it must not interrupt
	// a core that can be waiting on that same frontend operation.
	QByteArray series = controller->internalCode().left(3).toLatin1();
	return series == "BPR" || series == "BPG" || series == "BPE" || series == "AXV" || series == "AXP";
}

void GBAApp::setSeparateMultiplayerGames(bool enabled) {
	m_separateMultiplayerGames = enabled;
	emit multiplayerGameSelectionChanged();
}

void GBAApp::focusPrimaryMultiplayerWindows() {
	if (!m_multiplayerActive || m_windows.isEmpty()) {
		return;
	}

	Window* primary = m_windows.first();
	if (primary) {
		primary->raise();
	}

	if (!m_secondaryWindows.isEmpty()) {
		Window* second = m_secondaryWindows.first().data();
		if (second) {
			second->raise();
		}
	}

	if (primary) {
		primary->activateWindow();
	}
}

#ifdef USE_SQLITE3
GameDBParser::GameDBParser(NoIntroDB* db, QObject* parent)
	: QObject(parent)
	, m_db(db)
{
	// Nothing to do
}

void GameDBParser::parseNoIntroDB() {
	VFile* vf = VFileDevice::open(GBAApp::dataDir() + "/nointro.dat", O_RDONLY);
	if (vf) {
		NoIntroDBLoadClrMamePro(m_db, vf);
		vf->close(vf);
	}
}

#endif
