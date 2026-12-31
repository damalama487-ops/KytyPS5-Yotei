#ifndef EXPERIMENTAL_GRAPHICS_WIDGET_H
#define EXPERIMENTAL_GRAPHICS_WIDGET_H

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QSet>
#include <QSize>
#include <QString>
#include <QWidget>

class QCheckBox;
class QComboBox;
class QFrame;
class QLabel;
class QPlainTextEdit;
class QPushButton;
class QTabWidget;
class QToolButton;
class QTreeWidget;
class ConfigurationItem;

class ExperimentalGraphicsWidget final: public QWidget {
	Q_OBJECT

signals:
	void PlanChanged();

public:
	explicit ExperimentalGraphicsWidget(QWidget* parent = nullptr);
	~ExperimentalGraphicsWidget() override = default;

	void Refresh(const ConfigurationItem* item, const QSize& effective_display_output);
	void SetCurrentSubtab(int index);
	void SetFirstSpoilerExpanded(bool expanded);

	[[nodiscard]] static bool IsDirect1440Eligible(const QSize& effective_output);
	[[nodiscard]] static QJsonObject ApplyDirect1440State(const QJsonObject& root,
	                                                      const QJsonObject& mods_catalog,
	                                                      const QSize&       effective_output);
	// Dry-run helpers for --verify-experimental-dry-run
	[[nodiscard]] QStringList SubtabIds() const;
	[[nodiscard]] QString     ControlValueForTest(const QString& control_id) const { return CurrentControlValueString(control_id); }
	[[nodiscard]] bool        ControlEnabledForTest(const QString& control_id) const;
	bool                      SelectControlOptionForTest(const QString& control_id, const QString& option_id);
	bool                      SetToggleForTest(const QString& control_id, bool checked);
	void                      ApplyClothPresetForTest(const QString& preset_id);
	void                      ResetSubtabForTest(const QString& subtab_id) { ResetSubtabToOriginal(subtab_id); }
	void                      ResetGraphicsForTest() { ResetToStock(); }
	void                      ResetAllForTest() { ResetAllExperimentalToStock(); }
	void                      SetSuppressConfirmForTest(bool suppress) { m_suppress_confirm = suppress; }

private:
	struct ControlBinding {
		QString              id;
		QString              type; // "dropdown" or "toggle"
		QString              subtab;
		QString              section;
		QString              mutex_group;
		QString              label;
		QString              description;
		QStringList          toggle_mod_keys;
		QJsonArray           options;
		QComboBox*           combo       = nullptr;
		QCheckBox*           toggle      = nullptr;
		QLabel*              status_note = nullptr;
		QWidget*             row_widget  = nullptr;
	};

	void LoadCatalogs();
	void BuildUi();
	QWidget* BuildGraphicsTab();
	QWidget* BuildCutscenesTab();
	QWidget* BuildDiagnosticsTab();
	QWidget* BuildCatalogSubtab(const QString& subtab_id, bool with_cloth_presets);
	QWidget* BuildControlRow(ControlBinding& binding);
	QWidget* BuildSpoiler(const QString& title, const QString& warning_text, QWidget* content,
	                      bool start_expanded, QToolButton** out_button);

	void ReadPlanFromDisk();
	void ApplyPlanToUi();
	void WriteUiToPlan(const QString& changed_control_id);
	void ApplyProfile(const QString& profile_id);
	void ApplyClothPreset(const QString& preset_id);
	void ResetToStock();
	void ResetSubtabToOriginal(const QString& subtab_id);
	void ResetAllExperimentalToStock();
	void UpdateProfileCombo();
	void UpdateClothPresetCombo();
	void UpdateDependentEnabledStates();
	void UpdateDirect1440Status();
	void UpdateDiagnostics();
	void SetControlsEnabled(bool enabled);
	bool ConfirmGlobalPhysicsOff(const QString& source_label);

	[[nodiscard]] QString ActiveOptionId(const ControlBinding& binding, const QSet<QString>& enabled_keys,
	                                     const QJsonObject& ui_state) const;
	[[nodiscard]] bool    IsToggleChecked(const ControlBinding& binding, const QSet<QString>& enabled_keys,
	                                      const QJsonObject& ui_state) const;
	[[nodiscard]] QJsonObject FindModByKey(const QString& key) const;
	[[nodiscard]] QString     CurrentControlValueString(const QString& control_id) const;
	[[nodiscard]] bool        MatchesProfile(const QJsonObject& profile, const QSet<QString>& enabled_keys,
	                                         const QJsonObject& ui_state) const;
	[[nodiscard]] bool        MatchesClothPreset(const QJsonObject& preset) const;
	[[nodiscard]] bool        IsControlEffectivelyDisabled(const QString& control_id) const;

	QJsonObject m_exp_catalog;
	QJsonObject m_mods_catalog;
	QHash<QString, QJsonObject> m_mods_by_key;
	QSet<QString>               m_managed_keys; // surface=="experimental" plus render1080 sync

	QString    m_title_id;
	QString    m_game_version;
	QSize      m_effective_output;
	bool       m_compatible = false;
	bool       m_loading_ui = false;
	bool       m_suppress_confirm = false;
	QByteArray m_plan_data;
	QJsonObject m_plan_root;

	QLabel*          m_eyebrow            = nullptr;
	QFrame*          m_compat_banner      = nullptr;
	QLabel*          m_compat_label       = nullptr;
	QTabWidget*      m_tabs               = nullptr;
	QComboBox*       m_profile_combo      = nullptr;
	QComboBox*       m_cloth_preset_combo = nullptr;
	QPushButton*     m_reset_button       = nullptr;
	QPushButton*     m_cloth_reset_button = nullptr;
	QPushButton*     m_fabric_reset_button = nullptr;
	QPushButton*     m_particles_reset_button = nullptr;
	QPushButton*     m_diag_reset_btn     = nullptr;
	QPushButton*     m_copy_summary_button   = nullptr;
	QToolButton*     m_graphics_spoiler   = nullptr;
	QFrame*          m_cloth_zero_banner  = nullptr;
	QWidget*         m_warnings_host      = nullptr;
	QPlainTextEdit*  m_effect_summary       = nullptr;
	QLabel*          m_status_label       = nullptr;

	QList<ControlBinding> m_controls;
	QHash<QString, int>   m_control_index;
	QHash<QString, QString> m_prev_dropdown_values;
};

#endif // EXPERIMENTAL_GRAPHICS_WIDGET_H
