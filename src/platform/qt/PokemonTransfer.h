/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <QByteArray>
#include <QStringList>
#include <QVector>
#include <array>

namespace QGBA {
namespace PokemonTransfer {
enum class Game { Auto, RBY, GS, Crystal, Ruby, Sapphire, Emerald, FireRed, LeafGreen };
struct Mon {
	int generation = 0, species = 0, level = 0, trainer = 0, secret = 0, friendship = 70, pokerus = 0,
		otGender = 0;
	int gender = 2, form = 0, nature = 0;
	quint32 experience = 0, personality = 0;
	bool shiny = false, egg = false;
	QString name, ot, location, error;
	std::array<int, 4> moves{}, ppUps{};
	std::array<int, 6> ivs{}, training{};
	QByteArray identity;
};
struct Box {
	QString name;
	QVector<QByteArray> records;
	QVector<int> markers;
	int count = 0;
	bool mirrorDifferent = false;
};
struct Save {
	Game game = Game::Auto;
	int generation = 0, currentBox = 0, capacity = 0, active = 0;
	quint32 counter = 0;
	bool initialized = true;
	QString path, label;
	QStringList warnings;
	QByteArray bytes;
	std::array<int, 14> sectors{};
	QVector<Mon> pokemon;
	QVector<Box> boxes;
};
struct Entry {
	int source = 0, slot = 0;
	QByteArray record;
	Mon converted;
	QString changes;
};
struct Plan {
	Save source, destination;
	int box = 0;
	QVector<Entry> entries;
	QByteArray bytes;
};
QString gameName(Game);
int generation(Game);
QString speciesName(int);
QStringList natures();
Save read(const QString &, Game hint = Game::Auto);
Save parse(const QByteArray &, Game hint = Game::Auto);
Mon decode3(const QByteArray &);
QByteArray convert(const Mon &, Game, int nature = -1);
Plan prepare(const Save &, const Save &, const QVector<int> &indices, int box, int firstSlot,
			 int nature = -1);
QString write(const Plan &, const QString &outputPath); // atomic write; returns backup path, if any
bool samePath(const QString &, const QString &);
} // namespace PokemonTransfer
} // namespace QGBA
