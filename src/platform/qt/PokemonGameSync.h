/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <QJsonObject>
#include <QElapsedTimer>
#include <QtGlobal>
#include <array>
#include <atomic>
struct GBA;
namespace QGBA {
struct PokemonFieldSyncState {
	unsigned profile = 0, players = 0;
	quint16 epoch = 0;
	bool waiting = false, playing = false;
};
// Online Pokemon compatibility for the stock post-battle field barrier. Never
// constructed by solo/local/replicated play; ROM files and saves are untouched.
class PokemonGameSync {
public:
	PokemonFieldSyncState inspect(GBA*);
	bool tick(GBA*, const std::array<PokemonFieldSyncState, 5>&, unsigned linkedMask);
	QJsonObject state(GBA*);
	static bool valid(const QJsonObject&);
	static PokemonFieldSyncState decode(const QJsonObject&);
	static bool needsAssist(const PokemonFieldSyncState&, const PokemonFieldSyncState&);
	unsigned assists() const { return m_assists.load(); }
private:
	struct Profile;
	const Profile* profile(GBA*);
	const Profile* m_profile = nullptr;
	quint32 m_crc = 0;
	bool m_injected = false;
	quint16 m_epoch = 0;
	std::atomic<unsigned> m_assists{0};
	QElapsedTimer m_timer;
};
}
