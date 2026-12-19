#ifndef LAUNCHER_INCLUDE_INPUT_MAPPING_DIALOG_H_
#define LAUNCHER_INCLUDE_INPUT_MAPPING_DIALOG_H_

#include <QDialog>
#include <QStringList>
#include <QWidget>

class QPushButton;
class QComboBox;
class QDoubleSpinBox;
class QSpinBox;
class QTreeWidget;
class QTreeWidgetItem;

class InputMappingWidget final: public QWidget {
	Q_OBJECT

public:
	explicit InputMappingWidget(const QStringList& mapping, QWidget* parent = nullptr);

	void               SetMapping(const QStringList& mapping);
	[[nodiscard]] QStringList Mapping() const;

signals:
	void MappingChanged(const QStringList& mapping);

private:
	void LoadMapping(const QStringList& mapping);
	void EmitChanged();
	void ChangeBinding(bool gamepad);
	void ClearBinding();
	void RestoreDefaults();
	void SetBinding(QTreeWidgetItem* item, int column, const QString& binding);
	void UpdateButtons();

	QTreeWidget*    m_bindings        = nullptr;
	QPushButton*    m_change_button   = nullptr;
	QPushButton*    m_pad_button      = nullptr;
	QPushButton*    m_clear_button    = nullptr;
	QComboBox*      m_touchpad_source = nullptr;
	QDoubleSpinBox* m_sensitivity     = nullptr;
	QSpinBox*       m_rumble_floor    = nullptr;
	bool            m_custom_bindings = false;
	bool            m_pad_changed     = false;
	bool            m_loading         = false;
	QStringList     m_pad_mapping;
	QStringList     m_other_mapping;
};

class InputMappingDialog final: public QDialog {
public:
	explicit InputMappingDialog(const QStringList& mapping, QWidget* parent = nullptr);

	[[nodiscard]] QStringList Mapping() const;

private:
	InputMappingWidget* m_widget = nullptr;
};

#endif /* LAUNCHER_INCLUDE_INPUT_MAPPING_DIALOG_H_ */
