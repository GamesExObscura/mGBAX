/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <QObject>
#include <QJsonObject>
#include <QVector>
#include <memory>
struct GBASIODriver;
namespace QGBA {
class CoreController;
// One local adapter; remote entries describe radios, never emulated consoles.
class PokemonRadio : public QObject {
Q_OBJECT
public:
	PokemonRadio(unsigned slot, const QString& session, QObject* parent, CoreController* controller=nullptr);
	~PokemonRadio();
	GBASIODriver* driver();
	void receive(unsigned sender, const QJsonObject&);
	void membership(unsigned mask);
	void stop();
	QJsonObject diagnostics() const;
	static bool validPacket(const QJsonObject&);
	// Private diagnostic entry points, also using the unchanged RFU command parser.
	QVector<uint32_t> diagnosticCommand(unsigned command, const QVector<uint32_t>& args = {});
	void diagnosticPump();
signals:
	void packet(const QJsonObject&);
	void failed(const QString&);
private:
	struct Impl;
	std::unique_ptr<Impl> m;
};
int runPokemonRadioTest();
}
