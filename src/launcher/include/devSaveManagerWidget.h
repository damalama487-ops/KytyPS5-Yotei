// Modified 2026-12-20: M00-A/B/C Save Manager UI state hardening (GPL-2.0-only).
#ifndef DEV_SAVE_MANAGER_WIDGET_H
#define DEV_SAVE_MANAGER_WIDGET_H

#ifdef KYTY_LAUNCHER_DEV_PAGE

#include <QString>
#include <QWidget>

class QLabel;
class QLineEdit;
class QPushButton;
class QTreeWidget;

// Internal local-dev Save Manager tab (compiled ONLY when KYTY_LAUNCHER_DEV_PAGE=ON).
// Lets the developer pick any existing save (.zip or folder) from a configurable saves library folder
// (defaulting to the local Yotei-Scene-Saves folder if present) or from _SaveDataProfiles/, load it cleanly
// into _SaveData/PPSA26344 so "Continue" in-game launches that exact save, and restore original saves anytime.
class DevSaveManagerWidget final: public QWidget {
	Q_OBJECT

public:
	explicit DevSaveManagerWidget(const QString& runtime_dir, QWidget* parent = nullptr);
	~DevSaveManagerWidget() override = default;

	void SetRuntimeDir(const QString& runtime_dir);
	void SetEmulatorRunning(bool running);
	void Refresh();

	// Pure path-safety and naming helpers (also unit-testable).
	[[nodiscard]] static bool IsValidProfileName(const QString& name, bool allow_backup_prefix = false);
	[[nodiscard]] static bool IsPathStrictlyInside(const QString& root_dir, const QString& candidate_path);
	[[nodiscard]] static bool PathsOverlap(const QString& path_a, const QString& path_b);

private:
	[[nodiscard]] QString SaveRootDir() const;
	[[nodiscard]] QString SaveGameDir() const;
	[[nodiscard]] QString ProfilesRootDir() const;
	[[nodiscard]] QString OriginalBackupDir() const;
	[[nodiscard]] QString LastBackupDir() const;
	[[nodiscard]] QString SettingsFilePath() const;
	[[nodiscard]] QString EffectiveLibraryDir() const;

	void LoadLibraryDirSetting();
	void SaveLibraryDirSetting(const QString& dir) const;

	void BuildUi();
	void UpdateActionStates();
	void PopulateLibrary();
	void PopulateSlots();

	bool EnsureOriginalBackup(QString* error_out) const;
	bool BackupCurrentSaves(const QString& backup_prefix, QString* error_out) const;
	void BrowseLibraryDir();
	void LoadSelectedSaveForContinue();
	void RestoreOriginalSaves();
	void SnapshotCurrentSaves();
	void ImportZipProfile();
	void LeaveOnlySelectedSlot();

	QString      m_runtime_dir;
	QString      m_library_dir;
	bool         m_emulator_running     = false;
	bool         m_conflict_locked      = false;
	bool         m_has_valid_backup     = false;
	int          m_active_tree_kind     = 0;
	QLineEdit*   m_library_dir_edit     = nullptr;
	QLabel*      m_save_dir_label       = nullptr;
	QLabel*      m_running_notice       = nullptr;
	QLabel*      m_status_label         = nullptr;
	QTreeWidget* m_library_tree         = nullptr;
	QTreeWidget* m_slots_tree           = nullptr;
	QPushButton* m_browse_lib_btn       = nullptr;
	QPushButton* m_open_lib_btn         = nullptr;
	QPushButton* m_refresh_btn          = nullptr;
	QPushButton* m_open_saves_btn       = nullptr;
	QPushButton* m_load_save_btn        = nullptr;
	QPushButton* m_restore_orig_btn     = nullptr;
	QPushButton* m_snapshot_btn         = nullptr;
	QPushButton* m_import_zip_btn       = nullptr;
	QPushButton* m_leave_only_btn       = nullptr;
};

#endif // KYTY_LAUNCHER_DEV_PAGE

#endif // DEV_SAVE_MANAGER_WIDGET_H
