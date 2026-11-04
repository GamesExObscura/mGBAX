/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <QObject>
#include <QJsonObject>
#include <memory>

namespace QGBA {
class MultiplayerController;
class OnlineGbReplica : public QObject {
Q_OBJECT
public:
	OnlineGbReplica(MultiplayerController*, QObject* parent);
	~OnlineGbReplica();
	void join(unsigned slot, bool cable, const QString& session, unsigned participants = 2);
	void membership(unsigned count, unsigned epoch);
	void receive(unsigned sender, const QJsonObject&);
	void stop();
	void requestLeave();
	bool verifiedEnding() const;
	bool running() const;
	QJsonObject diagnostics() const;
signals:
	void packet(const QJsonObject&);
	void status(const QString&);
	void failed(const QString&);
	void finished();
	void willPrepare();
	void serialFallback();
private:
	struct Impl;
	std::unique_ptr<Impl> m;
};
}
