/* SPDX-License-Identifier: MPL-2.0 */
#include "../PokemonTransfer.h"
#include "../PokemonTransferView.h"
#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QThread>
#include <iostream>
#include <stdexcept>
using namespace QGBA;
using namespace QGBA::PokemonTransfer;
namespace {
int checks = 0;
void check(bool b, const char *text) {
	++checks;
	if (!b)
		throw std::runtime_error(text);
}
void p16(QByteArray &d, int p, unsigned n) {
	d[p] = char(n);
	d[p + 1] = char(n >> 8);
}
void p32(QByteArray &d, int p, quint32 n) {
	p16(d, p, n);
	p16(d, p + 2, n >> 16);
}
unsigned l16(const QByteArray &d, int p) { return quint8(d[p]) | (quint8(d[p + 1]) << 8); }
quint32 l32(const QByteArray &d, int p) { return l16(d, p) | (quint32(l16(d, p + 2)) << 16); }
unsigned sum(const QByteArray &d, int p, int end) {
	unsigned n = 0;
	while (p < end)
		n += quint8(d[p++]);
	return n;
}
void file(const QString &p, const QByteArray &d) {
	QFile f(p);
	check(f.open(QIODevice::WriteOnly), "fixture open");
	check(f.write(d) == d.size(), "fixture write");
}
bool rejects(std::function<void()> f) {
	try {
		f();
		return false;
	} catch (const std::exception &) {
		return true;
	}
}
void waitPreview(PokemonTransferView *view) {
	QElapsedTimer timer;
	timer.start();
	auto *button = view->findChild<QPushButton *>("transferPreviewButton");
	while (!button->isEnabled() && timer.elapsed() < 5000) {
		QApplication::processEvents();
		QThread::msleep(1);
	}
	check(timer.elapsed() < 5000, "asynchronous preview finishes");
}
QByteArray oldSave(Game g) {
	QByteArray d(0x8000, 0);
	bool red = g == Game::RBY, crystal = g == Game::Crystal;
	int trainer = red ? 0x2598 : 0x200b;
	d[trainer] = char(0x80);
	d[trainer + 1] = char(0x50);
	int off = red ? 0x2f2c : crystal ? 0x2865 : 0x288a, size = red ? 44 : 48, start = off + 8;
	d[off] = 1;
	d[off + 1] = char(red ? 21 : 151);
	d[off + 2] = char(255);
	d[start] = d[off + 1];
	int delta = red ? 6 : 0;
	d[start + 2 + delta] = 33;
	d[start + 6 + delta] = 0x12;
	d[start + 7 + delta] = 0x34;
	d[start + 8 + delta] = 1;
	d[start + 9 + delta] = char(0xe8);
	d[start + 10 + delta] = 0x48;
	d[start + 21 + delta] = char(0xaa);
	d[start + 22 + delta] = char(0xaa);
	if (!red) {
		d[start + 27] = 70;
		d[start + 31] = 50;
	}
	for (int i = 0; i < 6; ++i) {
		int ot = start + 6 * size + 11 * i, name = ot + 66;
		d[ot] = char(0x80);
		d[ot + 1] = char(0x50);
		d[name] = char(0x8c);
		d[name + 1] = char(0x84);
		d[name + 2] = char(0x96);
		d[name + 3] = char(0x50);
	}
	if (red)
		d[0x3523] = char(~sum(d, 0x2598, 0x3523));
	else {
		unsigned n = sum(d, 0x2009, crystal ? 0x2b83 : 0x2d69);
		p16(d, crystal ? 0x2d0d : 0x2d69, n);
		p16(d, crystal ? 0x1f0d : 0x7e6d, n);
	}
	return d;
}
int chunk(Game g, int id) {
	if (id == 0)
		return g == Game::Emerald ? 0xf2c : g == Game::FireRed || g == Game::LeafGreen ? 0xf24 : 0x890;
	if (id == 4)
		return g == Game::Emerald ? 0xf08 : g == Game::FireRed || g == Game::LeafGreen ? 0xee8 : 0xc40;
	return id == 13 ? 0x7d0 : 0xf80;
}
QByteArray gbaSave(Game g) {
	QByteArray d(0x20000, 0);
	for (int slot = 0; slot < 2; ++slot)
		for (int physical = 0; physical < 14; ++physical) {
			int id = (physical + 3) % 14, p = slot * 0xe000 + physical * 0x1000;
			p16(d, p + 0xff4, id);
			p32(d, p + 0xff8, 0x08012025);
			p32(d, p + 0xffc, slot ? 9 : 10);
			if (id == 0) {
				if (g == Game::Emerald) {
					p32(d, p + 0xac, 0x12345678);
					d[p + 0x890] = 1;
				} else if (g == Game::FireRed || g == Game::LeafGreen)
					p32(d, p + 0xac, 1);
			}
			quint32 n = 0;
			for (int k = 0; k < chunk(g, id); k += 4)
				n += l32(d, p + k);
			p16(d, p + 0xff6, (n >> 16) + (n & 65535));
		}
	return d;
}
QJsonObject monJson(const Mon &m) {
	QJsonArray iv, eff, moves;
	for (int n : m.ivs)
		iv.append(n);
	for (int n : m.training)
		eff.append(n);
	for (int n : m.moves)
		moves.append(n);
	return {{"species", m.species},
			{"name", m.name},
			{"location", m.location},
			{"trainer", m.trainer},
			{"secret", m.secret},
			{"ot", m.ot},
			{"level", m.level},
			{"experience", double(m.experience)},
			{"gender", m.gender},
			{"shiny", m.shiny},
			{"form", m.form},
			{"nature", m.nature},
			{"pid", double(m.personality)},
			{"ivs", iv},
			{"training", eff},
			{"moves", moves},
			{"error", m.error}};
}
QJsonObject inspect(const Save &s) {
	QJsonArray rows, boxes;
	for (const auto &m : s.pokemon)
		rows.append(monJson(m));
	for (const auto &b : s.boxes)
		boxes.append(QJsonObject{{"name", b.name}, {"count", b.count}});
	return {{"generation", s.generation},	{"game", int(s.game)},	  {"label", s.label},
			{"currentBox", s.currentBox},	{"capacity", s.capacity}, {"activeJournal", s.active},
			{"counter", double(s.counter)}, {"pokemon", rows},		  {"boxes", boxes}};
}
QJsonObject selfTest(const QString &output) {
	QTemporaryDir dir(QDir(QCoreApplication::applicationDirPath()).filePath("pokemon-transfer-test-XXXXXX"));
	check(dir.isValid(), "temporary directory");
	Mon baseline;
	for (Game old : {Game::RBY, Game::GS, Game::Crystal}) {
		auto source = parse(oldSave(old), old);
		check(source.pokemon.size() == 1, "old save party parsed");
		check(source.pokemon[0].error.isEmpty(), "old fixture valid");
		baseline = source.pokemon[0];
		check(baseline.species == 151 && baseline.trainer == 0x1234 && baseline.shiny,
			  "Gen I internal index / DV shininess");
		for (Game dest : {Game::Ruby, Game::Sapphire, Game::Emerald, Game::FireRed, Game::LeafGreen}) {
			auto target = parse(gbaSave(dest), dest);
			auto plan = prepare(source, target, {0}, 1, 19, 7);
			auto loaded = parse(plan.bytes, dest);
			check(loaded.boxes[1].count == 1 && loaded.active == 1 && loaded.counter == 11,
				  "new journal / cross-sector box record");
			check(plan.bytes.left(0xe000) == target.bytes.left(0xe000), "previous journal untouched");
			check(plan.bytes.mid(0x1c000) == target.bytes.mid(0x1c000), "extra game sectors untouched");
			auto mon = decode3(loaded.boxes[1].records[19]);
			check(mon.error.isEmpty() && mon.species == 151 && mon.shiny && mon.nature == 7 &&
					  mon.trainer == baseline.trainer && mon.name == baseline.name && mon.ot == baseline.ot,
				  "Gen III conversion preserves identity");
			int ev = 0;
			for (int v : mon.training)
				ev += v;
			check(ev <= 510, "EV total cap");
			Save backwards = loaded;
			backwards.pokemon = {mon};
			auto roundTrip = prepare(backwards, source, {0}, 0, 0);
			auto back = parse(roundTrip.bytes, old);
			check(back.boxes[0].count == 1, "reverse box import and checksum");
			check(back.pokemon.last().species == 151 && back.pokemon.last().shiny &&
					  back.pokemon.last().trainer == baseline.trainer,
				  "reverse identity");
			auto occupied = loaded;
			auto skipped = prepare(source, occupied, {0}, 1, 19);
			check(skipped.entries[0].slot == 20 &&
					  parse(skipped.bytes, dest).boxes[1].records[19] == loaded.boxes[1].records[19],
				  "skip occupied slot without overwriting");
			for (auto &r : occupied.boxes[1].records)
				r = plan.entries[0].record;
			occupied.boxes[1].count = 30;
			check(rejects([&]() { prepare(source, occupied, {0}, 1, 0); }), "full box rejected atomically");
		}
	}
	for (int nature = 0; nature < 25; ++nature) {
		auto r = convert(baseline, Game::Emerald, nature);
		auto m = decode3(r);
		check(m.error.isEmpty() && m.nature == nature && m.shiny, "all natures / shiny PID constraints");
	}

	for (int form : {8, 21})
		for (int tid : {0, 1, 0x1234, 65535})
			for (int nature = 0; nature < 25; ++nature) {
				auto unown = baseline;
				unown.species = 201;
				unown.form = form;
				unown.gender = 2;
				unown.trainer = tid;
				auto m = decode3(convert(unown, Game::Emerald, nature));
				check(m.error.isEmpty() && m.shiny && m.form == form && m.nature == nature &&
						  m.trainer == tid,
					  "shiny Unown I/V, all natures and trainer IDs preserve form");
			}
	for (Game g : {Game::GS, Game::Crystal}) {
		auto data = oldSave(g);
		int name = g == Game::Crystal ? 0x2703 : 0x2727;
		data.replace(name, 9, QByteArray::fromHex("8b888d8a5080808080"));
		int end = g == Game::Crystal ? 0x2b83 : 0x2d69;
		p16(data, g == Game::Crystal ? 0x2d0d : 0x2d69, sum(data, 0x2009, end));
		auto target = parse(data, g);
		check(target.boxes[0].name == "LINK", "custom Gen II box name decoded");
		auto source = parse(gbaSave(Game::FireRed), Game::FireRed);
		source.pokemon = {decode3(convert(baseline, Game::FireRed))};
		auto plan = prepare(source, target, {0}, 0, 0);
		check(plan.bytes.mid(name, 9) == data.mid(name, 9) && parse(plan.bytes, g).boxes[0].name == "LINK",
			  "custom box name preserved on update");
	}

	{
		auto named = baseline;
		named.name = "FARFETCH'D";
		auto converted = decode3(convert(named, Game::FireRed));
		check(converted.error.isEmpty() && converted.name == named.name, "apostrophe names encode correctly");
		check(!convert(converted, Game::Crystal).isEmpty(), "apostrophe names also convert back");
	}
	auto incompatible = decode3(convert(baseline, Game::Ruby));
	incompatible.species = 252;
	check(rejects([&]() { convert(incompatible, Game::Crystal); }), "new species blocked");
	incompatible.species = 151;
	incompatible.moves[0] = 200;
	check(rejects([&]() { convert(incompatible, Game::RBY); }), "new move blocked for Gen I");
	incompatible.moves[0] = 33;
	incompatible.egg = true;
	check(rejects([&]() { convert(incompatible, Game::GS); }), "egg blocked");
	auto bad = oldSave(Game::Crystal);
	bad[0x2010] ^= 1;
	check(rejects([&]() { parse(bad, Game::Crystal); }), "source checksum corruption rejected");
	{
		auto source = parse(oldSave(Game::GS), Game::GS);
		auto bytes = gbaSave(Game::Emerald);
		for (int i = 0; i < 28; ++i)
			p32(bytes, i * 0x1000 + 0xffc, i < 14 ? 0xffffffffU : 0xfffffffeU);
		auto target = parse(bytes, Game::Emerald);
		auto wrapped = prepare(source, target, {0}, 0, 0);
		check(parse(wrapped.bytes, Game::Emerald).counter == 0, "journal counter wrap chooses the new save");
	}
	{
		auto mixed = gbaSave(Game::Ruby);
		auto newer = gbaSave(Game::Emerald);
		for (int i = 0; i < 14; ++i)
			p32(newer, 0xe000 + i * 0x1000 + 0xffc, 11);
		mixed.replace(0xe000, 0xe000, newer.mid(0xe000, 0xe000));
		check(parse(mixed).game == Game::Emerald,
			  "auto detection uses newest complete journal across families");
		check(rejects([&]() { parse(mixed, Game::Ruby); }),
			  "explicit wrong family cannot edit an older backup");
	}
	{
		auto eggData = oldSave(Game::GS);
		QByteArray raw(0x44e, char(0x50));
		raw[0] = 1;
		raw[1] = char(253);
		raw[2] = char(255);
		QByteArray mon(32, 0);
		mon[0] = char(175);
		raw.replace(22, 32, mon);
		raw[662] = char(0x80);
		raw[663] = char(0x50);
		raw[882] = char(0x84);
		raw[883] = char(0x50);
		eggData.replace(0x4000, 0x44e, raw);
		eggData.replace(0x2d6c, 0x44e, raw);
		auto target = parse(eggData, Game::GS);
		auto source = parse(gbaSave(Game::FireRed), Game::FireRed);
		source.pokemon = {decode3(convert(baseline, Game::FireRed))};
		auto appended = prepare(source, target, {0}, 0, 1);
		auto result = parse(appended.bytes, Game::GS);
		check(result.boxes[0].markers[0] == 253 && result.boxes[0].records[0] == target.boxes[0].records[0],
			  "existing boxed egg marker and data preserved");
	}
	auto srcPath = dir.path() + "/source.sav", dstPath = dir.path() + "/destination.sav",
		 copyPath = dir.path() + "/copy.sav";
	file(srcPath, oldSave(Game::GS));
	file(dstPath, gbaSave(Game::FireRed));
	auto src = read(srcPath), dst = read(dstPath, Game::FireRed);
	auto plan = prepare(src, dst, {0}, 0, 0);
	check(write(plan, copyPath).isEmpty(), "new copy needs no backup");
	check(read(copyPath, Game::FireRed).boxes[0].count == 1, "new copy readable");
	check(read(dstPath, Game::FireRed).boxes[0].count == 0, "copy preserves original");
	check(rejects([&]() { write(plan, srcPath); }), "source overwrite forbidden");
#ifdef Q_OS_WIN
	{
		QFile live(dstPath);
		check(live.open(QIODevice::ReadWrite), "live save fixture");
		check(rejects([&]() { write(plan, dstPath); }), "open writable save must be closed before update");
	}
#endif
	auto backup = write(plan, dstPath);
	check(!backup.isEmpty() && read(backup, Game::FireRed).boxes[0].count == 0,
		  "in-place update makes exact previous backup");
	check(read(dstPath, Game::FireRed).boxes[0].count == 1, "in-place update committed");
	check(rejects([&]() { write(plan, copyPath); }), "changed destination snapshot rejected");
	auto *ui = new PokemonTransferView;
	ui->loadSourcePath(srcPath);
	ui->loadDestinationPath(backup, Game::FireRed);
	check(ui->windowTitle() == "Pokemon Gen I-III Transfer Tool", "short tool title");
	check(ui->findChild<QLineEdit *>("transferSourcePath")->text() == "source.sav",
		  "source shows filename only");
	check(ui->findChild<QLineEdit *>("transferSourcePath")->toolTip() ==
			  QFileInfo(srcPath).absoluteFilePath(),
		  "full source path available in tooltip");

	ui->findChild<QTableWidget *>("transferSourceTable")->item(0, 0)->setCheckState(Qt::Checked);
	ui->findChild<QPushButton *>("transferPreviewButton")->click();
	waitPreview(ui);
	check(ui->findChild<QTableWidget *>("transferPreviewTable")->rowCount() == 1,
		  "UI preview uses converter");
	check(ui->findChild<QPushButton *>("transferUpdateSave")->isEnabled(),
		  "UI permits update after valid preview");

	ui->findChild<QPushButton *>("transferUpdateSave")->click();
	waitPreview(ui);
	check(read(backup, Game::FireRed).boxes[0].count == 1, "UI update commits asynchronous save");
	ui->findChild<QTableWidget *>("transferSourceTable")->item(0, 0)->setCheckState(Qt::Checked);
	ui->findChild<QPushButton *>("transferPreviewButton")->click();
	ui->findChild<QTableWidget *>("transferSourceTable")->item(0, 0)->setCheckState(Qt::Unchecked);
	waitPreview(ui);
	check(ui->findChild<QTableWidget *>("transferPreviewTable")->rowCount() == 0 &&
			  !ui->findChild<QPushButton *>("transferUpdateSave")->isEnabled(),
		  "changed selection discards stale preview");
	ui->findChild<QTableWidget *>("transferSourceTable")->item(0, 0)->setCheckState(Qt::Checked);
	ui->findChild<QPushButton *>("transferPreviewButton")->click();
	waitPreview(ui);
	ui->show();
	QApplication::processEvents();
	if (!output.isEmpty())
		ui->grab().save(output + "/pokemon-transfer-ui.png");
	ui->close();
	QApplication::processEvents();
	return {{"passed", true}, {"checks", checks}};
}
} // namespace
int main(int argc, char **argv) {
	QApplication app(argc, argv);
	app.setFont(QFont("Segoe UI", 9));
	QStringList args = app.arguments();
	QJsonObject report;
	try {
		QString mode = args.value(1);
		if (mode == "--inspect") {
			auto s = read(args.value(2), argc > 3 ? Game(args.value(3).toInt()) : Game::Auto);
			report = inspect(s);
			report["passed"] = true;
		} else if (mode == "--transfer") {
			QFile f(args.value(2));
			check(f.open(QIODevice::ReadOnly), "configuration open");
			auto c = QJsonDocument::fromJson(f.readAll()).object();
			auto src = read(c["source"].toString());
			auto dst = read(c["destination"].toString(), Game(c["game"].toInt()));
			QVector<int> indices;
			if (c.contains("indices")) {
				for (auto i : c["indices"].toArray())
					indices.append(i.toInt());
			} else {
				for (auto id : c["species"].toArray()) {
					int found = -1;
					for (int i = 0; i < src.pokemon.size(); ++i)
						if (src.pokemon[i].species == id.toInt() && src.pokemon[i].error.isEmpty() &&
							!indices.contains(i)) {
							found = i;
							break;
						}
					check(found >= 0, "requested species exists in source");
					indices.append(found);
				}
			}
			int box = c["box"].toInt(),
				start = c.contains("start") ? c["start"].toInt() : dst.boxes[box].count;
			auto plan = prepare(src, dst, indices, box, start, c["nature"].toInt(-1));
			QString backup = write(plan, c["output"].toString());
			report = inspect(read(c["output"].toString(), dst.game));
			report["passed"] = true;
			report["backup"] = backup;
			if (c.contains("uiSnapshot")) {
				auto *view = new PokemonTransferView;
				view->loadSourcePath(src.path);
				view->loadDestinationPath(dst.path, dst.game);
				view->findChild<QComboBox *>("transferDestinationBox")->setCurrentIndex(box);
				view->findChild<QSpinBox *>("transferStartingSlot")->setValue(start + 1);
				auto *table = view->findChild<QTableWidget *>("transferSourceTable");
				for (int index : indices)
					table->item(index, 0)->setCheckState(Qt::Checked);
				view->findChild<QPushButton *>("transferPreviewButton")->click();
				waitPreview(view);
				view->show();
				app.processEvents();
				view->grab().save(c["uiSnapshot"].toString());
				report["uiPreviewRows"] = view->findChild<QTableWidget *>("transferPreviewTable")->rowCount();
				view->close();
				app.processEvents();
			}
		} else
			report = selfTest(args.value(2));
	} catch (const std::exception &e) {
		report = {{"passed", false}, {"checks", checks}, {"error", QString::fromUtf8(e.what())}};
	}
	std::cout << QJsonDocument(report).toJson(QJsonDocument::Indented).constData() << std::flush;
	return report["passed"].toBool() ? 0 : 1;
}
