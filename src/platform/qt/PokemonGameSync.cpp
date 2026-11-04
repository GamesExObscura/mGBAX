/* SPDX-License-Identifier: MPL-2.0 */
#include "PokemonGameSync.h"
#include <QCryptographicHash>
#include <QtEndian>
#include <mgba/internal/gba/gba.h>
#include <cstring>
#include <cmath>

namespace QGBA {
struct PokemonGameSync::Profile {
	unsigned id; quint32 crc; const char* code; const char* sha256;
	quint32 sender, standby, untilReady, returnTask;
};
namespace {
constexpr unsigned Rfu = 0x5450, Tasks = 0x5090, MainCallback = 0x30f4;
constexpr quint32 Overworld = 0x080565c9;
quint32 word(const unsigned char* p, unsigned at) { return qFromLittleEndian<quint32>(p + at); }
quint16 half(const unsigned char* p, unsigned at) { return qFromLittleEndian<quint16>(p + at); }
bool integer(QJsonValue v, unsigned maximum) {
	double n = v.toDouble(-1); return v.isDouble() && std::isfinite(n) && n >= 0 && n <= maximum && n == std::floor(n);
}
bool fieldTask(const unsigned char* ram, quint32 callback, bool waitingOnly) {
	for (unsigned i = 0; i < 16; ++i) {
		unsigned at = Tasks + i * 40;
		if (ram[at + 4] && word(ram, at) == callback && (!waitingOnly || half(ram, at + 8) == 1)) return true;
	}
	return false;
}
}
const PokemonGameSync::Profile* PokemonGameSync::profile(GBA* gba) {
	if (!gba || !gba->memory.rom || !gba->memory.iwram) return nullptr;
	if (m_crc == gba->romCrc32) return m_profile;
	m_crc = gba->romCrc32; m_profile = nullptr; m_injected = false;
	// Exact USA/Europe Rev 1 images validated in the gameplay tests. A ROM hack,
	// other revision/language or another game receives no compatibility writes.
	static const Profile profiles[] = {
		{1,0x84ee4776,"BPRE","729041b940afe031302d630fdbe57c0c145f3f7b6d9b8eca5e98678d0ca4d059",0x080f9831,0x080fa401,0x080fa329,0x0807de05},
		{2,0xdaffecec,"BPGE","2f978f635b9593f6ca26ec42481c53a6b39f6cddd894ad5c062c1419fac58825",0x080f9809,0x080fa3d9,0x080fa301,0x0807ddd9},
	};
	const auto* rom = reinterpret_cast<const unsigned char*>(gba->memory.rom);
	if (gba->memory.romSize != 0x1000000 || rom[0xbc] != 1) return nullptr;
	for (const auto& p : profiles) if (p.crc == m_crc && !std::memcmp(rom + 0xac,p.code,4)) {
		auto digest = QCryptographicHash::hash(QByteArray::fromRawData(reinterpret_cast<const char*>(rom),int(gba->memory.romSize)),QCryptographicHash::Sha256).toHex();
		if (digest == p.sha256) m_profile = &p;
		break;
	}
	return m_profile;
}
PokemonFieldSyncState PokemonGameSync::inspect(GBA* gba) {
	PokemonFieldSyncState result; auto* p = profile(gba); if (!p) return result;
	const auto* ram = reinterpret_cast<const unsigned char*>(gba->memory.iwram);
	result.profile = p->id; result.epoch = half(ram,Rfu + 0x100);
	if (ram[Rfu + 0xc] > 1 || ram[Rfu + 0xee] || ram[Rfu + 0xd] < 2 || ram[Rfu + 0xd] > 5) return result;
	result.players = ram[Rfu + 0xd];
	if (word(ram,MainCallback) != Overworld) return result;
	quint32 cb = word(ram,Rfu);
	result.waiting = cb == p->standby && fieldTask(ram,p->returnTask,true);
	result.playing = cb == p->sender && !fieldTask(ram,p->returnTask,false);
	return result;
}
bool PokemonGameSync::needsAssist(const PokemonFieldSyncState& local, const PokemonFieldSyncState& peer) {
	return local.profile >= 1 && local.profile <= 2 && peer.profile >= 1 && peer.profile <= 2 &&
		local.playing && !local.waiting && peer.waiting && !peer.playing && local.players >= 2 &&
		local.players == peer.players && local.epoch == peer.epoch;
}
bool PokemonGameSync::tick(GBA* gba, const std::array<PokemonFieldSyncState,5>& peers, unsigned linkedMask) {
	auto local = inspect(gba); auto* p = m_profile; if (!p || !local.profile) return false;
	auto* ram = reinterpret_cast<unsigned char*>(gba->memory.iwram);
	quint32 cb = word(ram,Rfu);
	if (m_injected) {
		if (local.epoch == quint16(m_epoch + 1)) {
			m_injected = false; ++m_assists;
			if (!cb && word(ram,MainCallback) == Overworld && !fieldTask(ram,p->returnTask,false)) qToLittleEndian(p->sender,ram + Rfu);
			return true;
		}
		if (!linkedMask || local.players < 2 || m_timer.elapsed() > 5000) {
			m_injected = false;
			if ((cb == p->standby || cb == p->untilReady) && word(ram,MainCallback) == Overworld && !fieldTask(ram,p->returnTask,false)) qToLittleEndian(p->sender,ram + Rfu);
			return true;
		}
		return false;
	}
	if (gba->keysActive) return false;
	for (unsigned i = 0; i < 5; ++i) if ((linkedMask & (1U << i)) && needsAssist(local,peers[i])) {
		// Re-enter the game's own stock RFU barrier, which exchanges/validates
		// its epoch normally. Do not synthesize ready flags, counters or packets.
		qToLittleEndian(p->standby,ram + Rfu);
		qToLittleEndian<quint16>(0,ram + Rfu + 0xfe);
		m_injected = true; m_epoch = local.epoch; m_timer.start();
		return true;
	}
	return false;
}
QJsonObject PokemonGameSync::state(GBA* gba) {
	auto s = inspect(gba); if (!s.profile) return {};
	return {{"profile",int(s.profile)},{"epoch",int(s.epoch)},{"players",int(s.players)},{"waiting",s.waiting},{"playing",s.playing}};
}
bool PokemonGameSync::valid(const QJsonObject& o) {
	if (o.isEmpty()) return true;
	if (!integer(o["profile"],2) || o["profile"].toInt()<1 || !integer(o["epoch"],65535) || !integer(o["players"],5) ||
		!o["waiting"].isBool() || !o["playing"].isBool() || (o["waiting"].toBool() && o["playing"].toBool())) return false;
	return (!o["waiting"].toBool() && !o["playing"].toBool()) || o["players"].toInt() >= 2;
}
PokemonFieldSyncState PokemonGameSync::decode(const QJsonObject& o) {
	if (!valid(o) || o.isEmpty()) return {};
	return {unsigned(o["profile"].toInt()),unsigned(o["players"].toInt()),quint16(o["epoch"].toInt()),o["waiting"].toBool(),o["playing"].toBool()};
}
}
