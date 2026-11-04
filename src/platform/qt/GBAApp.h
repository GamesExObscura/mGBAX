/* Copyright (c) 2013-2014 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#pragma once

#include <QApplication>
#include <QFileDialog>
#include <QFont>
#include <QList>
#include <QMap>
#include <QMultiMap>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QRect>
#include <QRunnable>
#include <QString>
#include <QThreadPool>
#include <QWidget>

#include <functional>

#include "ApplicationUpdater.h"
#include "CoreManager.h"
#include "MultiplayerController.h"

struct NoIntroDB;

namespace QGBA {

class ConfigController;
class CoreController;
class Window;

#ifdef USE_SQLITE3
class GameDBParser : public QObject {
Q_OBJECT

public:
	GameDBParser(NoIntroDB* db, QObject* parent = nullptr);

public slots:
	void parseNoIntroDB();

private:
	NoIntroDB* m_db;
};
#endif

class GBAApp : public QApplication {
Q_OBJECT

public:
	GBAApp(int& argc, char* argv[], ConfigController*);
	static GBAApp* app();

	static QString dataDir();

	QFont monospaceFont() { return m_monospace; }

	QList<Window*> windows() { return m_windows; }

	QString getOpenFileName(QWidget* owner, const QString& title, const QString& filter = {}, const QString& path = {});
	QStringList getOpenFileNames(QWidget* owner, const QString& title, const QString& filter = {}, const QString& path = {});
	QString getSaveFileName(QWidget* owner, const QString& title, const QString& filter = {}, const QString& path = {});
	QString getOpenDirectoryName(QWidget* owner, const QString& title, const QString& path = {});

	const NoIntroDB* gameDB() const { return m_db; }
	bool reloadGameDB();

	QNetworkAccessManager* netman();
	QNetworkReply* httpGet(const QUrl&);

	qint64 submitWorkerJob(std::function<void ()>&& job, std::function<void ()>&& callback = {});
	qint64 submitWorkerJob(std::function<void ()>&& job, QObject* context, std::function<void ()>&& callback);
	bool removeWorkerJob(qint64 jobId);
	bool waitOnJob(qint64 jobId, QObject* context, std::function<void ()>&& callback);

	ApplicationUpdater* updater() { return &m_updater; }
	QString invokeOnExit() { return m_invokeOnExit; }

	void initMultiplayer();

	bool startMultiplayerSession(int playerCount, mPlatform platform);
	void endMultiplayerSession();
	bool isMultiplayerSession() const { return m_multiplayerActive; }
	int multiplayerPlayerCount() const { return m_multiplayerActive ? m_multiplayerCount : 1; }
	mPlatform multiplayerPlatform() const { return m_multiplayerPlatform; }
	MultiplayerController* multiplayerController() { return &m_multiplayer; }
	void broadcastRomLoad(const Window* source, const QString& path);
	bool separateMultiplayerGames() const;
	void setSeparateMultiplayerGames(bool enabled);
	void focusPrimaryMultiplayerWindows();

public slots:
	void restartForUpdate();
	Window* newWindow();

	void suspendScreensaver();
	void resumeScreensaver();
	void setScreensaverSuspendable(bool);

signals:
	void multiplayerGameSelectionChanged();
	void jobFinished(qint64 jobId);

protected:
	bool event(QEvent*);

private slots:
	void finishJob(qint64 jobId);
	void cleanup();

private:
	class WorkerJob : public QRunnable {
	public:
		WorkerJob(qint64 id, std::function<void ()>&& job, GBAApp* owner);

	public:
		void run() override;

	private:
		qint64 m_id;
		std::function<void ()> m_job;
		GBAApp* m_owner;
	};

	Window* newWindowInternal();

	void cleanupAfterUpdate();

	void pauseAll(QList<Window*>* paused);
	void continueAll(const QList<Window*>& paused);

	QVector<QRect> computeMultiplayerLayout(const QRect& available, int playerCount) const;
	void applyPerPlayerInputProfile(Window* window, int playerIndex);

	ConfigController* m_configController;
	QList<Window*> m_windows;
	MultiplayerController m_multiplayer;
	CoreManager m_manager;
	ApplicationUpdater m_updater;
	QString m_invokeOnExit;

	bool m_multiplayerActive = false;
	int m_separateMultiplayerGames = -1; // Automatic until the user chooses a mode.
	mPlatform m_multiplayerPlatform = mPLATFORM_NONE;
	int m_multiplayerCount = 1;
	quint64 m_multiplayerGeneration = 0;
	QRect m_savedFirstGeometry;
	QPointer<QWidget> m_blackFiller;
	QList<QPointer<Window>> m_secondaryWindows;

	QMap<qint64, WorkerJob*> m_workerJobs;
	QMultiMap<qint64, QMetaObject::Connection> m_workerJobCallbacks;
	QThreadPool m_workerThreads;
	qint64 m_nextJob = 1;

	QFont m_monospace;

	NoIntroDB* m_db = nullptr;

	QNetworkAccessManager m_netman;
};

}
