/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <QObject>
#include <QByteArray>
#include <QJsonObject>
#include <QPointer>
#include <QTimer>
#include <QElapsedTimer>
#include <QSslSocket>
struct GBARFURoom;
class QWidget;
class QTcpServer;
namespace QGBA {
class MultiplayerController;
class OnlineReplica;
class LegacyOnlineWireless;
class PokemonRadio;
class OnlineGbCable;
class OnlineGbReplica;
class OnlineWireless : public QObject {
Q_OBJECT
public:
    OnlineWireless(GBARFURoom*, MultiplayerController*);
    ~OnlineWireless();
    void showDialog(QWidget*);
    void connectRoom(const QString& address, quint16 port, const QString& passphrase);
    void hostRoom(const QString& address, quint16 port, const QString& passphrase, bool cable = false, unsigned players = 2, bool pokemon = false, const QString& gbMode = {});
    void leave();
	void disconnectNow();
    bool connected() const;
    bool cable() const;
    bool setReplicated(bool enabled);
    bool replicated() const { return !m_standard; }
    QString status() const { return m_status; }
    OnlineReplica* replica() const { return m_replica; }
    void setPartnerRom(const QString&);
	QJsonObject pokemonDiagnostics() const;
	QJsonObject gbDiagnostics() const;
signals:
    void statusChanged();
private:
    void send(const QJsonObject&);
    void receive(const QJsonObject&);
    void fail(const QString&);
    void logState(const QString&);
    MultiplayerController* m_owner;
    OnlineReplica* m_replica;
    LegacyOnlineWireless* m_legacy;
	PokemonRadio* m_pokemon = nullptr;
	OnlineGbCable* m_gb = nullptr;
	OnlineGbReplica* m_gbReplica = nullptr;
	QString m_gbMode;
	QTimer m_pokemonCheck;
	bool m_pokemonMode = false;
    bool m_standard = false;
    QPointer<QSslSocket> m_socket;
    QPointer<QTcpServer> m_host;
    QTimer m_heartbeat;
    QElapsedTimer m_pingClock;
    qint64 m_lastPingMs=0;
    QByteArray m_buffer, m_passphrase;
    QString m_status = tr("Offline");
    bool m_connected = false, m_cable = false, m_authSent = false;
    bool m_priorWireless = false, m_changedMode = false;
	bool m_leaving = false;
    quint64 m_sent = 0, m_received = 0;
    unsigned m_logTicks = 0, m_index = 0, m_players = 2;
};
}
