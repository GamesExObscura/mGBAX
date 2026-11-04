/* SPDX-License-Identifier: MPL-2.0
 * Encrypted, authenticated whole-command RFU room. Hosting is explicit and runs
 * inside this application. There is no public listing or external service.
 */
#include "OnlineWireless.h"
#include "OnlineReplica.h"
#include "PokemonRadio.h"
#include "OnlineGbCable.h"
#include "OnlineGbReplica.h"
#include <mgba/internal/gb/gb.h>
#include <mgba/internal/gb/io.h>
#include "CoreController.h"
#include "LegacyOnlineWireless.h"
#include "MultiplayerController.h"
#include <QCoreApplication>
#include <QClipboard>
#include <QGuiApplication>
#include <QCryptographicHash>
#include <QMessageAuthenticationCode>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QPasswordDigestor>
#include <QPushButton>
#include <QSpinBox>
#include <QStringList>
#include <QTabWidget>
#include <QComboBox>
#include <QVBoxLayout>
#include <QRandomGenerator>
#include <QSslCertificate>
#include <QSslKey>
#include <QTcpServer>
#include <QNetworkInterface>
#include <QUrl>
#include <QtEndian>
#include <mgba/core/thread.h>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#ifdef Q_OS_WIN
#include <winsock2.h>
#include <windows.h>
#include <ncrypt.h>
#include <wincrypt.h>
#endif

namespace QGBA {
namespace {
constexpr quint32 MaxPacket = 8192;
constexpr int Protocol = 5;
constexpr int PasswordIterations = 200000;
QByteArray randomBytes() {
	QByteArray bytes;
	for (int i = 0; i < 4; ++i) {
		quint64 value = QRandomGenerator::system()->generate64();
		bytes.append(reinterpret_cast<const char*>(&value), sizeof(value));
	}
	return bytes;
}
QByteArray proof(const QByteArray& key, const char* role, const QByteArray& nonce, const QByteArray& certificate) {
	QByteArray message("mGBA-RFU/5/");
	message += role; message += '\0'; message += nonce; message += certificate;
	return QMessageAuthenticationCode::hash(message, key, QCryptographicHash::Sha256);
}
bool hex32(QJsonValue value, QByteArray& output) {
	if (!value.isString()) return false;
	auto encoded = value.toString().toLatin1();
	if (encoded.size() != 64) return false;
	for (char c : encoded) if (!QByteArray("0123456789abcdef").contains(c)) return false;
	output = QByteArray::fromHex(encoded); return output.size() == 32;
}
QByteArray encode(const QJsonObject& object) {
	auto json = QJsonDocument(object).toJson(QJsonDocument::Compact);
	QByteArray packet(4, '\0');
	qToBigEndian(quint32(json.size()), packet.data());
	return packet + json;
}
bool writePacket(QSslSocket* socket, const QJsonObject& object) {
	if (!socket || !socket->isEncrypted() || socket->bytesToWrite() > 262144) return false;
	socket->write(encode(object));
	socket->flush();
	return true;
}
bool extract(QByteArray& buffer, QJsonObject& object) {
	if (buffer.size() < 4) return false;
	quint32 length = qFromBigEndian<quint32>(buffer.constData());
	if (!length || length > MaxPacket || buffer.size() > 65536) { buffer.clear(); object["type"] = "invalid"; return true; }
	if (buffer.size() < int(length + 4)) return false;
	QJsonParseError error;
	auto doc = QJsonDocument::fromJson(buffer.mid(4, length), &error);
	buffer.remove(0, length + 4);
	if (error.error || !doc.isObject()) object["type"] = "invalid";
	else object = doc.object();
	return true;
}
bool word(QJsonValue value, uint32_t& output) {
	double d = value.toDouble(-1);
	if (!value.isDouble() || !std::isfinite(d) || d < 0 || d > 4294967295.0 || std::floor(d) != d) return false;
	output = uint32_t(d); return true;
}
bool equalSecret(const QByteArray& a, const QByteArray& b) {
	unsigned difference = unsigned(a.size() ^ b.size());
	for (int i = 0; i < a.size() && i < b.size(); ++i) difference |= unsigned(uint8_t(a[i]) ^ uint8_t(b[i]));
	return !difference;
}
bool makeIdentity(QSslCertificate& certificate, QSslKey& privateKey) {
#ifdef Q_OS_WIN
	NCRYPT_PROV_HANDLE provider = 0;
	NCRYPT_KEY_HANDLE key = 0;
	PCCERT_CONTEXT context = nullptr;
	bool ok = false;
	if (NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0) != ERROR_SUCCESS) return false;
	if (NCryptCreatePersistedKey(provider, &key, NCRYPT_RSA_ALGORITHM, nullptr, 0, 0) == ERROR_SUCCESS) {
		DWORD bits = 2048, policy = NCRYPT_ALLOW_EXPORT_FLAG | NCRYPT_ALLOW_PLAINTEXT_EXPORT_FLAG;
		NCryptSetProperty(key, NCRYPT_LENGTH_PROPERTY, reinterpret_cast<PBYTE>(&bits), sizeof(bits), 0);
		NCryptSetProperty(key, NCRYPT_EXPORT_POLICY_PROPERTY, reinterpret_cast<PBYTE>(&policy), sizeof(policy), 0);
		if (NCryptFinalizeKey(key, 0) == ERROR_SUCCESS) {
			DWORD size = 0;
			const wchar_t* name = L"CN=mGBA Private Wireless Room";
			CertStrToNameW(X509_ASN_ENCODING, name, CERT_X500_NAME_STR, nullptr, nullptr, &size, nullptr);
			QByteArray subject(int(size), '\0');
			if (CertStrToNameW(X509_ASN_ENCODING, name, CERT_X500_NAME_STR, nullptr, reinterpret_cast<BYTE*>(subject.data()), &size, nullptr)) {
				CERT_NAME_BLOB blob{size, reinterpret_cast<BYTE*>(subject.data())};
				CRYPT_ALGORITHM_IDENTIFIER algorithm{const_cast<char*>(szOID_RSA_SHA256RSA), {0, nullptr}};
				FILETIME now; GetSystemTimeAsFileTime(&now);
				ULARGE_INTEGER ticks; ticks.LowPart = now.dwLowDateTime; ticks.HighPart = now.dwHighDateTime;
				ticks.QuadPart -= 5ULL * 60 * 10000000;
				FILETIME earlier{ticks.LowPart, ticks.HighPart}; SYSTEMTIME start;
				FileTimeToSystemTime(&earlier, &start);
				context = CertCreateSelfSignCertificate(key, &blob, CERT_CREATE_SELFSIGN_NO_KEY_INFO, nullptr, &algorithm, &start, nullptr, nullptr);
				if (context && NCryptExportKey(key, 0, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, nullptr, nullptr, 0, &size, 0) == ERROR_SUCCESS) {
					QByteArray der(int(size), '\0');
					if (NCryptExportKey(key, 0, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, nullptr, reinterpret_cast<PBYTE>(der.data()), size, &size, 0) == ERROR_SUCCESS) {
						certificate = QSslCertificate(QByteArray(reinterpret_cast<const char*>(context->pbCertEncoded), int(context->cbCertEncoded)), QSsl::Der);
						privateKey = QSslKey(der, QSsl::Rsa, QSsl::Der);
						ok = !certificate.isNull() && !privateKey.isNull();
					}
					der.fill('\0');
				}
			}
		}
	}
	if (context) CertFreeCertificateContext(context);
	if (key) NCryptFreeObject(key);
	NCryptFreeObject(provider);
	return ok;
#else
	Q_UNUSED(certificate); Q_UNUSED(privateKey);
	return false;
#endif
}

void logRoom(const QString& event) {
    QFile file(QCoreApplication::applicationDirPath() + "/online-room-log.txt");
    auto mode = QIODevice::WriteOnly | (file.size() > 65536 ? QIODevice::Truncate : QIODevice::Append);
    if (!file.open(mode)) return;
    QString safe = event.left(1200); safe.replace('\r', ' '); safe.replace('\n', ' ');
    file.write((QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs) + " " + safe + "\n").toUtf8());
}
void tuneSerialSocket(QSslSocket* socket) {
    socket->setSocketOption(QAbstractSocket::LowDelayOption,1);
#ifdef Q_OS_WIN
    int before=0,length=sizeof(before),value=1;
    auto descriptor=SOCKET(socket->socketDescriptor());
    int read=getsockopt(descriptor,IPPROTO_TCP,TCP_NODELAY,reinterpret_cast<char*>(&before),&length);
    int set=setsockopt(descriptor,IPPROTO_TCP,TCP_NODELAY,reinterpret_cast<const char*>(&value),sizeof(value));
    logRoom(QString("serial transport native-nodelay=%1 read-ok=%2 set-ok=%3").arg(before).arg(read==0).arg(set==0));
#endif
}
struct Peer {
    QSslSocket* socket = nullptr;
    QByteArray input, expectedProof;
    qint64 opened = 0, lastSeen = 0, rateStart = 0;
    unsigned rateCount = 0;
    int index = -1;
};
class RelayServer : public QTcpServer {
public:
    QSslCertificate certificate;
    QSslKey key;
    QByteArray salt, verifier;
    QString session = QString::fromLatin1(randomBytes().toHex());
    std::map<QSslSocket*, std::unique_ptr<Peer>> peers;
    std::map<QString, QPair<qint64, unsigned>> attempts;
    Peer* seats[5] = {};
    unsigned participants = 2;
    unsigned membershipEpoch = 0;
    QTimer watchdog;
    QElapsedTimer clock;
    bool cable = false, pokemon = false;
    QString gbMode;
    GbCableMedium gbMedium;
    RelayServer() {
        connect(&gbMedium,&GbCableMedium::packet,this,[this](unsigned target,QJsonObject payload){payload["session"]=session;auto* peer=seats[target];if(peer&&!writePacket(peer->socket,{{"type","gb"},{"from",int(1-target)},{"payload",payload}}))reject(*peer,"GB cable output cannot keep up");});
        clock.start(); watchdog.setInterval(1000);
        connect(&watchdog, &QTimer::timeout, this, [this]() {
            for (auto& pair : peers) {
                auto& p = *pair.second;
                if ((p.index < 0 && clock.elapsed() - p.opened > 10000) || clock.elapsed() - p.lastSeen > 20000) {
                    p.socket->abort(); break;
                }
            }
        });
        watchdog.start();
    }
    ~RelayServer() override { for (auto& pair : peers) pair.first->disconnect(this); }
    void configure(const QByteArray& password, bool isCable, unsigned players, bool isPokemon, const QString& gb) {
        gbMode = gb;
        cable = isCable; pokemon = isPokemon; participants = players; salt = randomBytes();
        verifier = QPasswordDigestor::deriveKeyPbkdf2(QCryptographicHash::Sha256, password, salt, PasswordIterations, 32);
    }
    void membership() {
        ++membershipEpoch;
        int count = 0, mask = 0; for (unsigned i=0;i<5;++i) if (seats[i]) { ++count; mask |= 1U << i; }
        if(!gbMode.isEmpty())gbMedium.membership(unsigned(mask));
        for (auto* p : seats) if (p) writePacket(p->socket, {{"type", "people"}, {"count", count}, {"epoch", double(membershipEpoch)}, {"mask", mask}});
    }
    bool reject(Peer& p, const QString& text) {
        logRoom(QString("server rejected slot=%1 reason=%2").arg(p.index).arg(text));
        writePacket(p.socket, {{"type", "error"}, {"message", text}}); return false;
    }
    bool handle(Peer& p, const QJsonObject& object) {
        auto now = clock.elapsed(); p.lastSeen = now;
        if (now - p.rateStart >= 1000) { p.rateStart = now; p.rateCount = 0; }
        if (++p.rateCount > (gbMode.isEmpty() ? 600U : 8192U)) return reject(p, "Packet rate exceeded");
        auto type = object["type"].toString();
        if (p.index < 0) {
            QByteArray response;
            if (type != "auth" || object["protocol"].toInt() != Protocol || !hex32(object["proof"], response)
                || p.expectedProof.isEmpty() || !equalSecret(response, p.expectedProof)) return reject(p, "Incorrect passphrase or authentication response");
            p.expectedProof.fill('\0'); p.expectedProof.clear();
            int index = -1; for (unsigned i = 0; i < participants; ++i) if (!seats[i]) { index = int(i); break; }
            if (index < 0) return reject(p, QString("Room is full (%1 players)").arg(participants));
            attempts[p.socket->peerAddress().toString()].second = 0;
            p.index = index; seats[index] = &p;
            writePacket(p.socket, {{"type", "joined"}, {"index", index}, {"protocol", Protocol}, {"session", session}, {"players", int(participants)}});
            membership(); return true;
        }
        if (type == "ping") return writePacket(p.socket, {{"type", "pong"}});
        if (!gbMode.isEmpty()) {
            auto payload = object["payload"].toObject();
            if(type=="gb-input"){
                uint32_t epoch;
                if(!object["payload"].isObject()||payload["session"].toString()!=session||!word(payload["membershipEpoch"],epoch))return reject(p,"Invalid GB input session");
                if(epoch!=membershipEpoch)return true;
                for(auto* other:seats)if(other&&other!=&p)if(!writePacket(other->socket,{{"type","gb-input"},{"from",p.index},{"payload",payload}}))return reject(p,"GB input output cannot keep up");
                return true;
            }
            if (type != "gb" || !OnlineGbCable::validPacket(payload) || payload["session"].toString() != session) return reject(p,"Invalid GB cable packet");
            return gbMedium.receive(unsigned(p.index),payload) || reject(p,"Invalid GB cable clock sequence");
        }
        if (pokemon) {
            auto payload = object["payload"].toObject();
            if (type != "pokemon" || !PokemonRadio::validPacket(payload) || payload["session"].toString() != session) return reject(p,"Invalid Pokemon radio packet");
            if ((payload["id"].toInt() & 7) != p.index + 1) return reject(p,"Invalid Pokemon radio identity");
            int target = payload["to"].toInt(-2);
            if (target == p.index) return reject(p,"Invalid Pokemon radio recipient");
            if (target >= 0) {
                auto* recipient = seats[target];
                return !recipient || writePacket(recipient->socket, {{"type","pokemon"},{"from",p.index},{"payload",payload}});
            }
            for (auto* other : seats) if (other && other != &p)
                if (!writePacket(other->socket, {{"type","pokemon"},{"from",p.index},{"payload",payload}})) return reject(p,"Pokemon radio output cannot keep up");
            return true;
        }
        if (type != "replica" || !object["payload"].isObject() || object["payload"].toObject()["session"].toString() != session)
            return reject(p, "Invalid replicated session message");
        uint32_t epoch;
        if (!word(object["payload"].toObject()["membershipEpoch"], epoch)) return reject(p, "Invalid session membership epoch");
        // Startup packets from the previous lobby membership can still be in
        // flight when a guest leaves. Discard them before a replacement joins.
        if (epoch != membershipEpoch) return true;
        bool delivered = false;
        for (auto* other : seats) if (other && other != &p) {
            if (!writePacket(other->socket, {{"type", "replica"}, {"from", p.index}, {"payload", object["payload"]}})) return reject(p, "Room output cannot keep up");
            delivered = true;
        }
        return delivered || reject(p, "No other player is connected");
    }
    void incomingConnection(qintptr descriptor) override {
        auto* socket = new QSslSocket(this);
        if (!socket->setSocketDescriptor(descriptor)) { socket->deleteLater(); return; }
        if (peers.size() >= 16) { socket->abort(); socket->deleteLater(); return; }
        socket->setReadBufferSize(65536); socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        socket->setLocalCertificate(certificate); socket->setPrivateKey(key);
        socket->setProtocol(QSsl::TlsV1_2OrLater); socket->setPeerVerifyMode(QSslSocket::VerifyNone);
        auto p = std::make_unique<Peer>(); p->socket = socket; p->opened = p->lastSeen = clock.elapsed();
        peers[socket] = std::move(p);
        connect(socket, &QSslSocket::encrypted, this, [this, socket]() {
            if(pokemon || !gbMode.isEmpty())tuneSerialSocket(socket);
            auto i = peers.find(socket); if (i == peers.end()) return;
            auto& attempt = attempts[socket->peerAddress().toString()];
            if (clock.elapsed() - attempt.first >= 60000) attempt = {clock.elapsed(), 0};
            if (attempt.second >= 8) { reject(*i->second, "Too many attempts; wait one minute"); socket->disconnectFromHost(); return; }
            ++attempt.second;
            auto nonce = randomBytes(); auto pin = certificate.digest(QCryptographicHash::Sha256);
            i->second->expectedProof = proof(verifier, "client", nonce, pin);
            writePacket(socket, {{"type", "challenge"}, {"protocol", Protocol}, {"iterations", PasswordIterations},
                {"device", !gbMode.isEmpty() ? gbMode : pokemon ? "pokemon" : cable ? "cable" : "wireless"}, {"salt", QString::fromLatin1(salt.toHex())},
                {"nonce", QString::fromLatin1(nonce.toHex())}, {"proof", QString::fromLatin1(proof(verifier, "host", nonce, pin).toHex())}});
        });
        connect(socket, &QSslSocket::readyRead, this, [this, socket]() {
            auto i = peers.find(socket); if (i == peers.end()) return;
            auto& p = *i->second; p.input += socket->readAll();
            QJsonObject object;
            while (extract(p.input, object)) {
                if (!handle(p, object)) { socket->disconnectFromHost(); break; }
                object = {};
            }
        });
        connect(socket, &QSslSocket::disconnected, this, [this, socket]() {
            auto i = peers.find(socket); if (i == peers.end()) return;
            bool seated = i->second->index >= 0;
            if (seated) seats[i->second->index] = nullptr;
            peers.erase(i); socket->deleteLater(); if (seated) membership();
        });
        socket->startServerEncryption();
    }
};
}
OnlineWireless::OnlineWireless(GBARFURoom* room, MultiplayerController* owner) : QObject(owner), m_owner(owner) {
    m_pokemonCheck.setInterval(100);
    connect(&m_pokemonCheck, &QTimer::timeout, this, [this]() {
        auto* c = m_owner->onlineController();
        if (!m_pokemonMode || !m_connected || !c || !c->hasStarted()) return;
        auto code = c->internalCode().left(3);
        if (c->platform() != mPLATFORM_GBA || (code != "BPR" && code != "BPG" && code != "BPE") ) {
            if (!property("allowPokemonDiagnostic").toBool()) fail(tr("Pokemon wireless rooms require FireRed, LeafGreen or Emerald. Use the existing connection modes for other games."));
        }
    });
    m_legacy = new LegacyOnlineWireless(room, owner);
    connect(owner, &MultiplayerController::gameDetached, this, [this]() {
        if ((m_pokemonMode || m_gb) && m_connected && !m_owner->reconfiguring()) fail(tr("Game closed or changed; Pokemon wireless room left"));
    });
    m_legacy->setParent(this);
    connect(m_legacy, &LegacyOnlineWireless::statusChanged, this, [this]() {
        if (m_standard) { m_status = m_legacy->status(); emit statusChanged(); }
    });
    m_replica = new OnlineReplica(owner, this);
    connect(m_replica, &OnlineReplica::packet, this, [this](const QJsonObject& p) { if (m_connected) send({{"type", "replica"}, {"payload", p}}); });
    connect(m_replica, &OnlineReplica::status, this, [this](const QString& text) { m_status = text; emit statusChanged(); });
    connect(m_replica, &OnlineReplica::failed, this, &OnlineWireless::fail);
    connect(m_replica, &OnlineReplica::finished, this, [this]() { fail(tr("Offline")); });
    m_gbReplica=new OnlineGbReplica(owner,this);
    connect(m_gbReplica,&OnlineGbReplica::packet,this,[this](const QJsonObject& p){if(m_connected&&!m_gbMode.isEmpty())send({{"type","gb-input"},{"payload",p}});});
    connect(m_gbReplica,&OnlineGbReplica::status,this,[this](const QString& text){if(!m_gbMode.isEmpty()){m_status=text;emit statusChanged();}});
    connect(m_gbReplica,&OnlineGbReplica::failed,this,&OnlineWireless::fail);
    connect(m_gbReplica,&OnlineGbReplica::finished,this,[this](){fail(tr("Offline"));});
    connect(m_gbReplica,&OnlineGbReplica::willPrepare,this,[this](){
        if(!m_gb)return;auto* c=m_owner->onlineController();if(!c)return;
        CoreController::Interrupter held(c);auto* gb=static_cast<GB*>(c->thread()->core->board);auto sc=gb->memory.io[GB_REG_SC];
        m_gb->stop();m_owner->setGbOnlineDriver(nullptr);delete m_gb;m_gb=nullptr;gb->memory.io[GB_REG_SC]=sc;
    });
    connect(m_gbReplica,&OnlineGbReplica::serialFallback,this,[this](){m_status=tr("GB/GBC Link Cable: different versions, serial data; each PC uses its own ROM/save");emit statusChanged();});
    connect(&m_heartbeat, &QTimer::timeout, this, [this]() {
        if(m_pokemonMode||m_gb)m_pingClock.start();
        send({{"type", "ping"}}); if (++m_logTicks % 5 == 0) logState("heartbeat");
    });
}
OnlineWireless::~OnlineWireless() { m_legacy->leave(); fail(tr("Offline")); }
bool OnlineWireless::connected() const { return m_standard ? m_legacy->connected() : m_connected; }
bool OnlineWireless::cable() const { return m_standard ? m_legacy->cable() : m_cable; }
bool OnlineWireless::setReplicated(bool enabled) {
    if (m_connected || m_socket || m_host || m_legacy->busy()) return false;
    m_standard = !enabled; m_status = tr("Offline"); emit statusChanged(); return true;
}
void OnlineWireless::setPartnerRom(const QString& path) { m_replica->setPartnerRom(path); }
QJsonObject OnlineWireless::gbDiagnostics() const {
    if(m_gbReplica&&!m_gbMode.isEmpty()){auto o=m_gbReplica->diagnostics();if(o["prepared"].toBool()){o["transport"]="inputs";o["emulatedConsoles"]=2;return o;}}
    auto o=m_gb ? m_gb->diagnostics() : QJsonObject();if(m_gb){o["pingMs"]=double(m_lastPingMs);o["transport"]="serial";}return o;
}
QJsonObject OnlineWireless::pokemonDiagnostics() const { auto o=m_pokemon ? m_pokemon->diagnostics() : QJsonObject();if(m_pokemon)o["pingMs"]=double(m_lastPingMs);return o; }
void OnlineWireless::logState(const QString& reason) {
    if (!m_gbMode.isEmpty()) {
        logRoom(QString("protocol=5 device=%1 event=%2 sent=%3 received=%4 serial=%5").arg(m_gbMode,reason).arg(m_sent).arg(m_received).arg(QString::fromUtf8(QJsonDocument(gbDiagnostics()).toJson(QJsonDocument::Compact)))); return;
    }
    logRoom(QString(m_pokemonMode ? "protocol=5 device=pokemon event=%2 sent=%3 received=%4 radio=%5 device-category=%1" : "protocol=5 device=%1 event=%2 sent=%3 received=%4 replica=%5")
        .arg(m_cable ? "cable" : "wireless", reason).arg(m_sent).arg(m_received)
        .arg(QString::fromUtf8(QJsonDocument(m_pokemonMode ? pokemonDiagnostics() : m_replica->diagnostics()).toJson(QJsonDocument::Compact))));
}
void OnlineWireless::send(const QJsonObject& object) {
    ++m_sent;
    if (!writePacket(m_socket, object) && m_connected) fail(tr("Network output cannot keep up; online room disconnected"));
}
void OnlineWireless::fail(const QString& text) {
    if (m_connected || m_socket || m_host) logState("ending: " + text);
    m_connected = false; m_leaving = false; m_heartbeat.stop(); m_status = text;
    m_passphrase.fill('\0'); m_passphrase.clear(); m_authSent = false;
    m_replica->stop(); m_pokemonCheck.stop();
    if(m_gbReplica)m_gbReplica->stop();
    if (m_gb) { m_gb->stop(); m_owner->setGbOnlineDriver(nullptr); delete m_gb; m_gb=nullptr; }
    m_gbMode.clear();
    if (m_pokemon) {
        m_pokemon->stop(); m_owner->setPokemonRadio(nullptr); delete m_pokemon; m_pokemon = nullptr;
    }
    m_pokemonMode = false;
    if (m_socket) { m_socket->disconnect(this); m_socket->abort(); m_socket->deleteLater(); m_socket = nullptr; }
    if (m_host) { m_host->close(); m_host->deleteLater(); m_host = nullptr; }
    if (m_changedMode) { m_changedMode = false; m_owner->setWireless(m_priorWireless); }
    emit statusChanged();
}
void OnlineWireless::disconnectNow() { if (m_standard) m_legacy->leave(); else fail(tr("Offline")); }
void OnlineWireless::leave() {
    if (m_standard) { m_legacy->leave(); return; }
    if(m_connected&&m_gbReplica&&m_gbReplica->running()){
        if(m_leaving)return;m_leaving=true;m_status=tr("Finishing the verified GB session...");m_gbReplica->requestLeave();emit statusChanged();return;
    }
    if (m_connected && m_replica->running()) {
        if (m_leaving) return;
        m_leaving = true; m_status = tr("Finishing the verified online session...");
        m_replica->requestLeave(); emit statusChanged(); return;
    }
    fail(tr("Offline"));
}
void OnlineWireless::hostRoom(const QString& address, quint16 port, const QString& password, bool cable, unsigned players, bool pokemon, const QString& gbMode) {
    auto* selected = m_owner->onlineController();
    if (!gbMode.isEmpty()) {
        if ((gbMode!="gb" && gbMode!="gbc") || players!=2 || !selected || selected->platform()!=mPLATFORM_GB) { m_status=tr("Load one GB/GBC ROM and save; cable rooms have two players"); emit statusChanged(); return; }
        if (m_standard && !setReplicated(true)) return;
    } else if (selected && selected->platform()!=mPLATFORM_GBA) { m_status=tr("Choose GB Link Cable or GBC Link Cable for this game"); emit statusChanged(); return; }
    if (pokemon) {
        auto* c = m_owner->onlineController(); auto code = c ? c->internalCode().left(3) : QString();
        if (!c || (code != "BPR" && code != "BPG" && code != "BPE")) { m_status = tr("Load your Pokemon ROM and save before hosting a Pokemon wireless room"); emit statusChanged(); return; }
    }
    if (pokemon && m_standard && !setReplicated(true)) return;
    if (m_standard) { m_legacy->hostRoom(address, port, password, cable); return; }
    if (!m_owner->canUseOnlineRoom()) { m_status = tr("Use one GBA game window to host a room"); emit statusChanged(); return; }
    disconnectNow();
    if (players < 2 || players > (cable ? 4U : 5U)) { m_status = tr("Select two to four cable players or two to five wireless players"); emit statusChanged(); return; }
    if (!port || password.toUtf8().size() < 12 || password.toUtf8().size() > 128) { m_status = tr("Enter a port and a passphrase of 12 to 128 bytes"); emit statusChanged(); return; }
    auto* host = new RelayServer; host->setParent(this); host->configure(password.toUtf8(), cable, players, pokemon, gbMode);
    QHostAddress bind = address.trimmed() == "127.0.0.1" ? QHostAddress::LocalHost : QHostAddress::AnyIPv4;
    if (!makeIdentity(host->certificate, host->key) || !host->listen(bind, port)) { host->deleteLater(); m_status = tr("Cannot create the host certificate or open the room port"); emit statusChanged(); return; }
    m_host = host; connectRoom("127.0.0.1", port, password);
}
void OnlineWireless::connectRoom(const QString& address, quint16 port, const QString& password) {
    if (m_standard) {
        auto* c=m_owner->onlineController(); if (c && c->platform()==mPLATFORM_GB) {m_status=tr("Select Current for GB/GBC online cable");emit statusChanged();return;}
        m_legacy->connectRoom(address, port, password); return;
    }
    if (!m_owner->canUseOnlineRoom()) { m_status = tr("Use one GBA game window to join a room"); emit statusChanged(); return; }
    if (m_socket || m_connected) disconnectNow();
    if (address.trimmed().isEmpty() || !port || password.toUtf8().size() < 12 || password.toUtf8().size() > 128) { m_status = tr("Enter the host IP, port and a passphrase of 12 to 128 bytes"); emit statusChanged(); return; }
    m_buffer.clear(); m_passphrase = password.toUtf8(); m_authSent = false; m_sent = m_received = m_logTicks = 0;
    logRoom("protocol=5 connecting; addresses, passphrases and game contents omitted");
    auto* socket = new QSslSocket(this); m_socket = socket;
    socket->setProtocol(QSsl::TlsV1_2OrLater); socket->setReadBufferSize(65536);
    connect(socket, &QSslSocket::connected, socket, [socket]() { socket->setSocketOption(QAbstractSocket::LowDelayOption, 1); });
    connect(socket, &QSslSocket::encrypted, socket, [socket]() { socket->setSocketOption(QAbstractSocket::LowDelayOption, 1); });
    connect(socket, &QSslSocket::sslErrors, this, [this, socket](const QList<QSslError>& errors) {
        auto certificate = socket->peerCertificate(); auto now = QDateTime::currentDateTimeUtc();
        if (certificate.isNull() || !certificate.isSelfSigned() || certificate.effectiveDate() > now || certificate.expiryDate() < now) { fail(tr("Host TLS certificate is invalid or expired")); return; }
        for (const auto& error : errors) switch (error.error()) {
        case QSslError::SelfSignedCertificate: case QSslError::HostNameMismatch: case QSslError::CertificateUntrusted:
        case QSslError::UnableToGetIssuerCertificate: case QSslError::UnableToGetLocalIssuerCertificate: case QSslError::UnableToVerifyFirstCertificate: break;
        default: fail(tr("Host TLS certificate is invalid: %1").arg(error.errorString())); return;
        }
        // The passphrase proof below authenticates this exact TLS certificate.
        socket->ignoreSslErrors(errors);
    });
    connect(socket, &QSslSocket::readyRead, this, [this, socket]() {
        m_buffer += socket->readAll(); QJsonObject object;
        while (m_socket == socket && extract(m_buffer, object)) { receive(object); object = {}; }
    });
    connect(socket, &QSslSocket::disconnected, this, [this]() { fail(m_replica->verifiedEnding() ? tr("Offline") : tr("Room disconnected")); });
    connect(socket, &QSslSocket::errorOccurred, this, [this, socket](QAbstractSocket::SocketError) { fail(m_replica->verifiedEnding() ? tr("Offline") : tr("Connection failed: %1").arg(socket->errorString())); });
    m_status = tr("Connecting to private host..."); emit statusChanged(); socket->connectToHostEncrypted(address.trimmed(), port);
    QTimer::singleShot(10000, socket, [this, socket]() { if (m_socket == socket && !m_connected) fail(tr("Room connection timed out")); });
}
void OnlineWireless::receive(const QJsonObject& object) {
    ++m_received; auto type = object["type"].toString();
    if (type == "error") { fail(tr("Host: %1").arg(object["message"].toString().left(200))); return; }
    if (type == "challenge") {
        QByteArray salt, nonce, hostProof; auto device = object["device"].toString();
        if (object["protocol"].toInt() != Protocol) { fail(tr("Room versions differ. Use the same redesigned build on both PCs.")); return; }
        if (m_connected || m_authSent || !m_socket || !m_socket->isEncrypted() || (device != "wireless" && device != "cable" && device != "pokemon" && device != "gb" && device != "gbc")
            || object["iterations"].toInt() != PasswordIterations || !hex32(object["salt"], salt) || !hex32(object["nonce"], nonce) || !hex32(object["proof"], hostProof)) { fail(tr("Invalid host authentication challenge")); return; }
        auto key = QPasswordDigestor::deriveKeyPbkdf2(QCryptographicHash::Sha256, m_passphrase, salt, PasswordIterations, 32);
        m_passphrase.fill('\0'); m_passphrase.clear();
        auto pin = m_socket->peerCertificate().digest(QCryptographicHash::Sha256);
        if (!equalSecret(proof(key, "host", nonce, pin), hostProof)) { key.fill('\0'); fail(tr("Incorrect passphrase or host authentication failed")); return; }
        m_gbMode = (device=="gb" || device=="gbc") ? device : QString(); m_cable = device == "cable" || !m_gbMode.isEmpty(); m_pokemonMode = device == "pokemon"; auto response = proof(key, "client", nonce, pin); key.fill('\0'); m_authSent = true;
        if(m_pokemonMode || !m_gbMode.isEmpty())tuneSerialSocket(m_socket);
        if (!writePacket(m_socket, {{"type", "auth"}, {"protocol", Protocol}, {"proof", QString::fromLatin1(response.toHex())}})) fail(tr("Cannot authenticate with the host"));
        return;
    }
    if (type == "joined") {
        uint32_t players = 0, index = 0;
        if (!word(object["players"], players) || !word(object["index"], index) || players < 2 || players > (m_cable ? 4U : 5U) || index >= players) { fail(tr("Invalid room assignment")); return; }
        if (m_connected || !m_authSent || object["protocol"].toInt() != Protocol || object["session"].toString().size() != 64 || !m_owner->canUseOnlineRoom()) { fail(tr("Invalid room assignment")); return; }
        if (m_pokemonMode) {
            auto* c = m_owner->onlineController(); auto code = c ? c->internalCode().left(3) : QString();
            if (!c || (code != "BPR" && code != "BPG" && code != "BPE")) { fail(tr("Load your Pokemon ROM and save before joining a Pokemon wireless room")); return; }
        }
        auto* current = m_owner->onlineController();
        if (!m_gbMode.isEmpty()) {
            if (!current || current->platform()!=mPLATFORM_GB || players!=2) {fail(tr("This room requires your own GB/GBC ROM and save"));return;}
            m_index=index;m_players=players;m_connected=true;
            m_gb=new OnlineGbCable(current,index,object["session"].toString(),this);
            m_gb->setProperty("diagnosticOutput",property("gbDiagnosticOutput"));
            connect(m_gb,&OnlineGbCable::packet,this,[this](const QJsonObject& p){if(m_connected&&m_gb)send({{"type","gb"},{"payload",p}});},Qt::QueuedConnection);
            connect(m_gb,&OnlineGbCable::failed,this,&OnlineWireless::fail);
            if(!m_owner->setGbOnlineDriver(m_gb->driver())){fail(tr("Cannot attach GB/GBC online cable"));return;}
            m_gbReplica->setProperty("diagnosticOutput",property("gbDiagnosticOutput"));
            m_gbReplica->join(index,true,object["session"].toString(),2);
            m_heartbeat.start(2000);m_status=tr("GB/GBC cable connected; waiting for the other player");logState("joined");emit statusChanged();return;
        }
        if (current && current->platform()!=mPLATFORM_GBA) {fail(tr("This room requires a GBA game"));return;}
        m_priorWireless = m_owner->wireless(); m_changedMode = true;
        if (!m_owner->setWireless(!m_cable)) { fail(tr("Cannot select the room's link mode")); return; }
        m_index = index; m_players = players; m_connected = true;
        if (m_pokemonMode) {
            m_pokemon = new PokemonRadio(m_index, object["session"].toString(), this, current);
            connect(m_pokemon, &PokemonRadio::packet, this, [this](const QJsonObject& packet) { if (m_connected && m_pokemonMode) send({{"type","pokemon"},{"payload",packet}}); }, Qt::QueuedConnection);
            connect(m_pokemon, &PokemonRadio::failed, this, &OnlineWireless::fail);
            if (!m_owner->setPokemonRadio(m_pokemon->driver())) { fail(tr("Cannot attach the Pokemon wireless adapter")); return; }
            m_pokemonCheck.start();
        } else m_replica->join(m_index, m_cable, object["session"].toString(), m_players);
        m_heartbeat.start(2000); m_status = tr("Connected; waiting for the other PC and its game");
        logState(QString("joined slot=%1").arg(index)); emit statusChanged(); return;
    }
    if (!m_connected) { fail(tr("Invalid room handshake")); return; }
    if (type == "people") {
        uint32_t count = 0, epoch = 0;
        if (!word(object["count"], count) || !word(object["epoch"], epoch) || !epoch || epoch > 0x7FFFFFFF || count < 1 || count > m_players) { fail(tr("Invalid room size")); return; }
        if (!m_gbMode.isEmpty()) {
            uint32_t mask;if(!word(object["mask"],mask)||mask>3||!(mask&(1U<<m_index))){fail(tr("Invalid GB cable membership"));return;}
            if(m_gb)m_gb->membership(mask);m_gbReplica->membership(count,epoch);m_status=tr("%1 Link Cable: %2 / 2 players — own ROM and save").arg(m_gbMode.toUpper()).arg(count);logState("membership");emit statusChanged();return;
        }
        if (m_pokemonMode) {
            uint32_t mask;
            if (!word(object["mask"], mask) || mask > 31 || !(mask & (1U << m_index))) { fail(tr("Invalid Pokemon room membership")); return; }
            m_pokemon->membership(mask);
            m_status = tr("Pokemon Wireless: %1 / %2 players — own ROM and save").arg(count).arg(m_players);
            logState("pokemon membership"); emit statusChanged(); return;
        }
        m_status = tr("%1: %2 / %3 PCs").arg(m_cable ? tr("Link Cable") : tr("Wireless Adapter")).arg(count).arg(m_players);
        m_replica->membership(unsigned(count), epoch); logState("membership"); emit statusChanged(); return;
    }
    if (type == "pong") {if((m_pokemonMode||m_gb)&&m_pingClock.isValid())m_lastPingMs=m_pingClock.elapsed();return;}
    if(type=="gb-input"&&!m_gbMode.isEmpty()){
        uint32_t sender;if(!word(object["from"],sender)||sender>=2||sender==m_index||!object["payload"].isObject()){fail(tr("Invalid GB input origin"));return;}
        m_gbReplica->receive(sender,object["payload"].toObject());return;
    }
    if(type=="gb"&&!m_gbMode.isEmpty()&&!m_gb)return;
    if (type=="gb" && m_gb) {
        uint32_t sender;if(!word(object["from"],sender)||sender>=2||sender==m_index||!object["payload"].isObject()){fail(tr("Invalid GB cable origin"));return;}
        m_gb->receive(object["payload"].toObject());return;
    }
    if (type == "pokemon" && m_pokemonMode) {
        uint32_t sender;
        if (!word(object["from"], sender) || sender >= 5 || sender == m_index || !object["payload"].isObject()) { fail(tr("Invalid Pokemon radio origin")); return; }
        m_pokemon->receive(sender, object["payload"].toObject()); return;
    }
    if (type == "replica") {
        uint32_t sender = 0;
        if (!word(object["from"], sender) || sender >= m_players || sender == m_index || !object["payload"].isObject()) { fail(tr("Invalid replicated packet origin")); return; }
        m_replica->receive(unsigned(sender), object["payload"].toObject()); return;
    }
    fail(tr("Invalid room packet"));
}
void OnlineWireless::showDialog(QWidget* parent) {
	if (m_standard && !m_legacy->busy()) setReplicated(true);
	auto* dialog = new QDialog(parent); dialog->setAttribute(Qt::WA_DeleteOnClose);
	dialog->setWindowTitle(tr("Private Multiplayer Room"));
	dialog->setObjectName("wirelessRoomDialog");
	auto* layout = new QVBoxLayout(dialog);
	auto* explanation = new QLabel(tr("Connect directly by IP address and passphrase. Pokemon Wireless supports up to five players using their own ROM/save. GB/GBC Link Cable supports two players using their own ROM/save: matching games automatically use synchronized inputs and two local GB machines; different versions exchange serial data using one local GB each. Other replicated rooms support two to four cable players or two to five wireless players and require matching copies of every linked game's ROM on each PC. Wait for preparation to finish before entering a game link menu. Select the same mode on every PC."));
	explanation->setWordWrap(true); layout->addWidget(explanation);
	auto* partnerRow = new QHBoxLayout;
	auto* partner = new QLineEdit(m_replica->property("partnerRom").toString()); partner->setObjectName("partnerRom");
	partner->setPlaceholderText(tr("Other players' ROMs on this PC; each title is selected once"));
	auto* browsePartner = new QPushButton(tr("Browse...")); browsePartner->setObjectName("browsePartnerRom");
	partnerRow->addWidget(partner, 1); partnerRow->addWidget(browsePartner); layout->addLayout(partnerRow);
	connect(partner, &QLineEdit::textChanged, this, &OnlineWireless::setPartnerRom);
	connect(browsePartner, &QPushButton::clicked, dialog, [dialog, partner]() {
		auto paths = QFileDialog::getOpenFileNames(dialog, tr("Select the other players' GBA games"), {}, tr("GBA games (*.gba)"));
		if (!paths.isEmpty()) partner->setText(paths.join(" | "));
	});
	auto* tabs = new QTabWidget; tabs->setObjectName("wirelessRoomTabs"); layout->addWidget(tabs);
	auto* hostPage = new QWidget; auto* hostForm = new QFormLayout(hostPage);
	auto* joinPage = new QWidget; auto* joinForm = new QFormLayout(joinPage);
	tabs->addTab(hostPage, tr("Host")); tabs->addTab(joinPage, tr("Join"));
	auto newPort = [](const char* name) { auto* p = new QSpinBox; p->setObjectName(name); p->setRange(1024, 65535); p->setValue(8765); return p; };
	auto newPassword = [this](const char* name) { auto* p = new QLineEdit; p->setObjectName(name); p->setEchoMode(QLineEdit::Password); p->setPlaceholderText(tr("At least 12 characters")); p->setMaxLength(128); return p; };
	auto* hostPort = newPort("hostPort"); auto* hostPassword = newPassword("hostPassphrase");
	auto* hostIp = new QComboBox; hostIp->setObjectName("hostIp");
	auto* copyIp = new QPushButton(tr("Copy")); copyIp->setObjectName("copyHostIp");
	auto* refreshIp = new QPushButton(tr("Refresh")); refreshIp->setObjectName("refreshHostIp");
	auto refreshAddresses = [hostIp, copyIp]() {
		auto selected = hostIp->currentData().toString(); hostIp->clear();
		for (const auto& interface : QNetworkInterface::allInterfaces()) {
			if (!(interface.flags() & QNetworkInterface::IsUp) || !(interface.flags() & QNetworkInterface::IsRunning) || (interface.flags() & QNetworkInterface::IsLoopBack)) continue;
			for (const auto& entry : interface.addressEntries()) {
				auto address = entry.ip();
				if (address.protocol() != QAbstractSocket::IPv4Protocol || address.isLoopback() || address.isLinkLocal()) continue;
				hostIp->addItem(QString("%1 (%2)").arg(address.toString(), interface.humanReadableName()), address.toString());
			}
		}
		if (!hostIp->count()) hostIp->addItem(tr("No active IPv4 address"));
		int previous = hostIp->findData(selected); if (previous >= 0) hostIp->setCurrentIndex(previous);
		copyIp->setEnabled(!hostIp->currentData().toString().isEmpty());
	};
	auto* ipRow = new QWidget; auto* ipLayout = new QHBoxLayout(ipRow); ipLayout->setContentsMargins(0, 0, 0, 0);
	ipLayout->addWidget(hostIp, 1); ipLayout->addWidget(copyIp); ipLayout->addWidget(refreshIp);
	connect(copyIp, &QPushButton::clicked, dialog, [hostIp]() { QGuiApplication::clipboard()->setText(hostIp->currentData().toString()); });
	connect(refreshIp, &QPushButton::clicked, dialog, refreshAddresses); refreshAddresses();
	auto* device = new QComboBox; device->setObjectName("roomDevice");
	device->addItem(tr("GBA Link Cable"), true); device->addItem(tr("GBA Wireless Adapter"), false);
	device->addItem(tr("Pokemon Wireless"), "pokemon");
    device->addItem(tr("GB Link Cable"), "gb");
    device->addItem(tr("GBC Link Cable"), "gbc");
	auto* game=m_owner->onlineController();
    device->setCurrentIndex(m_gbMode=="gbc" ? 4 : m_gbMode=="gb" || (game&&game->platform()==mPLATFORM_GB) ? 3 : m_pokemonMode ? 2 : m_owner->wireless() ? 1 : 0);
	auto* players = new QSpinBox; players->setObjectName("roomPlayers"); players->setRange(2, 4); players->setValue(2);
	players->setMaximum(device->currentIndex() >= 3 ? 2 : device->currentIndex() == 0 ? 4 : 5);
	connect(device, &QComboBox::currentIndexChanged, dialog, [device, players, partner, browsePartner]() {
        players->setMaximum(device->currentIndex() >= 3 ? 2 : device->currentIndex() == 0 ? 4 : 5);
        bool pokemon = device->currentIndex() == 2;
        bool gb = device->currentIndex() >= 3;
        if(gb)players->setValue(2);
        if (pokemon) players->setValue(5);
        partner->setVisible(!pokemon && !gb); browsePartner->setVisible(!pokemon && !gb);
    });
	auto* joinPort = newPort("joinPort"); auto* joinPassword = newPassword("joinPassphrase");
	auto* address = new QLineEdit; address->setObjectName("joinAddress"); address->setPlaceholderText(tr("Friend's IP address or hostname"));
	auto* host = new QPushButton(tr("Host Room")); host->setObjectName("hostRoomButton"); host->setAutoDefault(false);
	auto* join = new QPushButton(tr("Join Room")); join->setObjectName("joinRoomButton"); join->setAutoDefault(false);
	hostForm->addRow(new QLabel(tr("Share your IP address, this port and the passphrase with your friends.")));
	hostForm->addRow(tr("Connection:"), device);
	hostForm->addRow(tr("Players:"), players);
	hostForm->addRow(tr("IP (LAN):"), ipRow);
	auto* ipHint = new QLabel(tr("Use this IP on the same network. Internet guests need your public IP and a forwarded TCP port."));
	ipHint->setWordWrap(true); hostForm->addRow(ipHint);
	hostForm->addRow(tr("TCP port:"), hostPort); hostForm->addRow(tr("Passphrase:"), hostPassword); hostForm->addRow(host);
	joinForm->addRow(tr("Host IP:"), address); joinForm->addRow(tr("TCP port:"), joinPort); joinForm->addRow(tr("Passphrase:"), joinPassword); joinForm->addRow(join);
	auto* status = new QLabel(m_status); status->setTextFormat(Qt::PlainText); status->setWordWrap(true);
	status->setObjectName("roomStatus"); layout->addWidget(status);
	auto* buttons = new QDialogButtonBox;
	auto* leaveButton = buttons->addButton(tr("Leave Room"), QDialogButtonBox::ActionRole);
	buttons->addButton(QDialogButtonBox::Close); layout->addWidget(buttons);
	connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::close);
	connect(host, &QPushButton::clicked, dialog, [this, hostPort, hostPassword, device, players]() { if (m_standard && !setReplicated(true)) return; hostRoom({}, quint16(hostPort->value()), hostPassword->text(), device->currentIndex() == 0, unsigned(players->value()), device->currentIndex() == 2, device->currentIndex()>=3 ? device->currentData().toString() : QString()); });
	connect(join, &QPushButton::clicked, dialog, [this, address, joinPort, joinPassword]() { if (m_standard && !setReplicated(true)) return; connectRoom(address->text(), quint16(joinPort->value()), joinPassword->text()); });
	connect(leaveButton, &QPushButton::clicked, this, &OnlineWireless::leave);
	auto refresh = [this, status, host, join, leaveButton, partner, browsePartner, device, players]() {
		status->setText(m_status);
		bool available = m_owner->canUseOnlineRoom() && !m_connected && !m_socket && !m_legacy->busy();
		host->setEnabled(available); join->setEnabled(available);
		players->setVisible(!m_standard); players->setEnabled(available);
		partner->setVisible(!m_standard && device->currentIndex()<2 && !m_pokemonMode && !m_gb); browsePartner->setVisible(!m_standard && device->currentIndex()<2 && !m_pokemonMode && !m_gb);
		partner->setEnabled(available); browsePartner->setEnabled(available); device->setEnabled(available);
		leaveButton->setEnabled(!m_leaving && (m_socket || m_connected || m_host || m_legacy->busy()));
	};
	connect(this, &OnlineWireless::statusChanged, dialog, refresh);
	connect(m_owner, &MultiplayerController::gameAttached, dialog, refresh);
	connect(m_owner, &MultiplayerController::gameDetached, dialog, refresh);
	connect(m_owner, &MultiplayerController::linkModeChanged, dialog, refresh);
	refresh(); dialog->resize(640, dialog->sizeHint().height()); dialog->show();
}
}
