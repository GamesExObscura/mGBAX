/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <QObject>
#include <QByteArray>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QPointer>
#include <QTimer>
#include <QSslSocket>
#include <atomic>
#include <mgba/internal/gba/sio/rfu.h>
#include <mgba/internal/gba/sio/net-cable.h>

struct mCoreThread;
class QWidget;
class QTcpServer;
namespace QGBA {
class MultiplayerController;
class LegacyOnlineWireless : public QObject {
Q_OBJECT
public:
	LegacyOnlineWireless(GBARFURoom*, MultiplayerController*);
	~LegacyOnlineWireless();
	void showDialog(QWidget*);
	void connectRoom(const QString& address, quint16 port, const QString& passphrase);
	void hostRoom(const QString& address, quint16 port, const QString& passphrase, bool cable = false);
	void leave();
	bool connected() const { return m_connected; }
	bool busy() const { return m_connected || !m_socket.isNull() || !m_host.isNull(); }
	bool cable() const { return m_cable; }
	QString status() const { return m_status; }
signals:
	void statusChanged();
private:
	void send(const QJsonObject&);
	void receive(const QJsonObject&);
	void fail(const QString&);
	void wake();
	void logState(const QString&);
	static void command(void*, unsigned, unsigned, unsigned, const uint32_t*);
	static void cableCommand(void*, unsigned, unsigned, uint32_t, uint32_t, uint32_t, uint32_t);
	static void wait(void*, bool);
	GBARFURoom* m_room;
	MultiplayerController* m_owner;
	GBARFUNetwork m_network{};
	GBANetCable m_cableNetwork{};
	QPointer<QSslSocket> m_socket;
	QPointer<QTcpServer> m_host;
	QTimer m_heartbeat;
	QByteArray m_buffer, m_passphrase;
	QString m_status = tr("Offline");
	bool m_connected = false;
	bool m_cable = false;
	bool m_authSent = false;
	unsigned m_resetsPending = 0;
	quint64 m_sent = 0, m_received = 0;
	unsigned m_logTicks = 0;
	QString m_lastOutgoing, m_lastIncoming;
	QElapsedTimer m_diagnosticClock;
	unsigned m_roomPlayers = 0, m_pendingToken = 0, m_pendingCommand = 0;
	qint64 m_pendingAt = -1, m_rttTotal = 0, m_rttMax = 0;
	quint64 m_rttCount = 0, m_replyMismatches = 0, m_commandCounts[128] = {};
	std::atomic<mCoreThread*> m_waiting{nullptr};
	std::atomic<unsigned> m_epoch{0};
};
}
