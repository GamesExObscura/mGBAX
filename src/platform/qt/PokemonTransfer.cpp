/* SPDX-License-Identifier: MPL-2.0
 * Offline, owned-buffer save conversion only. No emulation, serial, audio,
 * controller, network, or active-game state is accessed by this module.
 */
#include "PokemonTransfer.h"
#include "PokemonTransferData.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QUuid>
#include <algorithm>
#include <cmath>
#include <stdexcept>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace QGBA {
namespace PokemonTransfer {
namespace {
using namespace PokemonTransferData;
void require(bool ok, const QString &why) {
	if (!ok)
		throw std::runtime_error(why.toUtf8().constData());
}
int u8(const QByteArray &d, int p) { return quint8(d.at(p)); }
quint16 le16(const QByteArray &d, int p) { return u8(d, p) | (u8(d, p + 1) << 8); }
quint32 le32(const QByteArray &d, int p) { return quint32(le16(d, p)) | (quint32(le16(d, p + 2)) << 16); }
int be16(const QByteArray &d, int p) { return (u8(d, p) << 8) | u8(d, p + 1); }
quint32 be24(const QByteArray &d, int p) { return (u8(d, p) << 16) | (u8(d, p + 1) << 8) | u8(d, p + 2); }
void put16(QByteArray &d, int p, quint16 v) {
	d[p] = char(v);
	d[p + 1] = char(v >> 8);
}
void put32(QByteArray &d, int p, quint32 v) {
	put16(d, p, quint16(v));
	put16(d, p + 2, quint16(v >> 16));
}
void putBE(QByteArray &d, int p, int v) {
	d[p] = char(v >> 8);
	d[p + 1] = char(v);
}
quint16 sum16(const QByteArray &d, int p, int n) {
	unsigned sum = 0;
	for (int i = 0; i < n; ++i)
		sum += u8(d, p + i);
	return quint16(sum);
}
quint8 sum8(const QByteArray &d, int p, int n) { return quint8(~sum16(d, p, n)); }
quint16 sectorChecksum(const QByteArray &d, int p, int n) {
	quint32 sum = 0;
	for (int i = 0; i < n; i += 4)
		sum += le32(d, p + i);
	return quint16((sum >> 16) + (sum & 65535));
}
int sectionSize(Game g, int id) {
	if (id == 0)
		return g == Game::Emerald ? 0xf2c : (g == Game::FireRed || g == Game::LeafGreen ? 0xf24 : 0x890);
	if (id == 4)
		return g == Game::Emerald ? 0xf08 : (g == Game::FireRed || g == Game::LeafGreen ? 0xee8 : 0xc40);
	return id == 13 ? 0x7d0 : 0xf80;
}
QByteArray readBytes(const QString &path) {
	QFile f(path);
	require(f.open(QIODevice::ReadOnly), QString("Cannot open %1: %2").arg(path, f.errorString()));
	require(f.size() > 0 && f.size() <= 0x20100,
			"Select a raw cartridge save (.sav), not a save state or ROM.");
	return f.readAll();
}
QString text(const QByteArray &d, bool gb) {
	QString s;
	const auto *map = gb ? gbChars : g3Chars;
	for (char c : d) {
		int n = quint8(c);
		if (n == (gb ? 0x50 : 0xff))
			break;
		if (gb && n == 0x5d) {
			s += "TRAINER";
			continue;
		}
		if (gb && n == 0xf2) {
			s += ".";
			continue;
		}
		require(
			map[n] && (map[n] < 0x3000 || map[n] == 0xe000 || map[n] == 0xe001),
			QString(
				"Unsupported character 0x%1. This tool currently supports English/international Latin names.")
				.arg(n, 2, 16, QChar('0')));
		QChar ch(map[n]);
		if (ch == QChar(0x2019))
			ch = QChar('\'');
		s += ch;
	}
	return s;
}
QByteArray encoded(const QString &s, bool gb, int n) {
	require(s.size() <= n, "A name is too long for the destination generation.");
	QByteArray out(n, char(gb ? 0x50 : 0xff));
	const auto *map = gb ? gbChars : g3Chars;
	for (int i = 0; i < s.size(); ++i) {
		ushort c = s[i].unicode();
		if (c == 0x2019)
			c = '\'';
		int found = -1;
		for (int j = 0; j < 256; ++j) {
			ushort candidate = map[j] == 0x2019 ? ushort('\'') : map[j];
			if (candidate == c && j != (gb ? 0x50 : 0xff)) {
				found = j;
				break;
			}
		}
		require(found >= 0, QString("The destination cannot represent '%1' in this name.").arg(s[i]));
		out[i] = char(found);
	}
	return out;
}
quint32 expAt(int level, int group) {
	qint64 n = level, n2 = n * n, n3 = n2 * n;
	switch (group) {
	case 0:
		return quint32(n3);
	case 1:
		if (n <= 50)
			return quint32(n3 * (100 - n) / 50);
		if (n <= 68)
			return quint32(n3 * (150 - n) / 100);
		if (n <= 98)
			return quint32(n3 * ((1911 - 10 * n) / 3) / 500);
		return quint32(n3 * (160 - n) / 100);
	case 2:
		if (n <= 15)
			return quint32(n3 * ((n + 1) / 3 + 24) / 50);
		if (n <= 36)
			return quint32(n3 * (n + 14) / 50);
		return quint32(n3 * (n / 2 + 32) / 50);
	case 3:
		return quint32(std::max<qint64>(0, 6 * n3 / 5 - 15 * n2 + 100 * n - 140));
	case 4:
		return quint32(4 * n3 / 5);
	case 5:
		return quint32(5 * n3 / 4);
	default:
		return 0;
	}
}
int levelFor(int speciesId, quint32 exp) {
	int level = 1;
	while (level < 100 && exp >= expAt(level + 1, species[speciesId].growth))
		++level;
	return level;
}
int genderFor(int ratio, int value, bool dv) {
	if (ratio == 255)
		return 2;
	if (ratio == 254)
		return 1;
	if (!ratio)
		return 0;
	return value < (dv ? (ratio + 1) / 16 : ratio) ? 1 : 0;
}
bool dvShiny(const std::array<int, 4> &dv) {
	return dv[1] == 10 && dv[2] == 10 && dv[3] == 10 && (dv[0] & 2);
}
int dvForm(const std::array<int, 4> &d) {
	return (((d[0] & 6) << 5) | ((d[1] & 6) << 3) | ((d[2] & 6) << 1) | ((d[3] & 6) >> 1)) / 10;
}
int pidForm(quint32 p) {
	return (((p & 0x3000000) >> 18) | ((p & 0x30000) >> 12) | ((p & 0x300) >> 6) | (p & 3)) % 28;
}
const char *orders[24] = {"GAEM", "GAME", "GEAM", "GEMA", "GMAE", "GMEA", "AGEM", "AGME",
						  "AEGM", "AEMG", "AMGE", "AMEG", "EGAM", "EGMA", "EAGM", "EAMG",
						  "EMGA", "EMAG", "MGAE", "MGEA", "MAGE", "MAEG", "MEGA", "MEAG"};
int blockIndex(char c) { return c == 'G' ? 0 : c == 'A' ? 1 : c == 'E' ? 2 : 3; }
QByteArray secure3(const QByteArray &record) {
	QByteArray out(48, 0);
	quint32 pid = le32(record, 0), key = pid ^ le32(record, 4);
	const char *order = orders[pid % 24];
	for (int j = 0; j < 4; ++j)
		for (int k = 0; k < 12; k += 4)
			put32(out, blockIndex(order[j]) * 12 + k, le32(record, 32 + j * 12 + k) ^ key);
	return out;
}
void validate(Mon &m) {
	require(m.species >= 1 && m.species <= 386, "Invalid or unsupported species number.");
	require(!m.name.isEmpty() && !m.ot.isEmpty(), "The Pokemon or original-trainer name is empty.");
	require(!m.egg, "Eggs must hatch before transferring between generations.");
	for (int move : m.moves)
		require(move >= 0 && move <= (m.generation == 1	  ? 165
									  : m.generation == 2 ? 251
														  : 354),
				"Invalid move number.");
	if (m.species <= 251) {
		require(m.experience >= expAt(1, species[m.species].growth) &&
					m.experience <= expAt(100, species[m.species].growth),
				"Experience is outside the species' valid level range.");
		m.level = levelFor(m.species, m.experience);
	}
	require(m.level >= 1 && m.level <= 100, "Invalid Pokemon level.");
}
Mon oldMon(const QByteArray &rec, const QByteArray &ot, const QByteArray &name, int gen, bool egg) {
	Mon m;
	m.generation = gen;
	m.identity = rec + ot + name;
	m.egg = egg;
	try {
		int raw = u8(rec, 0);
		m.species = gen == 1 ? (raw < int(sizeof(gen1Dex) / sizeof(*gen1Dex)) ? gen1Dex[raw] : 0) : raw;
		require(m.species > 0 && m.species <= 251, "Glitch or invalid species cannot be transferred.");
		m.name = text(name.left(10), true);
		m.ot = text(ot.left(7), true);
		int off = gen == 1 ? 6 : 0;
		m.trainer = be16(rec, 6 + off);
		m.experience = be24(rec, 8 + off);
		m.friendship = gen == 2 ? u8(rec, 27) : species[m.species].friendship;
		m.pokerus = gen == 2 ? u8(rec, 28) : 0;
		m.otGender = gen == 2 ? ((be16(rec, 29) >> 7) & 1) : 0;
		for (int i = 0; i < 4; ++i) {
			m.moves[i] = u8(rec, 2 + off + i);
			m.ppUps[i] = u8(rec, 23 + off + i) >> 6;
		}
		int packed = be16(rec, 21 + off);
		std::array<int, 4> dv{{(packed >> 12) & 15, (packed >> 8) & 15, (packed >> 4) & 15, packed & 15}};
		int hp = ((dv[0] & 1) << 3) | ((dv[1] & 1) << 2) | ((dv[2] & 1) << 1) | (dv[3] & 1);
		m.ivs = {{hp * 2 + 1, dv[0] * 2 + 1, dv[1] * 2 + 1, dv[2] * 2 + 1, dv[3] * 2 + 1, dv[3] * 2 + 1}};
		for (int i = 0; i < 5; ++i)
			m.training[i] = be16(rec, 11 + off + 2 * i);
		m.training[5] = m.training[4];
		m.gender = genderFor(species[m.species].ratio, dv[0], true);
		m.shiny = dvShiny(dv);
		m.form = m.species == 201 ? dvForm(dv) : 0;
		m.nature = int(m.experience % 25);
		validate(m);
	} catch (const std::exception &e) {
		m.error = QString::fromUtf8(e.what());
	}
	return m;
}
QVector<Mon> oldList(const QByteArray &data, int offset, int gen, bool party, const QString &location) {
	QVector<Mon> result;
	int cap = party ? 6 : 20, recordSize = gen == 1 ? (party ? 44 : 33) : (party ? 48 : 32),
		size = cap + 2 + cap * (recordSize + 22);
	require(offset >= 0 && offset + size <= data.size(), "Truncated Pokemon storage list.");
	int count = u8(data, offset);
	if (count == 255 && !party)
		return result;
	require(count <= cap, "Invalid Pokemon storage count.");
	require(u8(data, offset + count + 1) == 255 || (!count && u8(data, offset + 1) == 0),
			"Invalid Pokemon list terminator.");
	for (int i = 0; i < count; ++i) {
		int start = offset + cap + 2;
		bool egg = gen == 2 && u8(data, offset + i + 1) == 253;
		auto m = oldMon(data.mid(start + i * recordSize, recordSize),
						data.mid(start + cap * recordSize + i * 11, 11),
						data.mid(start + cap * (recordSize + 11) + i * 11, 11), gen, egg);
		if (!egg && u8(data, offset + i + 1) != u8(data, start + i * recordSize))
			m.error = "The species list and Pokemon record disagree.";
		m.location = location + QString(" / %1").arg(i + 1);
		result.append(m);
	}
	return result;
}
int oldBoxOffset(const Save &s, int box) {
	int per = s.generation == 1 ? 6 : 7, stride = s.generation == 1 ? 0x462 : 0x450;
	return (box < per ? 0x4000 : 0x6000) + (box % per) * stride;
}
int activeOffset(const Save &s) {
	return s.generation == 1 ? 0x30c0 : s.game == Game::Crystal ? 0x2d10 : 0x2d6c;
}
QByteArray canonicalOldBox(const QByteArray &d, int off, int gen) {
	int size = gen == 1 ? 0x462 : 0x44e;
	QByteArray out = d.mid(off, size);
	if (u8(out, 0) == 255) {
		out.fill(char(0x50));
		out[0] = 0;
		out[1] = char(255);
	}
	return out;
}
Save parseOld(const QByteArray &bytes, Game g) {
	require(bytes.size() >= 0x8000 && bytes.size() <= 0x8100,
			"A GB/GBC raw save must contain 32 KiB of cartridge SRAM.");
	Save s;
	s.bytes = bytes;
	s.game = g;
	s.generation = g == Game::RBY ? 1 : 2;
	s.capacity = 20;
	s.label = gameName(g);
	int party, idx;
	if (g == Game::RBY) {
		require(sum8(bytes, 0x2598, 0x3523 - 0x2598) == u8(bytes, 0x3523),
				"Gen I main-save checksum is invalid (English/international saves only).");
		party = 0x2f2c;
		idx = 0x284c;
		s.initialized = (u8(bytes, idx) & 128) != 0;
	} else {
		int end = g == Game::Crystal ? 0x2b83 : 0x2d69, check = g == Game::Crystal ? 0x2d0d : 0x2d69;
		require(sum16(bytes, 0x2009, end - 0x2009) == le16(bytes, check),
				"Gen II main-save checksum is invalid (English/international saves only).");
		party = g == Game::Crystal ? 0x2865 : 0x288a;
		idx = g == Game::Crystal ? 0x2700 : 0x2724;
	}
	s.currentBox = u8(bytes, idx) & 127;
	int boxes = s.generation == 1 ? 12 : 14;
	require(s.currentBox < boxes, "Invalid current PC box number.");
	// A valid trainer name helps reject unrelated files with coincidental sums.
	require(!text(bytes.mid(g == Game::RBY ? 0x2598 : 0x200b, 7), true).isEmpty(),
			"Invalid trainer name or unsupported save language.");
	s.pokemon = oldList(bytes, party, s.generation, true, "Party");
	for (int box = 0; box < boxes; ++box) {
		Box b;
		b.name = QString("Box %1").arg(box + 1);
		if (s.generation == 2) {
			try {
				QString name = text(bytes.mid((g == Game::Crystal ? 0x2703 : 0x2727) + box * 9, 9), true);
				if (!name.isEmpty())
					b.name = name;
			} catch (const std::exception &) {
				// An unsupported box label does not prevent preserving its contents.
			}
		}
		QString location = QString("Box %1").arg(box + 1);
		if (b.name.compare(location, Qt::CaseInsensitive) != 0)
			location += " (" + b.name + ")";
		int off = oldBoxOffset(s, box);
		QByteArray raw;
		if (s.generation == 1 && box == s.currentBox)
			raw = canonicalOldBox(bytes, activeOffset(s), s.generation);
		else if (s.generation == 1 && !s.initialized) {
			raw = QByteArray(0x462, char(0x50));
			raw[0] = 0;
			raw[1] = char(255);
		} else
			raw = canonicalOldBox(bytes, off, s.generation);
		auto list = oldList(raw, 0, s.generation, false, location);
		b.count = list.size();
		for (int i = 0; i < list.size(); ++i) {
			b.records.append(list[i].identity);
			b.markers.append(u8(raw, i + 1));
		}
		if (s.generation == 2 && box == s.currentBox) {
			auto active = canonicalOldBox(bytes, activeOffset(s), s.generation);
			auto mirror = oldList(active, 0, s.generation, false, location);
			QVector<QByteArray> a;
			QVector<int> marks;
			for (int i = 0; i < mirror.size(); ++i) {
				a.append(mirror[i].identity);
				marks.append(u8(active, i + 1));
			}
			b.mirrorDifferent = a != b.records || marks != b.markers;
			if (b.mirrorDifferent)
				s.warnings << "The active box mirror differs from stored PC data. Stored box data is shown; "
							  "save normally in the game before editing that current box.";
		}
		s.pokemon += list;
		s.boxes.append(b);
	}
	return s;
}
Save parseGba(const QByteArray &bytes, Game g) {
	require((bytes.size() >= 0x20000 && bytes.size() <= 0x20100) ||
				(bytes.size() >= 0x10000 && bytes.size() <= 0x10100),
			"Select a 64 or 128 KiB Gen III raw save.");
	Save s;
	s.bytes = bytes;
	s.game = g;
	s.generation = 3;
	s.capacity = 30;
	s.label = gameName(g);
	bool found = false;
	int journalCount = bytes.size() >= 0x20000 ? 2 : 1, validJournals = 0;
	for (int slot = 0; slot < journalCount; ++slot) {
		std::array<int, 14> sectors;
		sectors.fill(-1);
		bool valid = true;
		quint32 index = 0;
		for (int j = 0; j < 14; ++j) {
			int p = slot * 0xe000 + j * 0x1000;
			int id = le16(bytes, p + 0xff4);
			if (id >= 14 || sectors[id] >= 0 || le32(bytes, p + 0xff8) != 0x08012025) {
				valid = false;
				break;
			}
			sectors[id] = p;
			if (j == 0)
				index = le32(bytes, p + 0xffc);
			else if (index != le32(bytes, p + 0xffc)) {
				valid = false;
				break;
			}
			if (sectorChecksum(bytes, p, sectionSize(g, id)) != le16(bytes, p + 0xff6)) {
				valid = false;
				break;
			}
		}
		if (valid) {
			quint32 marker = le32(bytes, sectors[0] + 0xac);
			bool extra = false;
			for (int p = 0x890; p < 0xf2c; ++p)
				if (u8(bytes, sectors[0] + p)) {
					extra = true;
					break;
				}
			bool frlg = g == Game::FireRed || g == Game::LeafGreen;
			bool family = frlg				   ? marker == 1
						  : g == Game::Emerald ? (marker != 1 && extra)
											   : (marker != 1 && !extra);
			valid = family;
		}
		if (valid)
			++validJournals;
		if (valid && (!found || (index != s.counter && quint32(index - s.counter) < 0x80000000U))) {
			found = true;
			s.counter = index;
			s.active = slot;
			s.sectors = sectors;
		}
	}
	require(found, "No complete, checksum-valid save journal for the selected Gen III game. Check the game "
				   "selection and save normally in-game.");
	if (validJournals < journalCount)
		s.warnings << "Only one valid journal matches this game; the other copy is incomplete, corrupt, or "
					  "belongs to a different game.";
	QByteArray storage, large;
	for (int id = 5; id < 14; ++id)
		storage += bytes.mid(s.sectors[id], sectionSize(g, id));
	for (int id = 1; id < 5; ++id)
		large += bytes.mid(s.sectors[id], 0xf80);
	s.currentBox = u8(storage, 0);
	require(s.currentBox < 14, "Invalid Gen III current box.");
	int countOff = (g == Game::FireRed || g == Game::LeafGreen) ? 0x34 : 0x234, partyOff = countOff + 4;
	int count = int(le32(large, countOff));
	require(count >= 0 && count <= 6, "Invalid Gen III party count.");
	for (int i = 0; i < count; ++i) {
		Mon m = decode3(large.mid(partyOff + 100 * i, 80));
		m.location = QString("Party / %1").arg(i + 1);
		s.pokemon.append(m);
	}
	for (int b = 0; b < 14; ++b) {
		Box box;
		try {
			box.name = text(storage.mid(0x8344 + b * 9, 9), false);
		} catch (...) {
			box.name = QString("Box %1").arg(b + 1);
		}
		if (box.name.isEmpty())
			box.name = QString("Box %1").arg(b + 1);
		for (int i = 0; i < 30; ++i) {
			QByteArray record = storage.mid(4 + 80 * (30 * b + i), 80);
			box.records.append(record);
			if (record == QByteArray(80, 0))
				continue;
			auto m = decode3(record);
			m.location = QString("Box %1 (%2) / %3").arg(b + 1).arg(box.name).arg(i + 1);
			s.pokemon.append(m);
			++box.count;
		}
		s.boxes.append(box);
	}
	return s;
}
quint32 nextRandom(quint32 &s) {
	s ^= s << 13;
	s ^= s >> 17;
	s ^= s << 5;
	return s;
}
std::array<int, 4> reverseDvs(const Mon &m) {
	std::array<int, 4> best{};
	int score = 100000;
	const auto &info = species[m.species];
	std::array<int, 4> original{{m.ivs[1] / 2, m.ivs[2] / 2, m.ivs[3] / 2, (m.ivs[4] + m.ivs[5]) / 4}};
	for (int a = 0; a < 16; ++a)
		for (int d = 0; d < 16; ++d)
			for (int v = 0; v < 16; ++v)
				for (int p = 0; p < 16; ++p) {
					std::array<int, 4> dv{{a, d, v, p}};
					if (genderFor(info.ratio, a, true) != m.gender || dvShiny(dv) != m.shiny ||
						(m.species == 201 && dvForm(dv) != m.form))
						continue;
					int hp = ((a & 1) << 3) | ((d & 1) << 2) | ((v & 1) << 1) | (p & 1),
						q = std::abs(hp - m.ivs[0] / 2);
					for (int j = 0; j < 4; ++j)
						q += 4 * std::abs(dv[j] - original[j]);
					if (q < score) {
						score = q;
						best = dv;
						if (!score)
							return best;
					}
				}
	require(score < 100000, "This shiny/gender/Unown-form combination cannot exist with Gen I/II DVs. It "
							"cannot be transferred while preserving those traits.");
	return best;
}
QByteArray serializeOldBox(const Box &box, int gen) {
	int size = gen == 1 ? 33 : 32;
	require(box.records.size() <= 20, "The destination box is full.");
	QByteArray out(22 + 20 * (size + 22), char(0x50));
	out[0] = char(box.records.size());
	for (int i = 0; i < box.records.size(); ++i) {
		const auto &r = box.records[i];
		require(r.size() == size + 22, "Invalid converted box record.");
		out[1 + i] = char(box.markers.value(i, u8(r, 0)));
		out.replace(22 + i * size, size, r.left(size));
		out.replace(22 + 20 * size + 11 * i, 11, r.mid(size, 11));
		out.replace(22 + 20 * (size + 11) + 11 * i, 11, r.mid(size + 11, 11));
	}
	out[1 + box.records.size()] = char(255);
	return out;
}
void oldChecksums(Save &s, QByteArray &d) {
	if (s.generation == 1) {
		for (int b = 0; b < 2; ++b) {
			int off = b ? 0x6000 : 0x4000;
			for (int j = 0; j < 6; ++j)
				d[off + 6 * 0x462 + 1 + j] = char(sum8(d, off + j * 0x462, 0x462));
			d[off + 6 * 0x462] = char(sum8(d, off, 6 * 0x462));
		}
		d[0x3523] = char(sum8(d, 0x2598, 0x3523 - 0x2598));
	} else {
		int end = s.game == Game::Crystal ? 0x2b83 : 0x2d69;
		quint16 sum = sum16(d, 0x2009, end - 0x2009);
		if (s.game == Game::Crystal) {
			d.replace(0x1209, 0xb7a, d.mid(0x2009, 0xb7a));
			put16(d, 0x2d0d, sum);
			put16(d, 0x1f0d, sum);
		} else {
			d.replace(0x15c7, 0x226, d.mid(0x2009, 0x226));
			d.replace(0x3d69, 0x1aa, d.mid(0x222f, 0x1aa));
			d.replace(0xc6b, 0x47d, d.mid(0x23d9, 0x47d));
			d.replace(0x7e39, 0x34, d.mid(0x2856, 0x34));
			d.replace(0x10e8, 0x4df, d.mid(0x288a, 0x4df));
			put16(d, 0x2d69, sum);
			put16(d, 0x7e6d, sum);
		}
	}
}
void atomicFile(const QString &path, const QByteArray &data) {
	QSaveFile f(path);
	f.setDirectWriteFallback(false);
	require(f.open(QIODevice::WriteOnly), QString("Cannot create %1: %2").arg(path, f.errorString()));
	require(f.write(data) == data.size(), "Could not write the full save.");
	require(f.commit(), QString("Could not commit the save atomically: %1").arg(f.errorString()));
}
} // namespace

QString gameName(Game g) {
	switch (g) {
	case Game::RBY:
		return "Red / Blue / Yellow";
	case Game::GS:
		return "Gold / Silver";
	case Game::Crystal:
		return "Crystal";
	case Game::Ruby:
		return "Ruby";
	case Game::Sapphire:
		return "Sapphire";
	case Game::Emerald:
		return "Emerald";
	case Game::FireRed:
		return "FireRed";
	case Game::LeafGreen:
		return "LeafGreen";
	default:
		return "Auto detect";
	}
}
int generation(Game g) {
	return g == Game::RBY ? 1 : (g == Game::GS || g == Game::Crystal) ? 2 : g == Game::Auto ? 0 : 3;
}
QString speciesName(int n) {
	return n > 0 && n <= 251 ? QString::fromUtf8(species[n].name) : QString("Species %1").arg(n);
}
QStringList natures() {
	return {"Hardy",   "Lonely", "Brave", "Adamant", "Naughty", "Bold",	   "Docile", "Relaxed", "Impish",
			"Lax",	   "Timid",	 "Hasty", "Serious", "Jolly",	"Naive",   "Modest", "Mild",	"Quiet",
			"Bashful", "Rash",	 "Calm",  "Gentle",	 "Sassy",	"Careful", "Quirky"};
}
Mon decode3(const QByteArray &r) {
	Mon m;
	m.generation = 3;
	m.identity = r;
	try {
		require(r.size() == 80, "Truncated Gen III Pokemon.");
		auto data = secure3(r);
		unsigned sum = 0;
		for (int i = 0; i < 48; i += 2)
			sum += le16(data, i);
		require(quint16(sum) == le16(r, 28), "Pokemon checksum is invalid (Bad Egg / corrupt record).");
		require(!(u8(r, 19) & 1), "Bad Egg flag is set.");
		m.species = le16(data, 0);
		require(m.species >= 1 && m.species <= 411, "Empty or invalid species.");
		require(u8(r, 19) & 2, "Pokemon has no species flag.");
		require(u8(r, 18) == 2, "This version supports English Gen III Pokemon names.");
		m.name = text(r.mid(8, 10), false);
		m.ot = text(r.mid(20, 7), false);
		m.personality = le32(r, 0);
		m.trainer = le16(r, 4);
		m.secret = le16(r, 6);
		m.experience = le32(data, 4);
		m.nature = int(m.personality % 25);
		m.friendship = u8(data, 9);
		m.pokerus = u8(data, 36);
		m.otGender = (le16(data, 38) >> 15) & 1;
		quint32 packed = le32(data, 40);
		m.egg = (packed >> 30) & 1;
		for (int i = 0; i < 6; ++i) {
			m.ivs[i] = (packed >> (5 * i)) & 31;
			m.training[i] = u8(data, 24 + i);
		}
		for (int i = 0; i < 4; ++i) {
			m.moves[i] = le16(data, 12 + 2 * i);
			m.ppUps[i] = (u8(data, 8) >> (2 * i)) & 3;
		}
		m.shiny = (m.trainer ^ m.secret ^ quint16(m.personality) ^ quint16(m.personality >> 16)) < 8;
		if (m.species <= 251) {
			m.gender = genderFor(species[m.species].ratio, m.personality & 255, false);
			m.form = m.species == 201 ? pidForm(m.personality) : 0;
		} else
			m.level = 1;
		validate(m);
	} catch (const std::exception &e) {
		m.error = QString::fromUtf8(e.what());
	}
	return m;
}
Save parse(const QByteArray &data, Game hint) {
	if (hint != Game::Auto && generation(hint) < 3)
		return parseOld(data, hint);
	if (data.size() > 0x8100) {
		Save best;
		bool found = false;
		for (Game g : {Game::Ruby, Game::Emerald, Game::FireRed})
			try {
				auto candidate = parseGba(data, g);
				if (!found || (candidate.counter != best.counter &&
							   quint32(candidate.counter - best.counter) < 0x80000000U)) {
					best = candidate;
					found = true;
				}
			} catch (...) {
			}
		require(
			found,
			"No recognized, complete Gen III save journal. Select the matching game and a raw .sav file.");
		if (hint != Game::Auto) {
			auto selected = parseGba(data, hint);
			require(selected.counter == best.counter,
					"The newest valid journal belongs to another game family. Choose the matching "
					"destination game instead of editing an older backup.");
			return selected;
		}
		if (best.game == Game::Ruby)
			best.label = "Ruby / Sapphire";
		if (best.game == Game::FireRed)
			best.label = "FireRed / LeafGreen";
		return best;
	}
	if (hint != Game::Auto)
		return parseGba(data, hint);
	for (Game g : {Game::RBY, Game::Crystal, Game::GS})
		try {
			return parseOld(data, g);
		} catch (...) {
		}
	require(false,
			"No recognized checksum-valid English Gen I/II save. Select a raw .sav file, not a save state.");
	return {};
}
Save read(const QString &path, Game hint) {
	Save s = parse(readBytes(path), hint);
	s.path = QFileInfo(path).absoluteFilePath();
	return s;
}
QByteArray convert(const Mon &source, Game target, int selectedNature) {
	Mon m = source;
	require(m.error.isEmpty(), m.error);
	validate(m);
	int gen = generation(target);
	require((m.generation < 3 && gen == 3) || (m.generation == 3 && gen < 3),
			"Choose Gen I/II to Gen III, or Gen III back to Gen I/II.");
	require(m.species <= (gen == 1 ? 151 : 251),
			"This species does not exist in the destination generation.");
	for (int move : m.moves)
		require(move <= (gen == 1 ? 165 : 251), "A move does not exist in the destination generation. Change "
												"it in the source game before transferring.");
	const auto &info = species[m.species];
	if (gen == 3) {
		int nature = selectedNature < 0 ? int(m.experience % 25) : selectedNature;
		require(nature >= 0 && nature < 25, "Invalid nature.");
		quint16 sid = 0;
		quint32 seed = le32(QCryptographicHash::hash(m.identity, QCryptographicHash::Sha256), 0);
		if (!seed)
			seed = 0x6d676261;
		quint32 pid = 0;
		bool found = false;
		for (unsigned i = 0; i < 2000000; ++i) {
			quint32 low = nextRandom(seed) & 65535, high = nextRandom(seed) & 65535,
					candidate = (high << 16) | low;
			if (candidate % 25 != unsigned(nature) ||
				genderFor(info.ratio, candidate & 255, false) != m.gender ||
				(m.species == 201 && pidForm(candidate) != m.form) ||
				(info.ability2 && info.ability2 != info.ability1 && (candidate & 1)))
				continue;
			pid = candidate;
			found = true;
			break;
		}
		require(found, "Could not construct a personality preserving nature, gender and form.");
		if (m.shiny)
			sid = quint16(m.trainer) ^ quint16(pid) ^ quint16(pid >> 16);
		else if ((m.trainer ^ quint16(pid) ^ quint16(pid >> 16)) < 8)
			sid = 0x8000;
		QByteArray record(80, 0), data(48, 0);
		put32(record, 0, pid);
		put32(record, 4, quint32(m.trainer) | (quint32(sid) << 16));
		record.replace(8, 10, encoded(m.name, false, 10));
		record[18] = 2;
		record[19] = 2;
		record.replace(20, 7, encoded(m.ot, false, 7));
		put16(data, 0, quint16(m.species));
		put32(data, 4, m.experience);
		data[9] = char(m.friendship);
		for (int i = 0; i < 4; ++i) {
			put16(data, 12 + 2 * i, quint16(m.moves[i]));
			data[8] = char(u8(data, 8) | (m.ppUps[i] << (2 * i)));
			data[20 + i] = char(movePP[m.moves[i]] * (5 + m.ppUps[i]) / 5);
		}
		std::array<int, 6> ev{};
		int total = 0;
		for (int i = 0; i < 6; ++i) {
			ev[i] = int(std::sqrt(double(m.training[i])));
			total += ev[i];
		}
		if (total > 510) {
			int assigned = 0;
			std::array<int, 6> rem{};
			for (int i = 0; i < 6; ++i) {
				rem[i] = (ev[i] * 510) % total;
				ev[i] = ev[i] * 510 / total;
				assigned += ev[i];
			}
			while (assigned < 510) {
				int at = int(std::max_element(rem.begin(), rem.end()) - rem.begin());
				++ev[at];
				rem[at] = -1;
				++assigned;
			}
		}
		quint32 iv = 0;
		for (int i = 0; i < 6; ++i) {
			data[24 + i] = char(ev[i]);
			iv |= quint32(m.ivs[i]) << (5 * i);
		}
		put32(data, 40, iv);
		data[36] = char(m.pokerus);
		data[37] = char(254);
		int version = target == Game::Sapphire	? 1
					  : target == Game::Ruby	? 2
					  : target == Game::Emerald ? 3
					  : target == Game::FireRed ? 4
												: 5;
		put16(data, 38, quint16(m.level | (version << 7) | (4 << 11) | (m.otGender << 15)));
		unsigned checksum = 0;
		for (int i = 0; i < 48; i += 2)
			checksum += le16(data, i);
		put16(record, 28, quint16(checksum));
		quint32 key = pid ^ le32(record, 4);
		const char *order = orders[pid % 24];
		for (int j = 0; j < 4; ++j)
			for (int k = 0; k < 12; k += 4)
				put32(record, 32 + 12 * j + k, le32(data, 12 * blockIndex(order[j]) + k) ^ key);
		return record;
	}
	require(m.species != 201 || m.form < 26, "Gen II cannot represent the ! or ? Unown forms.");
	auto dv = reverseDvs(m);
	int hp = ((dv[0] & 1) << 3) | ((dv[1] & 1) << 2) | ((dv[2] & 1) << 1) | (dv[3] & 1);
	int size = gen == 1 ? 33 : 32, off = gen == 1 ? 6 : 0;
	QByteArray record(size, 0);
	int index = m.species;
	if (gen == 1) {
		index = 0;
		for (int i = 1; i < int(sizeof(gen1Dex) / sizeof(*gen1Dex)); ++i)
			if (gen1Dex[i] == m.species) {
				index = i;
				break;
			}
		require(index > 0, "Species has no Gen I index.");
	}
	record[0] = char(index);
	putBE(record, 6 + off, m.trainer);
	record[8 + off] = char(m.experience >> 16);
	record[9 + off] = char(m.experience >> 8);
	record[10 + off] = char(m.experience);
	std::array<int, 5> effort{
		{m.training[0], m.training[1], m.training[2], m.training[3], (m.training[4] + m.training[5]) / 2}};
	for (int i = 0; i < 5; ++i)
		putBE(record, 11 + off + 2 * i, effort[i] * effort[i]);
	putBE(record, 21 + off, (dv[0] << 12) | (dv[1] << 8) | (dv[2] << 4) | dv[3]);
	for (int i = 0; i < 4; ++i) {
		record[2 + off + i] = char(m.moves[i]);
		record[23 + off + i] =
			char((m.ppUps[i] << 6) | std::min(63, int(movePP[m.moves[i]]) * (5 + m.ppUps[i]) / 5));
	}
	if (gen == 1) {
		record[3] = char(m.level);
		record[5] = char(info.type1);
		record[6] = char(info.type2);
		record[7] = char(info.catchRate);
		int maxHp = ((2 * (info.stats[0] + hp) + effort[0] / 4) * m.level) / 100 + m.level + 10;
		putBE(record, 1, maxHp);
	} else {
		record[27] = char(m.friendship);
		record[28] = char(m.pokerus);
		putBE(record, 29, (std::min(63, m.level) << 8) | (m.otGender << 7));
		record[31] = char(m.level);
	}
	// Gen I/II stored Pokemon records are followed by fixed-width OT and name.
	record += encoded(m.ot, true, 7) + QByteArray(4, char(0x50));
	record += encoded(m.name, true, 10) + QByteArray(1, char(0x50));
	return record;
}
Plan prepare(const Save &source, const Save &target, const QVector<int> &indices, int box, int start,
			 int nature) {
	require(!indices.isEmpty(), "Select at least one Pokemon.");
	require(box >= 0 && box < target.boxes.size(), "Select a destination PC box.");
	require(start >= 0 && start < target.capacity, "Select a valid starting slot.");
	require((source.generation < 3 && target.generation == 3) ||
				(source.generation == 3 && target.generation < 3),
			"Transfers must cross between Gen I/II and Gen III.");
	Plan plan;
	plan.source = source;
	plan.destination = target;
	plan.box = box;
	plan.bytes = target.bytes;
	Box updated = target.boxes[box];
	require(!updated.mirrorDifferent, "The current box has conflicting copies. Save normally in-game and "
									  "reload it, or select another box.");
	QVector<int> free;
	if (target.generation == 3) {
		for (int i = start; i < 30; ++i)
			if (updated.records[i] == QByteArray(80, 0))
				free.append(i);
	} else {
		require(start == updated.count,
				"Gen I/II boxes use packed lists. Start at the first free slot shown.");
		for (int i = updated.count; i < 20; ++i)
			free.append(i);
	}
	require(indices.size() <= free.size(), "The selected box does not have enough empty slots from this "
										   "starting position. No Pokemon were written.");
	QVector<int> seen;
	for (int i = 0; i < indices.size(); ++i) {
		int index = indices[i];
		require(index >= 0 && index < source.pokemon.size() && !seen.contains(index),
				"Invalid or duplicate source selection.");
		seen.append(index);
		Entry e;
		e.source = index;
		e.slot = free[i];
		e.record = convert(source.pokemon[index], target.game, nature);
		if (target.generation == 3) {
			updated.records[e.slot] = e.record;
			e.converted = decode3(e.record);
			e.changes = "DVs -> IVs; scaled stat-experience EVs (510 total); restored PP; primary ability; "
						"generated PID/SID and origin; no held item.";
		} else {
			updated.records.append(e.record);
			updated.markers.append(u8(e.record, 0));
			e.converted = oldMon(e.record.left(target.generation == 1 ? 33 : 32),
								 e.record.mid(target.generation == 1 ? 33 : 32, 11), e.record.right(11),
								 target.generation, false);
			e.changes = "IVs -> closest compatible DVs; EVs -> stat experience; nature, abilities, secret ID "
						"and held items do not carry back.";
		}
		require(e.converted.error.isEmpty(), e.converted.error);
		plan.entries.append(e);
	}
	if (target.generation == 3) {
		QByteArray storage;
		for (int id = 5; id < 14; ++id)
			storage += target.bytes.mid(target.sectors[id], sectionSize(target.game, id));
		for (const auto &e : plan.entries)
			storage.replace(4 + 80 * (30 * box + e.slot), 80, e.record);
		int destination = target.bytes.size() >= 0x20000 ? 1 - target.active : target.active;
		for (int pos = 0; pos < 14; ++pos) {
			int original = target.active * 0xe000 + pos * 0x1000, to = destination * 0xe000 + pos * 0x1000;
			QByteArray sector = target.bytes.mid(original, 0x1000);
			int id = le16(sector, 0xff4);
			if (id >= 5)
				sector.replace(0, sectionSize(target.game, id),
							   storage.mid((id - 5) * 0xf80, sectionSize(target.game, id)));
			put32(sector, 0xffc, target.counter + 1);
			put16(sector, 0xff6, sectorChecksum(sector, 0, sectionSize(target.game, id)));
			plan.bytes.replace(to, 0x1000, sector);
		}
	} else {
		if (target.generation == 1 && !target.initialized) {
			for (int i = 0; i < target.boxes.size(); ++i)
				plan.bytes.replace(oldBoxOffset(target, i), 0x462, serializeOldBox(target.boxes[i], 1));
			plan.bytes[0x284c] = char(u8(plan.bytes, 0x284c) | 128);
		}
		QByteArray raw = serializeOldBox(updated, target.generation);
		plan.bytes.replace(oldBoxOffset(target, box), raw.size(), raw);
		if (box == target.currentBox)
			plan.bytes.replace(activeOffset(target), raw.size(), raw);
		Save copy = target;
		oldChecksums(copy, plan.bytes);
	}
	// Re-read the finished journal / checksums before exposing an output file.
	auto checked = parse(plan.bytes, target.game);
	require(checked.boxes[box].count == target.boxes[box].count + indices.size(),
			"Converted save failed its storage verification.");
	return plan;
}
bool samePath(const QString &a, const QString &b) {
	if (a.isEmpty() || b.isEmpty())
		return false;
	QFileInfo x(a), y(b);
	QString ap = x.canonicalFilePath(), bp = y.canonicalFilePath();
	if (ap.isEmpty())
		ap = x.absoluteFilePath();
	if (bp.isEmpty())
		bp = y.absoluteFilePath();
	return ap.compare(bp,
#ifdef Q_OS_WIN
					  Qt::CaseInsensitive
#else
					  Qt::CaseSensitive
#endif
					  ) == 0;
}
QString write(const Plan &plan, const QString &output) {
	require(!plan.source.path.isEmpty() && !plan.destination.path.isEmpty(),
			"The source and destination must be loaded from files.");
	require(!samePath(output, plan.source.path), "The source save cannot be overwritten.");
	require(readBytes(plan.source.path) == plan.source.bytes &&
				readBytes(plan.destination.path) == plan.destination.bytes,
			"An input save changed after loading. Reload both files and preview again.");
#ifdef Q_OS_WIN
	struct Locked {
		HANDLE h = INVALID_HANDLE_VALUE;
		~Locked() {
			if (h != INVALID_HANDLE_VALUE)
				CloseHandle(h);
		}
	} lock;
	if (QFileInfo::exists(output)) {
		lock.h = CreateFileW(reinterpret_cast<LPCWSTR>(output.utf16()), GENERIC_READ,
							 FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
							 FILE_ATTRIBUTE_NORMAL, nullptr);
		require(
			lock.h != INVALID_HANDLE_VALUE,
			"The destination is open in another program. Close the game using this save before updating it.");
	}
#endif
	QString backup;
	if (QFileInfo::exists(output)) {
		QByteArray prior;
#ifdef Q_OS_WIN
		LARGE_INTEGER size;
		require(GetFileSizeEx(lock.h, &size) && size.QuadPart <= 0x20100,
				"Cannot inspect the existing output.");
		prior.resize(int(size.QuadPart));
		DWORD got = 0;
		require(ReadFile(lock.h, prior.data(), DWORD(prior.size()), &got, nullptr) &&
					int(got) == prior.size(),
				"Cannot read the existing output for backup.");
#else
		prior = readBytes(output);
#endif
		if (samePath(output, plan.destination.path))
			require(prior == plan.destination.bytes,
					"The destination changed before it could be locked. Reload it before transferring.");
		backup = output + ".mgbax-backup-" + QDateTime::currentDateTimeUtc().toString("yyyyMMdd-HHmmss-zzz") +
				 "-" + QUuid::createUuid().toString(QUuid::Id128).left(6) + ".sav";
		atomicFile(backup, prior);
	}
#ifdef Q_OS_WIN
	// The closed-game preflight lock must be released before ReplaceFileW can
	// atomically swap the destination. No game-thread or mapped SRAM is edited.
	if (lock.h != INVALID_HANDLE_VALUE) {
		CloseHandle(lock.h);
		lock.h = INVALID_HANDLE_VALUE;
	}
#endif
	atomicFile(output, plan.bytes);
	return backup;
}
} // namespace PokemonTransfer
} // namespace QGBA
