/* SPDX-License-Identifier: MPL-2.0
 * Encrypted, authenticated whole-command RFU room. Hosting is explicit and runs
 * inside this application. There is no public listing or external service.
 */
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
#include <windows.h>
#include <ncrypt.h>
#include <wincrypt.h>
#endif

namespace QGBA {
namespace {
constexpr quint32 MaxPacket = 8192;
constexpr int Protocol = 3;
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
	QByteArray message("mGBA-RFU/3/");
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
struct RelayPeer;
struct RelayRoom {
	GBARFURoom medium;
	QByteArray salt, verifier;
	RelayPeer* peers[GBA_RFU_PLAYERS] = {};
	bool cable = false;
	unsigned transfer = 0, mode = 0, control = 0, received = 0, participants = 0, finished = 0;
	uint32_t data[4] = {};
	bool completing = false, error = false;
	qint64 transferAt = 0;
	QJsonObject pendingStart;
	RelayRoom() { GBARFURoomInit(&medium); medium.localLimit = GBA_RFU_PLAYERS; }
	~RelayRoom() { GBARFURoomDeinit(&medium); }
};
struct RelayPeer {
	QSslSocket* socket = nullptr;
	QByteArray input;
	QString room;
	GBASIORFU radio{};
	bool joined = false;
	QByteArray expectedProof;
	qint64 lastSeen = 0, opened = 0, rateStart = 0;
	unsigned rateCount = 0;
    QJsonObject deferredCommand;
    qint64 deferredUntil = 0, lastDeferredLog = 0;
	qint64 lastDiagnosticAt = 0;
	quint64 commandCounts[128] = {}, deferredSends = 0, mailboxOverwrites = 0;
	bool cableActive = false;
	unsigned cableMode = 0, sync = 0;
	uint32_t syncClock = 0;
	qint64 syncAt = 0;
};
void logRoomEvent(const QString& event) {
    QFile file(QCoreApplication::applicationDirPath() + "/online-room-log.txt");
    auto mode = QIODevice::WriteOnly | (file.size() > 65536 ? QIODevice::Truncate : QIODevice::Append);
    if (!file.open(mode)) return;
    QString safe = event.left(600); safe.replace('\r', ' '); safe.replace('\n', ' ');
    file.write((QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs) + " " + safe + "\n").toUtf8());
}
class RelayServer : public QTcpServer {
public:
	QSslCertificate certificate;
	QSslKey key;
	std::map<QSslSocket*, std::unique_ptr<RelayPeer>> peers;
	std::map<QString, std::unique_ptr<RelayRoom>> rooms;
	std::map<QString, QPair<qint64, unsigned>> attempts;
	QTimer timer;
	qint64 previousTick = QDateTime::currentMSecsSinceEpoch();
	RelayServer() {
		QObject::connect(&timer, &QTimer::timeout, this, [this]() { tick(); });
		timer.start(5);
	}
	void configure(const QByteArray& password, bool cable) {
		auto room = std::unique_ptr<RelayRoom>(new RelayRoom);
		room->cable = cable;
		room->salt = randomBytes();
		room->verifier = QPasswordDigestor::deriveKeyPbkdf2(QCryptographicHash::Sha256, password, room->salt, PasswordIterations, 32);
		rooms["direct"] = std::move(room);
	}
	~RelayServer() {
		for (auto& pair : peers) { pair.first->disconnect(this); if (pair.second->joined) GBASIORFUDestroy(&pair.second->radio); }
	}
	void incomingConnection(qintptr descriptor) override {
		auto* socket = new QSslSocket(this);
		if (!socket->setSocketDescriptor(descriptor)) { socket->deleteLater(); return; }
		if (peers.size() >= 128) { socket->abort(); socket->deleteLater(); return; }
		socket->setReadBufferSize(65536);
		socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
		socket->setLocalCertificate(certificate);
		socket->setPrivateKey(key);
		socket->setProtocol(QSsl::TlsV1_2OrLater);
		socket->setPeerVerifyMode(QSslSocket::VerifyNone); // Client authenticates with its private room passphrase.
		auto peer = std::unique_ptr<RelayPeer>(new RelayPeer);
		peer->socket = socket;
		peer->opened = peer->lastSeen = QDateTime::currentMSecsSinceEpoch();
		peers[socket] = std::move(peer);
		QObject::connect(socket, &QSslSocket::encrypted, this, [this, socket]() {
			auto found = peers.find(socket); if (found == peers.end() || rooms.empty()) { socket->abort(); return; }
			auto& p = *found->second;
			auto now = QDateTime::currentMSecsSinceEpoch();
			auto& attempt = attempts[socket->peerAddress().toString()];
			if (now - attempt.first >= 60000) attempt = {now, 0};
			if (attempt.second >= 8) { reject(p, "Too many connection attempts; wait one minute"); socket->disconnectFromHost(); return; }
			++attempt.second;
			auto& room = *rooms.begin()->second;
			auto nonce = randomBytes();
			auto pin = certificate.digest(QCryptographicHash::Sha256);
			p.expectedProof = proof(room.verifier, "client", nonce, pin);
			writePacket(socket, {{"type", "challenge"}, {"protocol", Protocol}, {"iterations", PasswordIterations},
				{"device", room.cable ? "cable" : "wireless"},
				{"salt", QString::fromLatin1(room.salt.toHex())}, {"nonce", QString::fromLatin1(nonce.toHex())},
				{"proof", QString::fromLatin1(proof(room.verifier, "host", nonce, pin).toHex())}});
		});
		QObject::connect(socket, &QSslSocket::readyRead, this, [this, socket]() {
			auto found = peers.find(socket); if (found == peers.end()) return;
			auto& p = *found->second;
			p.input += socket->readAll();
			QJsonObject message;
			while (extract(p.input, message)) {
				if (!handle(p, message)) { socket->disconnectFromHost(); break; }
				message = QJsonObject();
			}
		});
		QObject::connect(socket, &QSslSocket::disconnected, this, [this, socket]() {
			auto found = peers.find(socket); if (found == peers.end()) return;
			QString code = found->second->room;
			if (found->second->joined) {
				auto& room = *rooms.at(code);
				if (room.cable) removeCableMember(room, *found->second);
				room.peers[found->second->radio.index] = nullptr;
				GBASIORFUDestroy(&found->second->radio);
			}
			peers.erase(found);
			socket->deleteLater();
			if (!code.isEmpty()) { updatePeople(code); auto r = rooms.find(code); if (r != rooms.end()) { bool any = false; for (auto* member : r->second->peers) any |= bool(member); if (!any) rooms.erase(r); } }
		});
		socket->startServerEncryption();
	}
	bool reject(RelayPeer& p, const QString& reason) { logRoomEvent(QString("server reject slot=%1 reason=%2").arg(p.joined ? p.radio.index : -1).arg(reason)); writePacket(p.socket, {{"type", "error"}, {"message", reason}}); return false; }
	void updatePeople(const QString& code) {
		auto found = rooms.find(code); if (found == rooms.end()) return;
		int count = 0; for (auto* p : found->second->peers) count += bool(p);
		int active = 0; for (auto* p : found->second->peers) if (p && p->cableActive) ++active;
		bool ready = active > 1, haveMode = false; unsigned mode = 0;
		for (auto* p : found->second->peers) if (p && p->cableActive) { if (!haveMode) { mode = p->cableMode; haveMode = true; } else ready &= mode == p->cableMode; }
		for (auto* p : found->second->peers) if (p) writePacket(p->socket, {{"type", "people"}, {"count", count}, {"active", active}, {"ready", ready}, {"capacity", found->second->cable ? 4 : GBA_RFU_PLAYERS}});
	}
	void releaseSync(RelayRoom& room) {
		if (!room.peers[0] || !room.peers[0]->sync) return;
		for (auto* p : room.peers) if (p && p->cableActive && p->sync != room.peers[0]->sync) return;
		for (auto* p : room.peers) if (p && p->sync) {
			if (!p->radio.index) writePacket(p->socket, {{"type", "cable-sync"}, {"token", double(p->sync)}});
			p->sync = 0;
		}
	}
	void cableResult(RelayRoom& room) {
		room.completing = true;
		QJsonArray words; for (auto value : room.data) words.append(double(value));
		for (auto* p : room.peers) if (p && (room.participants & (1U << p->radio.index))) writePacket(p->socket,
			{{"type", "cable-result"}, {"token", double(room.transfer)}, {"mode", double(room.mode)}, {"words", words}, {"error", room.error}});
	}
	void cableFinished(RelayRoom& room) {
		if (!room.completing || (room.finished & room.participants) != room.participants) return;
		room.transfer = 0; room.completing = false;
		if (!room.pendingStart.isEmpty()) {
			auto pending = room.pendingStart; room.pendingStart = {};
			if (room.peers[0] && room.peers[0]->cableActive) handleCable(*room.peers[0], pending);
		}
		releaseSync(room);
	}
	void removeCableMember(RelayRoom& room, RelayPeer& p) {
		p.cableActive = false; p.sync = 0;
		if (!p.radio.index) room.pendingStart = {};
		unsigned bit = 1U << p.radio.index;
		if (room.transfer && (room.participants & bit)) {
			room.error = true; room.data[p.radio.index] = 0xFFFFFFFF; room.received |= bit; room.finished |= bit;
			if (!room.completing && (room.received & room.participants) == room.participants) cableResult(room);
			cableFinished(room);
		}
		releaseSync(room);
	}
	bool handleCable(RelayPeer& p, const QJsonObject& message) {
		auto& room = *rooms.at(p.room);
		auto type = message["type"].toString();
		if (type == "cable-attach") {
			uint32_t mode;
			if (!word(message["mode"], mode) || (mode > 12 && mode != 0xFFFFFFFFU)) return reject(p, "Invalid cable mode");
			removeCableMember(room, p); p.cableActive = true; p.cableMode = mode;
			if (!p.radio.index) for (auto* member : room.peers) if (member && member->radio.index)
				writePacket(member->socket, {{"type", "cable-clock-reset"}});
			if (p.radio.index && room.peers[0] && room.peers[0]->sync)
				writePacket(p.socket, {{"type", "cable-advance"}, {"token", double(room.peers[0]->sync)}, {"clock", double(room.peers[0]->syncClock)}});
			updatePeople(p.room); return true;
		}
		if (type == "cable-detach") { removeCableMember(room, p); updatePeople(p.room); return true; }
		if (!p.cableActive) return reject(p, "Load a GBA game before using the online cable");
		uint32_t mode;
		if (type == "cable-mode") {
			if (!word(message["mode"], mode) || (mode > 12 && mode != 0xFFFFFFFFU)) return reject(p, "Invalid cable mode");
			p.cableMode = mode; updatePeople(p.room); return true;
		}
		uint32_t token;
		if (!word(message["token"], token) || !token) return reject(p, "Invalid cable sequence");
		if (type == "cable-sync") {
			uint32_t clock;
			if (!word(message["clock"], clock)) return reject(p, "Invalid cable clock; update every player to the same build");
			// A detach may retire a checkpoint while its acknowledgement is in flight.
			if (p.radio.index && (!room.peers[0] || room.peers[0]->sync != token)) return true;
			p.sync = token; p.syncAt = QDateTime::currentMSecsSinceEpoch();
			p.syncClock = clock;
			if (!p.radio.index) for (auto* member : room.peers) if (member && member->radio.index && member->cableActive)
				writePacket(member->socket, {{"type", "cable-advance"}, {"token", double(token)}, {"clock", double(clock)}});
			releaseSync(room); return true;
		}
		if (type == "cable-finished") {
			if (token != room.transfer) return true;
			if (!room.completing) return reject(p, "Unexpected cable completion");
			room.finished |= 1U << p.radio.index; cableFinished(room); return true;
		}
		uint32_t value, control;
		if (!word(message["mode"], mode) || (mode > 12 && mode != 0xFFFFFFFFU) || !word(message["value"], value)) return reject(p, "Invalid cable data");
		if (type == "cable-start") {
			uint32_t clock;
			if (!word(message["clock"], clock)) return reject(p, "Invalid cable clock");
			if (p.radio.index || mode > GBA_SIO_MULTI || !word(message["control"], control) || control > 65535) return reject(p, "Only the cable parent can start a valid transfer");
			if (room.transfer) {
				if (!room.completing || !room.pendingStart.isEmpty()) return reject(p, "Cable transfer restarted unexpectedly");
				room.pendingStart = message; return true;
			}
			room.transfer = token; room.mode = mode; room.control = control;
			room.received = 1; room.finished = 0; room.participants = 0; room.error = false; room.completing = false;
			room.transferAt = QDateTime::currentMSecsSinceEpoch();
			for (auto& data : room.data) data = 0xFFFFFFFF;
			room.data[0] = value;
			for (auto* member : room.peers) if (member && member->cableActive) room.participants |= 1U << member->radio.index;
			for (auto* member : room.peers) if (member && member->radio.index && member->cableActive)
				writePacket(member->socket, {{"type", "cable-latch"}, {"token", double(token)}, {"mode", double(mode)}, {"control", double(control)}, {"clock", double(clock)}});
			if (room.participants == 1) room.error = true;
			if ((room.received & room.participants) == room.participants) cableResult(room);
			return true;
		}
		if (type != "cable-data") return reject(p, "Invalid cable packet");
		if (token != room.transfer || room.completing) return true;
		unsigned bit = 1U << p.radio.index;
		if (!(room.participants & bit) || (room.received & bit)) return reject(p, "Unexpected cable data");
		room.data[p.radio.index] = mode == room.mode ? value : 0xFFFFFFFF;
		room.error |= mode != room.mode; room.received |= bit;
		if ((room.received & room.participants) == room.participants) cableResult(room);
		return true;
	}
    bool radioCanSend(const RelayPeer& p, const QJsonObject& message) const {
        unsigned command = unsigned(message["command"].toInt());
        if (command != 0x25 && command != 0x37) return true;
        const auto& radio = p.radio.room->peers[p.radio.index];
        if (radio.hosting) {
            for (int child : radio.children) if (child >= 0 && p.radio.room->peers[child].rxSize[0]) return false;
        } else if (radio.connected && radio.txSize) return false;
        return true;
    }
    bool executeRadioCommand(RelayPeer& p, const QJsonObject& message) {
        auto args = message["args"].toArray();
        unsigned command = unsigned(message["command"].toInt());
		++p.commandCounts[command];
		if (command == 0x30 || command == 0x3D) logRadioState(p, "before game disconnect/shutdown");
		if (command == 0x24 || command == 0x25 || command == 0x37) {
			const auto& radio = p.radio.room->peers[p.radio.index];
			if (radio.hosting) {
				for (int i = 0; i < 4; ++i) if (radio.children[i] >= 0) {
					const auto& child = p.radio.room->peers[radio.children[i]];
					p.mailboxOverwrites += child.rxSize[0] != 0;
					p.mailboxOverwrites += child.txSize && radio.rxSize[i];
				}
			} else p.mailboxOverwrites += radio.connected && radio.txSize;
		}
        GBARFUExchange(&p.radio, 0x99660000U | (unsigned(args.size()) << 8) | command);
        for (auto value : args) GBARFUExchange(&p.radio, uint32_t(value.toDouble()));
        QJsonArray output;
        unsigned count = p.radio.outputSize;
		if (count > 1 && (p.radio.output[0] & 255) == 0xEE)
			logRoomEvent(QString("server wireless adapter-error slot=%1 command=%2 reason=%3").arg(p.radio.index).arg(command, 2, 16, QLatin1Char('0')).arg(p.radio.output[1]));
        for (unsigned i = 0; i < count; ++i) output.append(double(GBARFUExchange(&p.radio, 0x80000000U)));
        bool written = writePacket(p.socket, {{"type", "reply"}, {"token", message["token"]}, {"words", output}});
        if (written) notifyRadios();
        return written;
    }
	void logRadioState(RelayPeer& p, const QString& reason) {
		const auto& radio = p.radio.room->peers[p.radio.index];
		QStringList counts, receive;
		for (unsigned i = 0; i < 128; ++i) if (p.commandCounts[i]) counts.append(QString("%1:%2").arg(i, 2, 16, QLatin1Char('0')).arg(p.commandCounts[i]));
		for (auto size : radio.rxSize) receive.append(QString::number(size));
		logRoomEvent(QString("server wireless slot=%1 reason=%2 hosting=%3 open=%4 connected=%5 phase=%6 tx-bytes=%7 rx-bytes=%8 deferred=%9 deferred-sends=%10 mailbox-busy-sends=%11 commands=%12")
			.arg(p.radio.index).arg(reason).arg(radio.hosting).arg(radio.open).arg(radio.connected).arg(int(p.radio.phase))
			.arg(radio.txSize).arg(receive.join(',')).arg(!p.deferredCommand.isEmpty()).arg(p.deferredSends).arg(p.mailboxOverwrites).arg(counts.join(',')));
	}
    void flushDeferred() {
        // At most one validated command per peer. SendDataWait may wait briefly
        // for the receiver's single mailbox; non-wait sends keep their old behavior.
        // A bounded grace period prevents an inactive game from stopping the room.
        auto now = QDateTime::currentMSecsSinceEpoch();
        for (int pass = 0; pass < GBA_RFU_PLAYERS; ++pass) {
            bool advanced = false;
            for (auto& pair : peers) {
                auto& p = *pair.second;
                if (p.deferredCommand.isEmpty()) continue;
                bool ready = radioCanSend(p, p.deferredCommand);
                if (!ready && now < p.deferredUntil) continue;
                if (!ready && now - p.lastDeferredLog > 10000) {
                    logRoomEvent(QString("server wireless send-wait grace expired slot=%1").arg(p.radio.index));
                    p.lastDeferredLog = now;
                }
                auto command = p.deferredCommand; p.deferredCommand = {};
                if (!executeRadioCommand(p, command)) p.socket->disconnectFromHost();
                advanced = true;
            }
            if (!advanced) break;
        }
    }
	bool handle(RelayPeer& p, const QJsonObject& message) {
		auto now = QDateTime::currentMSecsSinceEpoch();
		p.lastSeen = now;
		if (now - p.rateStart >= 1000) { p.rateStart = now; p.rateCount = 0; }
		if (++p.rateCount > 3000) return reject(p, "Request rate exceeded");
		QString type = message["type"].toString();
		if (!p.joined) {
			QByteArray response;
			if (type != "auth" || message["protocol"].toInt() != Protocol || !hex32(message["proof"], response)
				|| p.expectedProof.isEmpty() || !equalSecret(response, p.expectedProof)) return reject(p, "Incorrect passphrase or authentication response");
			p.expectedProof.fill('\0'); p.expectedProof.clear();
			attempts[p.socket->peerAddress().toString()].second = 0;
			auto found = rooms.find("direct");
			if (found == rooms.end()) return reject(p, "Host room is unavailable");
			if (found->second->cable) { int count = 0; for (auto* peer : found->second->peers) count += bool(peer); if (count >= 4) return reject(p, "Room is full (4 cable players)"); }
			if (!GBASIORFUCreate(&p.radio, &found->second->medium)) return reject(p, "Room is full (5 players)");
			p.radio.phase = RFU_COMMAND;
			p.room = "direct"; p.joined = true;
			found->second->peers[p.radio.index] = &p;
			writePacket(p.socket, {{"type", "joined"}, {"index", p.radio.index}, {"protocol", Protocol}});
			updatePeople(p.room);
			return true;
		}
		if (type == "ping") return writePacket(p.socket, {{"type", "pong"}});
		if (rooms.at(p.room)->cable) return handleCable(p, message);
		if (type == "reset") {
            p.deferredCommand = {};
			GBASIORFUReset(&p.radio); p.radio.phase = RFU_COMMAND;
			return writePacket(p.socket, {{"type", "reset-ok"}});
		}
		if (type != "command") return reject(p, "Invalid packet");
		uint32_t token, command;
		auto args = message["args"].toArray();
		if (!message["args"].isArray() || !word(message["token"], token) || !token || !word(message["command"], command) || command > 0x7F || args.size() > GBA_RFU_WORDS - 1 || p.radio.phase != RFU_COMMAND) return reject(p, "Invalid command");
		uint32_t values[GBA_RFU_WORDS];
		for (int i = 0; i < args.size(); ++i) if (!word(args[i], values[i])) return reject(p, "Invalid command arguments");
        if (!p.deferredCommand.isEmpty()) return reject(p, "An adapter command is already pending");
        if (!radioCanSend(p, message)) {
			++p.deferredSends;
            p.deferredCommand = message;
            p.deferredUntil = QDateTime::currentMSecsSinceEpoch() + 250;
            return true;
        }
        bool written = executeRadioCommand(p, message);
        if (written) flushDeferred();
        return written;
	}
	void notifyRadios() {
        for (auto& pair : peers) {
            auto& p = *pair.second;
            if (!p.joined || rooms.at(p.room)->cable) continue;
            uint32_t event;
            if (GBARFUPoll(&p.radio, &event)) {
                writePacket(p.socket, {{"type", "event"}, {"word", double(event)}});
                GBARFUExchange(&p.radio, 0x99660000U | ((event & 255) | 0x80));
            }
        }
    }
	void tick() {
		auto now = QDateTime::currentMSecsSinceEpoch();
		uint32_t cycles = uint32_t(qBound<qint64>(qint64(0), now - previousTick, qint64(1000)) * 16777);
		previousTick = now;
		for (auto& pair : peers) {
			auto& p = *pair.second;
			if ((!p.joined && now - p.opened > 10000) || now - p.lastSeen > 20000) { p.socket->abort(); break; }
			if (!p.joined) continue;
			auto& room = *rooms.at(p.room);
			if (!room.cable && now - p.lastDiagnosticAt >= 10000) { p.lastDiagnosticAt = now; logRadioState(p, "heartbeat"); }
			if (room.cable) {
				if ((room.transfer && now - room.transferAt > 10000) || (p.sync && now - p.syncAt > 10000)) {
					writePacket(p.socket, {{"type", "error"}, {"message", "A cable peer stopped responding; reconnect the games"}});
					p.socket->disconnectFromHost(); break;
				}
				continue;
			}
			GBARFUAdvance(&p.radio, cycles);
			uint32_t event;
			if (GBARFUPoll(&p.radio, &event)) {
				writePacket(p.socket, {{"type", "event"}, {"word", double(event)}});
				// The client performs the GPIO acknowledgement locally before it
				// can send its next whole command over the ordered TLS stream.
				GBARFUExchange(&p.radio, 0x99660000U | ((event & 255) | 0x80));
			}
		}
        flushDeferred();
		for (auto i = attempts.begin(); i != attempts.end();) { if (now - i->second.first > 60000) i = attempts.erase(i); else ++i; }
	}
};
}

LegacyOnlineWireless::LegacyOnlineWireless(GBARFURoom* room, MultiplayerController* owner)
	: QObject(owner), m_room(room), m_owner(owner) {
	m_diagnosticClock.start();
	m_network.context = this; m_network.command = command; m_network.wait = wait;
	m_cableNetwork.mutex = &room->mutex; m_cableNetwork.context = this;
	m_cableNetwork.send = cableCommand; m_cableNetwork.wait = wait;
	connect(&m_heartbeat, &QTimer::timeout, this, [this]() { send({{"type", "ping"}}); if (++m_logTicks % 5 == 0) logState("heartbeat"); });
	connect(owner, &MultiplayerController::gameDetached, this, [this]() {
		if (m_connected && !m_cable && !m_owner->reconfiguring()) command(this, 0, 0xFFFF, 0, nullptr);
	});
}
LegacyOnlineWireless::~LegacyOnlineWireless() { leave(); }

void LegacyOnlineWireless::wake() {
	if (auto* thread = m_waiting.exchange(nullptr)) mCoreThreadStopWaiting(thread);
}
void LegacyOnlineWireless::wait(void* context, bool waiting) {
	auto* self = static_cast<LegacyOnlineWireless*>(context);
	if (!waiting) { self->wake(); return; }
	auto* thread = mCoreThreadGet();
	if (thread) { self->m_waiting.store(thread); mCoreThreadWaitFromThread(thread); }
}
void LegacyOnlineWireless::command(void* context, unsigned token, unsigned command, unsigned count, const uint32_t* args) {
	auto* self = static_cast<LegacyOnlineWireless*>(context);
	QJsonArray input;
	for (unsigned i = 0; i < count; ++i) input.append(double(args[i]));
	unsigned epoch = self->m_epoch.load();
	QMetaObject::invokeMethod(self, [self, token, command, input, epoch]() {
		if (self->m_epoch.load() != epoch) return;
		if (!self->m_connected) {
			if (token) {
				MutexLock(&self->m_room->mutex);
				self->m_network.replyToken = token; self->m_network.replySize = 2;
				self->m_network.reply[0] = 0x996601EE; self->m_network.reply[1] = 1;
				MutexUnlock(&self->m_room->mutex); self->wake();
			}
			return;
		}
		if (command == 0xFFFF) {
			++self->m_resetsPending;
			MutexLock(&self->m_room->mutex);
			self->m_network.eventRead = self->m_network.eventWrite;
			MutexUnlock(&self->m_room->mutex);
			self->send({{"type", "reset"}});
		}
		else self->send({{"type", "command"}, {"token", double(token)}, {"command", double(command)}, {"args", input}});
	}, Qt::QueuedConnection);
}
void LegacyOnlineWireless::logState(const QString& reason) {
    QString state = QString("client device=%1 event=%2 sent=%3 received=%4 last-out=%5 last-in=%6")
        .arg(m_cable ? "cable" : "wireless", reason).arg(m_sent).arg(m_received).arg(m_lastOutgoing, m_lastIncoming);
    if (m_cable) {
        MutexLock(&m_room->mutex);
        state += QString(" players=%1 ready=%2 latch=%3 reply=%4 advance=%5 sync-reply=%6")
            .arg(m_cableNetwork.players).arg(m_cableNetwork.ready).arg(m_cableNetwork.latch)
            .arg(m_cableNetwork.reply).arg(m_cableNetwork.advance).arg(m_cableNetwork.syncReply);
        MutexUnlock(&m_room->mutex);
    }
    if (!m_cable) {
		QStringList counts;
		for (unsigned i = 0; i < 128; ++i) if (m_commandCounts[i]) counts.append(QString("%1:%2").arg(i, 2, 16, QLatin1Char('0')).arg(m_commandCounts[i]));
		state += QString(" room-players=%1 pending-command=%2 pending-ms=%3 rtt-count=%4 rtt-mean-ms=%5 rtt-max-ms=%6 unmatched-replies=%7 commands=%8")
			.arg(m_roomPlayers).arg(m_pendingToken ? QString::number(m_pendingCommand, 16) : "none")
			.arg(m_pendingAt >= 0 ? m_diagnosticClock.elapsed() - m_pendingAt : 0).arg(m_rttCount)
			.arg(m_rttCount ? double(m_rttTotal) / double(m_rttCount) : 0, 0, 'f', 2).arg(m_rttMax).arg(m_replyMismatches).arg(counts.join(','));
        MutexLock(&m_room->mutex);
        state += QString(" slot=%1 requested=%2 replied=%3 queued-events=%4").arg(m_network.index)
            .arg(m_network.sequence).arg(m_network.replyToken).arg(m_network.eventWrite - m_network.eventRead);
        MutexUnlock(&m_room->mutex);
    }
    logRoomEvent(state);
}
void LegacyOnlineWireless::send(const QJsonObject& message) {
	if (!m_cable && message["type"].toString() == "command") {
		m_pendingCommand = unsigned(message["command"].toInt());
		m_pendingToken = unsigned(message["token"].toDouble()); m_pendingAt = m_diagnosticClock.elapsed();
		if (m_pendingCommand < 128) ++m_commandCounts[m_pendingCommand];
	}
    ++m_sent; if (message["type"].toString() != "ping") m_lastOutgoing = message["type"].toString();
    if (m_lastOutgoing == "command") {
        m_lastOutgoing += QString("/%1").arg(message["command"].toInt(), 2, 16, QLatin1Char('0'));
		if (message["command"].toInt() == 0x30) logState("game requested wireless disconnect");
		if (message["command"].toInt() == 0x3D) logState("game requested adapter shutdown");
    }
	if (!writePacket(m_socket, message) && m_connected) fail(tr("Connection cannot keep up; room disconnected"));
}
void LegacyOnlineWireless::cableCommand(void* context, unsigned operation, unsigned token, uint32_t mode, uint32_t value, uint32_t control, uint32_t clock) {
	auto* self = static_cast<LegacyOnlineWireless*>(context);
	unsigned epoch = self->m_epoch.load();
	QMetaObject::invokeMethod(self, [self, operation, token, mode, value, control, clock, epoch]() {
		if (self->m_epoch.load() != epoch || !self->m_connected || !self->m_cable) return;
		static const char* types[] = {"cable-attach", "cable-detach", "cable-mode", "cable-start", "cable-data", "cable-sync", "cable-finished"};
		if (operation > NET_CABLE_FINISHED) return;
		self->send({{"type", types[operation]}, {"token", double(token)}, {"mode", double(mode)}, {"value", double(value)}, {"control", double(control)}, {"clock", double(clock)}});
	}, Qt::QueuedConnection);
}
void LegacyOnlineWireless::fail(const QString& reason) {
	if (m_connected || m_socket || m_host) logState("ending: " + reason);
	++m_epoch;
	m_connected = false; m_heartbeat.stop(); m_status = reason;
	m_passphrase.fill('\0'); m_passphrase.clear(); m_authSent = false;
	MutexLock(&m_room->mutex);
	m_cableNetwork.connected = m_cableNetwork.ready = false;
	m_network.replyToken = m_network.sequence; m_network.replySize = 2;
	m_network.reply[0] = 0x996601EE; m_network.reply[1] = 1;
	if (m_network.eventWrite - m_network.eventRead < 64) m_network.events[m_network.eventWrite++ % 64] = 0x99660029;
	MutexUnlock(&m_room->mutex);
	wake();
	if (m_socket) { m_socket->disconnect(this); m_socket->abort(); m_socket->deleteLater(); m_socket = nullptr; }
	if (m_host) { m_host->close(); m_host->deleteLater(); m_host = nullptr; }
	m_owner->setNetwork(nullptr);
	emit statusChanged();
}
void LegacyOnlineWireless::leave() {
	fail(tr("Offline"));
}
void LegacyOnlineWireless::hostRoom(const QString& address, quint16 port, const QString& password, bool cable) {
	if (!m_owner->canUseOnlineRoom()) { m_status = tr("Use one GBA game window to host a room"); emit statusChanged(); return; }
	leave();
	if (!port || password.toUtf8().size() < 12 || password.toUtf8().size() > 128) { m_status = tr("Enter a port and a passphrase of 12 to 128 bytes"); emit statusChanged(); return; }
	auto* host = new RelayServer;
	host->setParent(this);
	QHostAddress bind = address.trimmed() == "127.0.0.1" ? QHostAddress::LocalHost : QHostAddress::AnyIPv4;
	host->configure(password.toUtf8(), cable);
	if (!makeIdentity(host->certificate, host->key) || !host->listen(bind, port)) { host->deleteLater(); m_status = tr("Cannot create the host certificate or open the room port"); emit statusChanged(); return; }
	m_host = host;
	connectRoom("127.0.0.1", port, password);
}
void LegacyOnlineWireless::connectRoom(const QString& address, quint16 port, const QString& password) {
	if (!m_owner->canUseOnlineRoom()) { m_status = tr("Use one GBA game window to join a room"); emit statusChanged(); return; }
	if (m_socket || m_connected) leave();
	if (address.trimmed().isEmpty() || !port || password.toUtf8().size() < 12 || password.toUtf8().size() > 128) { m_status = tr("Enter the host IP, port and a passphrase of 12 to 128 bytes"); emit statusChanged(); return; }
	m_buffer.clear(); m_resetsPending = 0; m_authSent = false; m_passphrase = password.toUtf8();
	m_sent = m_received = m_logTicks = 0; m_lastOutgoing.clear(); m_lastIncoming.clear();
	m_roomPlayers = m_pendingToken = 0; m_pendingAt = -1; m_rttTotal = m_rttMax = 0; m_rttCount = m_replyMismatches = 0;
	for (auto& count : m_commandCounts) count = 0;
	logRoomEvent("diagnostics=2026-10-31; timings measure command round trips, not FPS; no packet payloads recorded");
	logRoomEvent("client connecting; addresses and passphrases omitted");
	m_network.replyToken = m_network.replySize = m_network.eventRead = m_network.eventWrite = 0;
	auto* socket = new QSslSocket(this); m_socket = socket;
	socket->setProtocol(QSsl::TlsV1_2OrLater);
	socket->setReadBufferSize(65536);
	connect(socket, &QSslSocket::connected, socket, [socket]() { socket->setSocketOption(QAbstractSocket::LowDelayOption, 1); });
	connect(socket, &QSslSocket::encrypted, socket, [socket]() { socket->setSocketOption(QAbstractSocket::LowDelayOption, 1); });
	connect(socket, &QSslSocket::sslErrors, this, [this, socket](const QList<QSslError>& errors) {
		// The application verifies this TLS endpoint with a passphrase proof
		// bound to its certificate before releasing any adapter commands.
		auto certificate = socket->peerCertificate();
		auto now = QDateTime::currentDateTimeUtc();
		if (certificate.isNull() || !certificate.isSelfSigned() || certificate.effectiveDate() > now || certificate.expiryDate() < now) { fail(tr("Host TLS certificate is invalid or expired")); return; }
		for (const auto& error : errors) switch (error.error()) {
		case QSslError::SelfSignedCertificate:
		case QSslError::HostNameMismatch:
		case QSslError::CertificateUntrusted:
		case QSslError::UnableToGetIssuerCertificate:
		case QSslError::UnableToGetLocalIssuerCertificate:
		case QSslError::UnableToVerifyFirstCertificate:
			break;
		default: fail(tr("Host TLS certificate is invalid: %1").arg(error.errorString())); return;
		}
		socket->ignoreSslErrors(errors);
	});
	connect(socket, &QSslSocket::readyRead, this, [this, socket]() {
		m_buffer += socket->readAll();
		QJsonObject message;
		while (m_socket == socket && extract(m_buffer, message)) { receive(message); message = QJsonObject(); }
	});
	connect(socket, &QSslSocket::disconnected, this, [this]() { fail(tr("Room disconnected")); });
	connect(socket, &QSslSocket::errorOccurred, this, [this, socket](QAbstractSocket::SocketError) { fail(tr("Connection failed: %1").arg(socket->errorString())); });
	m_status = tr("Connecting to private host..."); emit statusChanged();
	socket->connectToHostEncrypted(address.trimmed(), port);
	QTimer::singleShot(10000, socket, [this, socket]() { if (m_socket == socket && !m_connected) fail(tr("Room connection timed out")); });
}
void LegacyOnlineWireless::receive(const QJsonObject& message) {
	auto type = message["type"].toString();
	++m_received; if (type != "pong") m_lastIncoming = type;
	if (type == "error") { fail(tr("Host: %1").arg(message["message"].toString().left(200))); return; }
	if (type == "challenge") {
		if (message["protocol"].toInt() != Protocol) { fail(tr("Room versions differ. Update every player to the same build.")); return; }
		QByteArray salt, nonce, hostProof;
		auto device = message["device"].toString();
		if (m_connected || m_authSent || !m_socket || !m_socket->isEncrypted() || message["protocol"].toInt() != Protocol
			|| (device != "wireless" && device != "cable")
			|| message["iterations"].toInt() != PasswordIterations || !hex32(message["salt"], salt)
			|| !hex32(message["nonce"], nonce) || !hex32(message["proof"], hostProof)) { fail(tr("Invalid host authentication challenge")); return; }
		auto key = QPasswordDigestor::deriveKeyPbkdf2(QCryptographicHash::Sha256, m_passphrase, salt, PasswordIterations, 32);
		m_passphrase.fill('\0'); m_passphrase.clear();
		auto pin = m_socket->peerCertificate().digest(QCryptographicHash::Sha256);
		if (!equalSecret(proof(key, "host", nonce, pin), hostProof)) { key.fill('\0'); fail(tr("Incorrect passphrase or host authentication failed")); return; }
		m_cable = device == "cable";
		auto clientProof = proof(key, "client", nonce, pin); key.fill('\0');
		m_authSent = true;
		if (!writePacket(m_socket, {{"type", "auth"}, {"protocol", Protocol}, {"proof", QString::fromLatin1(clientProof.toHex())}})) fail(tr("Cannot authenticate with the host"));
		return;
	}
	if (type == "joined") {
		int index = message["index"].toInt(-1);
		if (index < 0 || index >= (m_cable ? 4 : GBA_RFU_PLAYERS) || message["protocol"].toInt() != Protocol || !m_authSent || !m_owner->canUseOnlineRoom()) { fail(tr("Invalid room assignment")); return; }
		m_connected = true;
		if (m_cable) {
			MutexLock(&m_room->mutex);
			m_cableNetwork.index = index; m_cableNetwork.players = 1; m_cableNetwork.connected = true; m_cableNetwork.ready = false;
			m_cableNetwork.reply = m_cableNetwork.latch = m_cableNetwork.syncReply = 0;
			MutexUnlock(&m_room->mutex);
			if (!m_owner->setCableNetwork(&m_cableNetwork)) { fail(tr("Cannot connect the Internet link cable")); return; }
		} else {
			m_network.index = index;
			if (!m_owner->setNetwork(&m_network)) { fail(tr("Cannot attach the wireless adapter")); return; }
		}
		m_heartbeat.start(2000); m_status = tr("Connected to private room"); logState(QString("joined slot=%1").arg(index)); emit statusChanged(); return;
	}
	if (!m_connected) { fail(tr("Invalid room handshake")); return; }
	if (type == "people") {
		int count = message["count"].toInt(), active = message["active"].toInt();
		if (count < 1 || count > (m_cable ? 4 : GBA_RFU_PLAYERS) || active < 0 || active > count) { fail(tr("Invalid room size")); return; }
		bool changed = m_roomPlayers != unsigned(count); m_roomPlayers = unsigned(count);
		if (m_cable) { MutexLock(&m_room->mutex); m_cableNetwork.players = qMax(1, active); m_cableNetwork.ready = message["ready"].toBool(); MutexUnlock(&m_room->mutex); }
		m_status = m_cable ? tr("Internet Link Cable: %1 / 4 players").arg(count) : tr("Wireless Adapter: %1 / 5 players").arg(count);
		if (changed) logState("room membership changed");
		emit statusChanged(); return;
	}
	if (type == "pong") return;
	if (m_cable) {
		if (type == "cable-clock-reset") {
			MutexLock(&m_room->mutex); ++m_cableNetwork.clockEpoch; MutexUnlock(&m_room->mutex); wake(); return;
		}
		uint32_t token;
		if (!word(message["token"], token) || !token) { fail(tr("Invalid cable response")); return; }
		if (type == "cable-sync") {
			MutexLock(&m_room->mutex); m_cableNetwork.syncReply = token; MutexUnlock(&m_room->mutex); wake(); return;
		}
		if (type == "cable-advance") {
			uint32_t clock;
			if (!word(message["clock"], clock)) { fail(tr("Invalid cable clock")); return; }
			MutexLock(&m_room->mutex); m_cableNetwork.advance = token; m_cableNetwork.advanceClock = clock; MutexUnlock(&m_room->mutex); wake(); return;
		}
		uint32_t mode, control;
		if (!word(message["mode"], mode) || mode > GBA_SIO_MULTI) { fail(tr("Invalid cable transfer mode")); return; }
		if (type == "cable-latch") {
			uint32_t clock;
			if (!word(message["control"], control) || control > 65535 || !word(message["clock"], clock)) { fail(tr("Invalid cable transfer settings")); return; }
			MutexLock(&m_room->mutex);
			m_cableNetwork.latch = token; m_cableNetwork.latchMode = mode; m_cableNetwork.latchControl = control;
			m_cableNetwork.latchClock = clock;
			MutexUnlock(&m_room->mutex); wake(); return;
		}
		if (type == "cable-result") {
			auto words = message["words"].toArray(); uint32_t values[4];
			if (words.size() != 4 || !message["error"].isBool()) { fail(tr("Invalid cable transfer result")); return; }
			for (int i = 0; i < 4; ++i) if (!word(words[i], values[i])) { fail(tr("Invalid cable transfer data")); return; }
			MutexLock(&m_room->mutex);
			m_cableNetwork.reply = token; m_cableNetwork.replyMode = mode;
			memcpy(m_cableNetwork.words, values, sizeof(values)); m_cableNetwork.error = message["error"].toBool();
			MutexUnlock(&m_room->mutex); wake(); return;
		}
		fail(tr("Invalid cable packet")); return;
	}
	if (type == "reset-ok") {
		if (!m_resetsPending) { fail(tr("Unexpected adapter reset response")); return; }
		--m_resetsPending;
		return;
	}
	if (type == "reply") {
		uint32_t token; auto words = message["words"].toArray();
		uint32_t output[GBA_RFU_WORDS];
		if (!word(message["token"], token) || !message["words"].isArray() || words.isEmpty() || words.size() > GBA_RFU_WORDS) { fail(tr("Invalid adapter response")); return; }
		for (int i = 0; i < words.size(); ++i) if (!word(words[i], output[i])) { fail(tr("Invalid adapter response")); return; }
		if ((output[0] & 0xFFFF0000U) != 0x99660000U || ((output[0] >> 8) & 255) + 1 != unsigned(words.size())) { fail(tr("Invalid adapter response length")); return; }
		if (words.size() > 1 && (output[0] & 255) == 0xEE)
			logState(QString("adapter error command=%1 reason=%2").arg(m_pendingCommand, 2, 16, QLatin1Char('0')).arg(output[1]));
		if (token == m_pendingToken && m_pendingAt >= 0) {
			auto elapsed = m_diagnosticClock.elapsed() - m_pendingAt;
			m_rttTotal += elapsed; m_rttMax = qMax(m_rttMax, elapsed); ++m_rttCount;
			m_pendingToken = 0; m_pendingAt = -1;
		} else ++m_replyMismatches;
		MutexLock(&m_room->mutex);
		m_network.replyToken = token; m_network.replySize = unsigned(words.size());
		memcpy(m_network.reply, output, words.size() * sizeof(uint32_t));
		MutexUnlock(&m_room->mutex); wake(); return;
	}
	if (type == "event") {
		uint32_t event;
		if (!word(message["word"], event) || (event != 0x99660027U && event != 0x99660028U && event != 0x99660029U)) { fail(tr("Invalid adapter notification")); return; }
		// TLS preserves ordering: notifications preceding the reset response
		// belong to the old radio session and must not reach the new game.
		if (m_resetsPending) return;
		MutexLock(&m_room->mutex);
		bool full = m_network.eventWrite - m_network.eventRead >= 64;
		if (!full) m_network.events[m_network.eventWrite++ % 64] = event;
		MutexUnlock(&m_room->mutex);
		if (full) fail(tr("Room notifications overflowed; reconnect the games")); return;
	}
	fail(tr("Invalid room packet"));
}
void LegacyOnlineWireless::showDialog(QWidget* parent) {
	auto* dialog = new QDialog(parent); dialog->setAttribute(Qt::WA_DeleteOnClose);
	dialog->setWindowTitle(tr("Private Multiplayer Room"));
	dialog->setObjectName("wirelessRoomDialog");
	auto* layout = new QVBoxLayout(dialog);
	auto* explanation = new QLabel(tr("Connect directly to friends by IP address. Link Cable: up to four players. Wireless Adapter: up to five.\nHost or join before entering the game's multiplayer area. A GBA game can already be running."));
	explanation->setWordWrap(true); layout->addWidget(explanation);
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
	device->setCurrentIndex(m_owner->wireless() ? 1 : 0);
	auto* joinPort = newPort("joinPort"); auto* joinPassword = newPassword("joinPassphrase");
	auto* address = new QLineEdit; address->setObjectName("joinAddress"); address->setPlaceholderText(tr("Friend's IP address or hostname"));
	auto* host = new QPushButton(tr("Host Room")); host->setObjectName("hostRoomButton"); host->setAutoDefault(false);
	auto* join = new QPushButton(tr("Join Room")); join->setObjectName("joinRoomButton"); join->setAutoDefault(false);
	hostForm->addRow(new QLabel(tr("Share your IP address, this port and the passphrase with your friends.")));
	hostForm->addRow(tr("Connection:"), device);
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
	connect(host, &QPushButton::clicked, dialog, [this, hostPort, hostPassword, device]() { hostRoom({}, quint16(hostPort->value()), hostPassword->text(), device->currentData().toBool()); });
	connect(join, &QPushButton::clicked, dialog, [this, address, joinPort, joinPassword]() { connectRoom(address->text(), quint16(joinPort->value()), joinPassword->text()); });
	connect(leaveButton, &QPushButton::clicked, this, &LegacyOnlineWireless::leave);
	auto refresh = [this, status, host, join, leaveButton]() {
		status->setText(m_status);
		bool available = m_owner->canUseOnlineRoom() && !m_connected && !m_socket;
		host->setEnabled(available); join->setEnabled(available);
		leaveButton->setEnabled(m_socket || m_connected || m_host);
	};
	connect(this, &LegacyOnlineWireless::statusChanged, dialog, refresh);
	connect(m_owner, &MultiplayerController::gameAttached, dialog, refresh);
	connect(m_owner, &MultiplayerController::gameDetached, dialog, refresh);
	connect(m_owner, &MultiplayerController::linkModeChanged, dialog, refresh);
	refresh(); dialog->resize(640, dialog->sizeHint().height()); dialog->show();
}
}
