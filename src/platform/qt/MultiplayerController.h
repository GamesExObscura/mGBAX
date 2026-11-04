/* Copyright (c) 2013-2015 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#pragma once

#include <QHash>
#include <QList>
#include <QMutex>
#include <QObject>

#include <mgba/core/core.h>
#include <mgba/core/lockstep.h>
#ifdef M_CORE_GBA
#include <mgba/internal/gba/sio/lockstep.h>
#include <mgba/internal/gba/sio/rfu.h>
#include <mgba/internal/gba/sio/net-cable.h>
#endif
#ifdef M_CORE_GB
#include <mgba/internal/gb/sio/lockstep.h>
#endif

#include <memory>

struct GBSIOLockstepNode;
struct GBASIOLockstepNode;

namespace QGBA {

class CoreController;
class OnlineWireless;

class MultiplayerController : public QObject {
Q_OBJECT

public:
	MultiplayerController();
	~MultiplayerController();

	bool attachGame(CoreController*);
	void detachGame(CoreController*);

	int attached();
	OnlineWireless* online() const { return m_online; }
	bool onlineSession() const;
	CoreController* onlineController() const;
	void reserveOnlinePlayer(CoreController*, int playerId, int saveId);
	void releaseOnlinePlayer(CoreController*);
	bool onlineCable() const { return m_cableNetwork != nullptr; }
	bool wireless() const { return m_wireless; }
	bool canChangeLinkMode() const { return !m_reconfiguring && (m_platform == mPLATFORM_NONE || m_platform == mPLATFORM_GBA); }
	bool canUseOnlineRoom() const { return !m_reconfiguring && m_pids.size() <= 1 && (m_platform == mPLATFORM_NONE || m_platform == mPLATFORM_GBA || m_platform == mPLATFORM_GB); }
	bool reconfiguring() const { return m_reconfiguring; }
	bool setWireless(bool enabled);
	bool setNetwork(GBARFUNetwork* network);
	bool setCableNetwork(GBANetCable* network);
	bool setPokemonRadio(GBASIODriver* driver);
	bool setGbOnlineDriver(GBSIODriver* driver);
	int playerId(CoreController*) const;
	int saveId(CoreController*) const;

signals:
	void linkModeChanged();
	void gameAttached();
	void gameDetached();

private:
	union Node {
		GBSIOLockstepNode* gb;
		GBASIOLockstepDriver* gba;
		GBASIORFU* rfu;
		GBASIONetCable* cable;
	};
	struct Player {
		Player(CoreController* controller);

		int id() const;
		bool operator<(const Player&) const;

		CoreController* controller;
		Node node = {nullptr};
		int awake = 1;
		int32_t cyclesPosted = 0;
		unsigned waitMask = 0;
		int saveId = 1;
		int preferredId = 0;
		bool attached = false;
	};
	struct LockstepUser : mLockstepThreadUser {
		MultiplayerController* controller;
		int pid;
	};

	Player* player(int id);
	const Player* player(int id) const;
	void fixOrder();
	bool reconfigure(bool wireless, GBARFUNetwork* network, GBANetCable* cable = nullptr, GBASIODriver* pokemon = nullptr);

	union {
		mLockstep m_lockstep;
#ifdef M_CORE_GB
		GBSIOLockstep m_gbLockstep;
#endif
	};

#ifdef M_CORE_GBA
	GBASIOLockstepCoordinator m_gbaCoordinator;
	GBARFURoom m_rfuRoom;
	GBANetCable* m_cableNetwork = nullptr;
	GBASIODriver* m_pokemonRadio = nullptr;
	OnlineWireless* m_online = nullptr;
#endif
	GBSIODriver* m_gbOnlineDriver = nullptr;
	bool m_wireless = false;
	bool m_reconfiguring = false;
	CoreController* m_onlinePlayer = nullptr;
	int m_onlinePlayerId = 0, m_onlineSaveId = 1;

	mPlatform m_platform = mPLATFORM_NONE;
	int m_nextPid = 0;
	int m_claimedIds = 0;
	QHash<int, Player> m_pids;
	QList<int> m_players;
	QMutex m_lock;
	QHash<QPair<QString, QString>, int> m_claimedSaves;
};

}
