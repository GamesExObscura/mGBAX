/* SPDX-License-Identifier: MPL-2.0 */
#include "PokemonTransferView.h"
#include <QAbstractItemView>
#include <QApplication>
#include <QCloseEvent>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QScreen>
#include <QSpinBox>
#include <QSplitter>
#include <QTableWidget>
#include <QThread>
#include <QVBoxLayout>

namespace QGBA {
using namespace PokemonTransfer;
static QString shown(QString text) {
	return text.replace(QChar(0xe000), "[PK]").replace(QChar(0xe001), "[MN]");
}
PokemonTransferView::PokemonTransferView(QWidget *parent) : QDialog(parent) {
	setAttribute(Qt::WA_DeleteOnClose);
	setWindowTitle(tr("Pokemon Gen I-III Transfer Tool"));
	setWindowIcon(QApplication::windowIcon());
	setObjectName("pokemonTransferDialog");
	auto *outer = new QVBoxLayout(this);
	auto *intro = new QLabel(tr("Choose Pokemon from a save, preview their conversion, then update the "
								"destination save or save a copy. The source is kept."));
	intro->setWordWrap(true);
	outer->addWidget(intro);
	auto *files = new QGroupBox(tr("Save files"));
	auto *grid = new QGridLayout(files);
	m_sourcePath = new QLineEdit;
	m_sourcePath->setObjectName("transferSourcePath");
	m_sourcePath->setReadOnly(true);
	m_sourcePath->setPlaceholderText(tr("Red, Blue, Yellow, Gold, Silver, Crystal, or a Gen III save"));
	m_destinationPath = new QLineEdit;
	m_destinationPath->setObjectName("transferDestinationPath");
	m_destinationPath->setReadOnly(true);
	auto *openSource = new QPushButton(tr("Browse..."));
	auto *openDestination = new QPushButton(tr("Browse..."));
	m_game = new QComboBox;
	m_game->setObjectName("transferDestinationGame");
	for (Game g : {Game::RBY, Game::GS, Game::Crystal, Game::Ruby, Game::Sapphire, Game::Emerald,
				   Game::FireRed, Game::LeafGreen})
		m_game->addItem(gameName(g), int(g));
	m_game->setCurrentIndex(6);
	m_sourceInfo = new QLabel(tr("Load a checksum-valid, raw .sav file. English saves are supported."));
	m_sourceInfo->setWordWrap(true);
	m_destinationInfo =
		new QLabel(tr("Choose the exact destination game. Save in-game before loading its file."));
	m_destinationInfo->setWordWrap(true);
	grid->addWidget(new QLabel(tr("Source")), 0, 0);
	grid->addWidget(m_sourcePath, 0, 1);
	grid->addWidget(openSource, 0, 2);
	grid->addWidget(m_sourceInfo, 1, 1, 1, 2);
	grid->addWidget(new QLabel(tr("Destination")), 2, 0);
	grid->addWidget(m_destinationPath, 2, 1);
	grid->addWidget(openDestination, 2, 2);
	grid->addWidget(new QLabel(tr("Game")), 3, 0);
	grid->addWidget(m_game, 3, 1);
	grid->addWidget(m_destinationInfo, 4, 1, 1, 2);
	grid->setColumnStretch(1, 1);
	outer->addWidget(files);
	auto *filters = new QHBoxLayout;
	m_location = new QComboBox;
	m_location->setObjectName("transferSourceLocation");
	m_location->addItem(tr("All locations"));
	m_search = new QLineEdit;
	m_search->setPlaceholderText(tr("Search Pokemon, nickname or trainer"));
	auto *select = new QPushButton(tr("Select visible"));
	auto *clear = new QPushButton(tr("Clear selection"));
	filters->addWidget(m_location);
	filters->addWidget(m_search, 1);
	filters->addWidget(select);
	filters->addWidget(clear);
	outer->addLayout(filters);
	auto *splitter = new QSplitter(Qt::Vertical);
	m_pokemon = new QTableWidget(0, 8);
	m_pokemon->setObjectName("transferSourceTable");
	m_pokemon->setHorizontalHeaderLabels({tr("Transfer"), tr("Location"), tr("Pokemon / nickname"),
										  tr("Level"), tr("Trainer"), tr("Gender"), tr("Shiny"),
										  tr("Status")});
	m_preview = new QTableWidget(0, 5);
	m_preview->setObjectName("transferPreviewTable");
	m_preview->setHorizontalHeaderLabels(
		{tr("Pokemon"), tr("Destination"), tr("Level"), tr("Nature"), tr("Conversion")});
	for (auto *table : {m_pokemon, m_preview}) {
		table->setEditTriggers(QAbstractItemView::NoEditTriggers);
		table->setSelectionBehavior(QAbstractItemView::SelectRows);
		table->setAlternatingRowColors(true);
		table->verticalHeader()->hide();
		table->horizontalHeader()->setStretchLastSection(true);
		table->setWordWrap(false);
		splitter->addWidget(table);
	}
	splitter->setStretchFactor(0, 3);
	splitter->setStretchFactor(1, 1);
	outer->addWidget(splitter, 1);
	auto *controls = new QHBoxLayout;
	m_box = new QComboBox;
	m_box->setObjectName("transferDestinationBox");
	m_slot = new QSpinBox;
	m_slot->setObjectName("transferStartingSlot");
	m_slot->setRange(1, 30);
	m_nature = new QComboBox;
	m_nature->setObjectName("transferNature");
	m_nature->addItem(tr("Automatic (experience % 25)"), -1);
	for (const auto &name : natures())
		m_nature->addItem(name, m_nature->count() - 1);
	m_previewButton = new QPushButton(tr("Preview transfer"));
	m_previewButton->setObjectName("transferPreviewButton");
	controls->addWidget(new QLabel(tr("Box")));
	controls->addWidget(m_box, 1);
	controls->addWidget(new QLabel(tr("Start slot")));
	controls->addWidget(m_slot);
	controls->addWidget(new QLabel(tr("New Gen III nature")));
	controls->addWidget(m_nature);
	controls->addWidget(m_previewButton);
	outer->addLayout(controls);
	m_status = new QLabel(
		tr("Gen III: DVs become IVs; stat experience becomes EVs scaled to 510 total. PID, secret ID, "
		   "primary ability and in-game-trade origin are assigned. Reverse: closest compatible DVs and stat "
		   "experience; nature and abilities are discarded. Held items/mail are not copied. This is a custom "
		   "transfer; no progress or Pokedex flags are unlocked."));
	m_status->setWordWrap(true);
	m_status->setObjectName("transferStatus");
	outer->addWidget(m_status);
	auto *actions = new QHBoxLayout;
	auto *note =
		new QLabel(tr("Updating requires the destination game to be closed. An automatic backup is kept."));
	note->setWordWrap(true);
	actions->addWidget(note, 1);
	m_copy = new QPushButton(tr("Save a copy..."));
	m_copy->setObjectName("transferSaveCopy");
	m_update = new QPushButton(tr("Update destination save"));
	m_update->setObjectName("transferUpdateSave");
	auto *close = new QPushButton(tr("Close"));
	actions->addWidget(m_copy);
	actions->addWidget(m_update);
	actions->addWidget(close);
	outer->addLayout(actions);
	connect(close, &QPushButton::clicked, this, &QDialog::close);
	connect(openSource, &QPushButton::clicked, this, [this]() {
		QString path = QFileDialog::getOpenFileName(this, tr("Select source Pokemon save"), QString(),
													tr("Raw save files (*.sav *.srm *.dat);;All files (*)"));
		if (!path.isEmpty())
			loadSourcePath(path);
	});
	connect(openDestination, &QPushButton::clicked, this, [this]() {
		QString path = QFileDialog::getOpenFileName(this, tr("Select destination Pokemon save"), QString(),
													tr("Raw save files (*.sav *.srm *.dat);;All files (*)"));
		if (!path.isEmpty())
			loadDestinationPath(path, Game(m_game->currentData().toInt()));
	});
	connect(m_game, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
		QString path = m_destinationPath->property("savePath").toString();
		if (!path.isEmpty())
			loadDestinationPath(path, Game(m_game->currentData().toInt()));
	});
	connect(m_search, &QLineEdit::textChanged, this, [this]() { filterSource(); });
	connect(m_location, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
			[this]() { filterSource(); });
	connect(select, &QPushButton::clicked, this, [this]() {
		for (int r = 0; r < m_pokemon->rowCount(); ++r)
			if (!m_pokemon->isRowHidden(r) && (m_pokemon->item(r, 0)->flags() & Qt::ItemIsEnabled))
				m_pokemon->item(r, 0)->setCheckState(Qt::Checked);
	});
	connect(clear, &QPushButton::clicked, this, [this]() {
		for (int r = 0; r < m_pokemon->rowCount(); ++r)
			m_pokemon->item(r, 0)->setCheckState(Qt::Unchecked);
	});
	connect(m_pokemon, &QTableWidget::itemChanged, this, [this](QTableWidgetItem *) { invalidate(); });
	connect(m_box, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
		if (m_box->currentIndex() >= 0) {
			const auto &b = m_destination.boxes[m_box->currentIndex()];
			int first = b.count;
			if (m_destination.generation == 3) {
				first = 0;
				while (first < 30 && b.records[first] != QByteArray(80, 0))
					++first;
			}
			m_slot->setMaximum(m_destination.capacity);
			m_slot->setValue(std::min(first + 1, m_destination.capacity));
			m_slot->setEnabled(m_destination.generation == 3);
		}
		invalidate();
	});
	connect(m_slot, QOverload<int>::of(&QSpinBox::valueChanged), this, [this]() { invalidate(); });
	connect(m_nature, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() { invalidate(); });
	connect(m_previewButton, &QPushButton::clicked, this, [this]() { preview(); });
	connect(m_copy, &QPushButton::clicked, this, [this]() { save(false); });
	connect(m_update, &QPushButton::clicked, this, [this]() { save(true); });
	invalidate();
	auto available = QApplication::primaryScreen()->availableGeometry().size();
	resize(std::min(1120, available.width() - 30), std::min(760, available.height() - 50));
	setMinimumSize(760, 560);
}
void PokemonTransferView::closeEvent(QCloseEvent *event) {
	if (m_busy) {
		event->ignore();
		return;
	}
	QDialog::closeEvent(event);
}
void PokemonTransferView::invalidate() {
	++m_revision;
	m_plan.reset();
	m_preview->setRowCount(0);
	m_copy->setEnabled(false);
	m_update->setEnabled(false);
	m_previewButton->setEnabled(!m_busy && !m_source.boxes.isEmpty() && !m_destination.boxes.isEmpty());
}
void PokemonTransferView::loadSourcePath(const QString &path) {
	m_source = {};
	m_sourcePath->setText(QFileInfo(path).fileName());
	m_sourcePath->setToolTip(QFileInfo(path).absoluteFilePath());
	invalidate();
	try {
		m_source = read(path);
		m_sourceInfo->setText(m_source.label);
		m_sourceInfo->setToolTip(m_source.warnings.join("\n"));
		if (!m_source.warnings.isEmpty())
			m_status->setText(m_source.warnings.join(" "));
	} catch (const std::exception &e) {
		m_sourceInfo->setText(QString::fromUtf8(e.what()));
	}
	rebuildSource();
	invalidate();
}
void PokemonTransferView::loadDestinationPath(const QString &path, Game game) {
	m_destination = {};
	m_destinationPath->setText(QFileInfo(path).fileName());
	m_destinationPath->setToolTip(QFileInfo(path).absoluteFilePath());
	m_destinationPath->setProperty("savePath", path);
	invalidate();
	m_game->blockSignals(true);
	m_game->setCurrentIndex(m_game->findData(int(game)));
	m_game->blockSignals(false);
	try {
		m_destination = read(path, game);
		m_destinationInfo->setText(tr("%1 | %2 PC boxes. Existing Pokemon are never overwritten.")
									   .arg(m_destination.label)
									   .arg(m_destination.boxes.size()) +
								   " " + m_destination.warnings.join(" "));
	} catch (const std::exception &e) {
		m_destinationInfo->setText(QString::fromUtf8(e.what()));
	}
	refreshBoxes();
	invalidate();
}
void PokemonTransferView::rebuildSource() {
	m_pokemon->blockSignals(true);
	m_pokemon->setRowCount(m_source.pokemon.size());
	m_location->blockSignals(true);
	m_location->clear();
	m_location->addItem(tr("All locations"));
	for (int row = 0; row < m_source.pokemon.size(); ++row) {
		const auto &m = m_source.pokemon[row];
		QString loc = m.location.section(" / ", 0, 0);
		if (m_location->findText(loc) < 0)
			m_location->addItem(loc);
		auto *check = new QTableWidgetItem;
		check->setFlags(Qt::ItemIsEnabled | Qt::ItemIsUserCheckable | Qt::ItemIsSelectable);
		check->setCheckState(Qt::Unchecked);
		if (!m.error.isEmpty())
			check->setFlags(Qt::ItemIsSelectable);
		m_pokemon->setItem(row, 0, check);
		QStringList values{m.location,
						   speciesName(m.species) + " / " + shown(m.name),
						   QString::number(m.level),
						   shown(m.ot) + QString(" (%1)").arg(m.trainer),
						   m.gender == 2 ? tr("None")
						   : m.gender	 ? tr("Female")
										 : tr("Male"),
						   m.shiny ? tr("Yes") : tr("No"),
						   m.error.isEmpty() ? tr("Ready for preview") : m.error};
		for (int col = 0; col < values.size(); ++col) {
			auto *cell = new QTableWidgetItem(values[col]);
			cell->setToolTip(values[col]);
			if (!m.error.isEmpty())
				cell->setForeground(QColor(170, 45, 45));
			m_pokemon->setItem(row, col + 1, cell);
		}
	}
	m_pokemon->resizeColumnsToContents();
	m_pokemon->setColumnWidth(7, 230);
	m_location->blockSignals(false);
	m_pokemon->blockSignals(false);
	filterSource();
}
void PokemonTransferView::filterSource() {
	QString query = m_search->text().trimmed();
	for (int row = 0; row < m_source.pokemon.size(); ++row) {
		const auto &m = m_source.pokemon[row];
		bool show =
			(m_location->currentIndex() == 0 ||
			 m.location.section(" / ", 0, 0) == m_location->currentText()) &&
			(query.isEmpty() || (m.name + " " + speciesName(m.species) + " " + m.ot + " " + m.location)
									.contains(query, Qt::CaseInsensitive));
		m_pokemon->setRowHidden(row, !show);
	}
}
void PokemonTransferView::refreshBoxes() {
	m_box->blockSignals(true);
	m_box->clear();
	for (int i = 0; i < m_destination.boxes.size(); ++i) {
		const auto &b = m_destination.boxes[i];
		QString name = b.name.compare(QString("Box %1").arg(i + 1), Qt::CaseInsensitive) == 0
						   ? tr("Box %1").arg(i + 1)
						   : tr("%1 (Box %2)").arg(shown(b.name)).arg(i + 1);
		m_box->addItem(tr("%1 - %2 / %3").arg(name).arg(b.count).arg(m_destination.capacity));
	}
	m_box->setToolTip(
		tr("PC boxes are shared across all Pokemon Centers. Names come from the destination save."));
	m_box->blockSignals(false);
	if (m_box->count()) {
		m_box->setCurrentIndex(-1);
		m_box->setCurrentIndex(m_destination.currentBox);
	}
	m_nature->setEnabled(m_destination.generation == 3);
}
void PokemonTransferView::preview() {
	if (m_busy)
		return;
	invalidate();
	QVector<int> selected;
	for (int row = 0; row < m_pokemon->rowCount(); ++row)
		if (m_pokemon->item(row, 0)->checkState() == Qt::Checked)
			selected.append(row);
	struct Result {
		std::unique_ptr<Plan> plan;
		QString error;
	};
	auto result = std::make_shared<Result>();
	auto source = m_source, destination = m_destination;
	int box = m_box->currentIndex(), slot = m_slot->value() - 1, nature = m_nature->currentData().toInt();
	quint64 revision = m_revision;
	m_busy = true;
	m_previewButton->setEnabled(false);
	m_status->setText(tr("Preparing transfer preview..."));
	auto *worker = QThread::create([result, source, destination, selected, box, slot, nature]() {
		try {
			result->plan.reset(new Plan(prepare(source, destination, selected, box, slot, nature)));
		} catch (const std::exception &e) {
			result->error = QString::fromUtf8(e.what());
		}
	});
	connect(worker, &QThread::finished, this, [this, result, revision]() {
		m_busy = false;
		if (revision != m_revision) {
			invalidate();
			m_status->setText(tr("Selection changed. Preview the transfer again."));
			return;
		}
		m_previewButton->setEnabled(true);
		if (!result->error.isEmpty()) {
			m_status->setText(result->error);
			return;
		}
		m_plan = std::move(result->plan);
		showPlan();
	});
	connect(worker, &QThread::finished, worker, &QObject::deleteLater);
	worker->start();
}
void PokemonTransferView::showPlan() {
	m_preview->setRowCount(m_plan->entries.size());
	for (int row = 0; row < m_plan->entries.size(); ++row) {
		const auto &e = m_plan->entries[row];
		QStringList fields{shown(e.converted.name),
						   tr("%1 / slot %2").arg(m_box->currentText().section(" - ", 0, 0)).arg(e.slot + 1),
						   QString::number(e.converted.level),
						   m_destination.generation == 3 ? natures()[e.converted.nature] : tr("Not stored"),
						   e.changes};
		for (int c = 0; c < fields.size(); ++c) {
			auto *cell = new QTableWidgetItem(fields[c]);
			cell->setToolTip(fields[c]);
			m_preview->setItem(row, c, cell);
		}
	}
	m_preview->resizeColumnsToContents();
	m_preview->setColumnWidth(4, 360);
	m_status->setText(tr("Preview ready: %1 Pokemon. Nothing has been written. Shininess, gender, form, "
						 "names, original trainer and experience are preserved where representable. Held "
						 "items/mail are not copied. No Pokedex or progress flags are changed.")
						  .arg(m_plan->entries.size()));
	m_copy->setEnabled(true);
	m_update->setEnabled(true);
}
void PokemonTransferView::save(bool update) {
	if (!m_plan || m_busy)
		return;
	QString path = m_destination.path;
	if (!update) {
		QFileInfo info(path);
		path = QFileDialog::getSaveFileName(
			this, tr("Save transferred copy"),
			info.absolutePath() + "/" + info.completeBaseName() + ".transferred.sav", tr("Raw save (*.sav)"));
		if (path.isEmpty())
			return;
	}
	if (m_writeGuard && !m_writeGuard(path)) {
		m_status->setText(tr("Close the game using this destination save before updating it. You can save a "
							 "separate copy while the game is running."));
		return;
	}
	struct Result {
		QString backup, error;
	};
	auto result = std::make_shared<Result>();
	auto snapshot = std::make_shared<Plan>(*m_plan);
	m_busy = true;
	m_copy->setEnabled(false);
	m_update->setEnabled(false);
	m_previewButton->setEnabled(false);
	m_status->setText(tr("Saving transfer and backup..."));
	setEnabled(false);
	auto *worker = QThread::create([result, snapshot, path]() {
		try {
			result->backup = write(*snapshot, path);
		} catch (const std::exception &e) {
			result->error = QString::fromUtf8(e.what());
		}
	});
	connect(worker, &QThread::finished, this, [this, result, snapshot, path]() {
		setEnabled(true);
		m_busy = false;
		if (!result->error.isEmpty()) {
			invalidate();
			m_status->setText(result->error);
			return;
		}
		if (samePath(path, m_destination.path))
			loadDestinationPath(path, m_destination.game);
		else
			invalidate();
		m_status->setText(tr("Saved %1 Pokemon to %2. %3 Reopen the destination game; exported copies can be "
							 "loaded with File > Save games > Load alternative save game.")
							  .arg(snapshot->entries.size())
							  .arg(path)
							  .arg(result->backup.isEmpty() ? tr("Original saves unchanged.")
															: tr("Backup: %1.").arg(result->backup)));
	});
	connect(worker, &QThread::finished, worker, &QObject::deleteLater);
	worker->start();
}
} // namespace QGBA
