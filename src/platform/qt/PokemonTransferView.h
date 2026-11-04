/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "PokemonTransfer.h"
#include <QDialog>
#include <functional>
#include <memory>
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QTableWidget;
namespace QGBA {
class PokemonTransferView : public QDialog {
  public:
	explicit PokemonTransferView(QWidget *parent = nullptr);
	void setWriteGuard(std::function<bool(const QString &)> guard) { m_writeGuard = std::move(guard); }
	void loadSourcePath(const QString &);
	void loadDestinationPath(const QString &, PokemonTransfer::Game);

  protected:
	void closeEvent(QCloseEvent *) override;

  private:
	void rebuildSource();
	void filterSource();
	void refreshBoxes();
	void invalidate();
	void preview();
	void showPlan();
	void save(bool update);
	PokemonTransfer::Save m_source, m_destination;
	std::unique_ptr<PokemonTransfer::Plan> m_plan;
	std::function<bool(const QString &)> m_writeGuard;
	quint64 m_revision = 0;
	bool m_busy = false;
	QLineEdit *m_sourcePath, *m_destinationPath, *m_search;
	QComboBox *m_game, *m_location, *m_box, *m_nature;
	QSpinBox *m_slot;
	QLabel *m_sourceInfo, *m_destinationInfo, *m_status;
	QTableWidget *m_pokemon, *m_preview;
	QPushButton *m_previewButton, *m_copy, *m_update;
};
} // namespace QGBA
