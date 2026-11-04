/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <QObject>
#include <QJsonObject>
#include <memory>

namespace QGBA {
class MultiplayerController;
class OnlineReplica : public QObject {
Q_OBJECT
public:
	OnlineReplica(MultiplayerController*, QObject* parent);
	~OnlineReplica();
	void join(unsigned slot, bool cable, const QString& session, unsigned participants = 2);
	void membership(unsigned count, unsigned epoch);
	void receive(unsigned sender, const QJsonObject&);
	void stop();
	void requestLeave();
	bool verifiedEnding() const;
	void setPartnerRom(const QString&);
	bool running() const;
	QJsonObject diagnostics() const;
signals:
	void packet(const QJsonObject&);
	void status(const QString&);
	void failed(const QString&);
	void finished();
private:
	struct Impl;
	std::unique_ptr<Impl> m;
};
}
