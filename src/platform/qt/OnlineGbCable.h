/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <QJsonObject>
#include <QObject>
#include <memory>
struct GBSIODriver;
namespace QGBA {
class CoreController;
int runGbCableTest();
// The room owns the cable's single clock arbitration point, matching the
// masterClaimed/pendingSB state in mGBA's local lockstep driver.
class GbCableMedium : public QObject {
	Q_OBJECT
public:
	explicit GbCableMedium(QObject* parent = nullptr)
	    : QObject(parent) { }
	void membership(unsigned);
	bool receive(unsigned, const QJsonObject&);
signals:
	void packet(unsigned target, const QJsonObject&);

private:
	void start(unsigned);
	unsigned m_members = 0, m_next = 0, m_current = 0, m_acks = 0, m_ready = 0, m_master = 0;
	unsigned m_sb[2] = { 255, 255 }, m_sc[2] = { 0, 0 }, m_ids[2] = { 0, 0 }, m_consumed[2] = { 0, 0 },
	         m_period[2] = { 1024, 1024 };
	quint64 m_times[2] = { 0, 0 }, m_ackTimes[2] = { 0, 0 }, m_wireStart = 0, m_wireEnd = 0;
	quint64 m_masterLocalEpoch = 0, m_masterWireEpoch = 0;
	unsigned m_lastMaster = 2;
	bool m_pending[2] = { false, false };
};
// One real GB/CGB and its save per endpoint. Serial data, never foreign ROMs.
class OnlineGbCable : public QObject {
	Q_OBJECT
public:
	static constexpr int WaitPollCycles = 512;
	OnlineGbCable(CoreController*, unsigned seat, const QString& session, QObject*);
	~OnlineGbCable();
	GBSIODriver* driver();
	void receive(const QJsonObject&);
	void membership(unsigned mask);
	void stop();
	QJsonObject diagnostics() const;
	static bool validPacket(const QJsonObject&);
signals:
	void packet(const QJsonObject&);
	void failed(const QString&);

private:
	struct Impl;
	std::unique_ptr<Impl> m;
};
}
