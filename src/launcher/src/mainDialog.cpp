// Modified 2026-12-20: DLFAIL public DLSS gate + MOD migration + READY save_ok guard (GPL-2.0-only).
#include "mainDialog.h"

#include "bugReport.h"
#include "cheatFile.h"
#include "configuration.h"
#include "configurationItem.h"
#include "configurationListWidget.h"
#include "controllerLightbar.h"
#include "experimentalGraphicsWidget.h"
#include "forkInfo.h"
#include "gameContent.h"
#include "gameTileView.h"
#include "hostInfo.h"
#include "inputMappingDialog.h"
#include "launcherTheme.h"
#include "launcherWidgets.h"
#include "updateChecker.h"
#ifdef KYTY_LAUNCHER_DEV_PAGE
#include "devSaveManagerWidget.h"
#endif

#include <QAbstractSpinBox>
#include <QApplication>
#include <QButtonGroup>
#include <QBoxLayout>
#include <QFrame>
#include <QJsonObject>
#include <QJsonDocument>
#include <QJsonArray>
#include <QSet>
#include <utility>
#include <QByteArray>
#include <QCheckBox>
#include <QColor>
#include <QLineEdit>
#include <QSlider>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialog>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QHoverEvent>
#include <QIODevice>
#include <QImage>
#include <QLabel>
#include <QTabWidget>
#include <QPlainTextEdit>
#include <QLocale>
#include <QMap>
#include <QMessageBox>
#include <QObject>
#include <QPainter>
#include <QPixmap>
#include <QPointer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QRegularExpression>
#include <QScreen>
#include <QSettings>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStringList>
#include <QStyle>
#include <QTreeWidget>
#include <QTextStream>
#include <QTemporaryDir>
#include <QUrl>
#include <QVariant>
#include <QtConcurrentRun>
#include <QtCore>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <optional>

#include "common/systemInfo.h"
#include "ui_main_dialog.h"

#if defined(_WIN32)
#include <windows.h> // IWYU pragma: keep
#endif

// IWYU pragma: no_include <minwindef.h>
// IWYU pragma: no_include <processthreadsapi.h>
// IWYU pragma: no_include <winbase.h>

class QWidget;

#if defined(_WIN32)
constexpr char EMULATOR_EXE[] = "kyty_emulator.exe";
#else
constexpr char EMULATOR_EXE[] = "kyty_emulator";
#endif

#if defined(_WIN32)
constexpr char CMD_EXE[] = "cmd.exe";
#elif defined(__linux__)
constexpr char KYTY_BASH_FILE[] = "kyty_run.sh";
#endif
#if defined(_WIN32)
constexpr DWORD CMD_X_CHARS = 175;
constexpr DWORD CMD_Y_CHARS = 1000;
#endif
constexpr char SETTINGS_MAIN_DIALOG[]        = "MainDialog";
constexpr char SETTINGS_MAIN_LAST_GEOMETRY[] = "geometry";
constexpr char SETTINGS_CHECK_UPDATES[]       = "check_updates_on_startup";
constexpr char SETTINGS_PRECOMPILE_THREADS[]  = "precompile_threads";
constexpr char SETTINGS_PRECOMPILE_ON_START[] = "precompile_on_start";
// "<compiled> <all>" per title id, from the last precompile's PRECOMPILE_* lines (Play checks: % precompiled).
constexpr char SETTINGS_PRECOMPILE_PROGRESS[] = "PrecompileProgress";
// One log per game run (the emulator's stderr, after a header with the command line), next to the emulator.
constexpr char LOG_DIR[]       = "_Logs";
constexpr char LOG_PREFIX[]    = "kyty-";

namespace {

#if defined(_WIN32)
struct SavedDisplayMode {
	bool     active = false;
	wchar_t  device[CCHDEVICENAME] {};
	DEVMODEW orig {};
};

SavedDisplayMode g_saved_display;

void RestoreSavedDisplayMode() {
	if (!g_saved_display.active) {
		return;
	}
	g_saved_display.active = false;
	const wchar_t* dev     = g_saved_display.device[0] != L'\0' ? g_saved_display.device : nullptr;
	(void)ChangeDisplaySettingsExW(dev, nullptr, nullptr, 0, nullptr);
	DEVMODEW cur {};
	cur.dmSize = sizeof(cur);
	if (EnumDisplaySettingsW(dev, ENUM_CURRENT_SETTINGS, &cur)) {
		const auto orig_hz = static_cast<long long>(g_saved_display.orig.dmDisplayFrequency);
		const auto cur_hz  = static_cast<long long>(cur.dmDisplayFrequency);
		if (cur.dmPelsWidth != g_saved_display.orig.dmPelsWidth ||
		    cur.dmPelsHeight != g_saved_display.orig.dmPelsHeight || std::llabs(cur_hz - orig_hz) > 1) {
			DEVMODEW restore = g_saved_display.orig;
			restore.dmFields &= (DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFLAGS | DM_DISPLAYFREQUENCY);
			(void)ChangeDisplaySettingsExW(dev, &restore, nullptr, CDS_FULLSCREEN, nullptr);
		}
	}
}

void SwitchDisplayModeForGame(QWidget* parent_window, const Configuration& info) {
	if (!info.fullscreen_enabled || info.screen_resolution == Configuration::Resolution::Auto) {
		return;
	}
	DWORD target_w = 0;
	DWORD target_h = 0;
	switch (info.screen_resolution) {
		case Configuration::Resolution::R1280X720:
			target_w = 1280;
			target_h = 720;
			break;
		case Configuration::Resolution::R1920X1080:
			target_w = 1920;
			target_h = 1080;
			break;
		case Configuration::Resolution::R2560X1440:
			target_w = 2560;
			target_h = 1440;
			break;
		case Configuration::Resolution::R3840X2160:
			target_w = 3840;
			target_h = 2160;
			break;
		case Configuration::Resolution::Auto:
		default: return;
	}

	wchar_t        device_buf[CCHDEVICENAME] {};
	const wchar_t* dev = nullptr;
	if (parent_window != nullptr) {
		const HMONITOR mon = MonitorFromWindow(reinterpret_cast<HWND>(parent_window->winId()),
		                                       MONITOR_DEFAULTTONEAREST);
		MONITORINFOEXW mi {};
		mi.cbSize = sizeof(mi);
		if (mon != nullptr && GetMonitorInfoW(mon, &mi)) {
			wcsncpy_s(device_buf, mi.szDevice, _TRUNCATE);
			dev = device_buf;
		}
	}

	DEVMODEW orig {};
	orig.dmSize = sizeof(orig);
	if (!EnumDisplaySettingsW(dev, ENUM_CURRENT_SETTINGS, &orig)) {
		return;
	}
	if (orig.dmPelsWidth == target_w && orig.dmPelsHeight == target_h) {
		return;
	}

	DEVMODEW chosen {};
	bool     found      = false;
	bool     found_ge60 = false;
	long long best_diff = 0;
	for (DWORD i = 0;; ++i) {
		DEVMODEW cand {};
		cand.dmSize = sizeof(cand);
		if (!EnumDisplaySettingsW(dev, i, &cand)) {
			break;
		}
		if (cand.dmPelsWidth != target_w || cand.dmPelsHeight != target_h ||
		    cand.dmBitsPerPel != orig.dmBitsPerPel ||
		    cand.dmDisplayOrientation != orig.dmDisplayOrientation ||
		    cand.dmDisplayFlags != orig.dmDisplayFlags) {
			continue;
		}
		if (cand.dmDisplayFrequency == orig.dmDisplayFrequency) {
			chosen = cand;
			found  = true;
			break;
		}
		const long long diff = std::llabs(static_cast<long long>(cand.dmDisplayFrequency) -
		                                  static_cast<long long>(orig.dmDisplayFrequency));
		if (!found) {
			chosen     = cand;
			found      = true;
			found_ge60 = cand.dmDisplayFrequency >= 60;
			best_diff  = diff;
		} else if (diff <= 1 && best_diff > 1) {
			chosen     = cand;
			found_ge60 = cand.dmDisplayFrequency >= 60;
			best_diff  = diff;
		} else if (best_diff > 1) {
			const bool cand_ge60 = cand.dmDisplayFrequency >= 60;
			if (cand_ge60 && (!found_ge60 || diff < best_diff ||
			                  (diff == best_diff && cand.dmDisplayFrequency > chosen.dmDisplayFrequency))) {
				chosen     = cand;
				found_ge60 = true;
				best_diff  = diff;
			} else if (!found_ge60 && cand.dmDisplayFrequency > chosen.dmDisplayFrequency) {
				chosen    = cand;
				best_diff = diff;
			}
		}
	}
	if (!found) {
		return;
	}
	chosen.dmFields &= (DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFLAGS | DM_DISPLAYFREQUENCY);
	if (ChangeDisplaySettingsExW(dev, &chosen, nullptr, CDS_TEST, nullptr) != DISP_CHANGE_SUCCESSFUL) {
		return;
	}
	if (ChangeDisplaySettingsExW(dev, &chosen, nullptr, CDS_FULLSCREEN, nullptr) != DISP_CHANGE_SUCCESSFUL) {
		return;
	}
	static bool atexit_registered = false;
	if (!atexit_registered) {
		std::atexit(RestoreSavedDisplayMode);
		atexit_registered = true;
	}
	g_saved_display.active = true;
	wcsncpy_s(g_saved_display.device, dev != nullptr ? dev : L"", _TRUNCATE);
	g_saved_display.orig = orig;
}
#else
void RestoreSavedDisplayMode() {}
void SwitchDisplayModeForGame(QWidget*, const Configuration&) {}
#endif

} // namespace
constexpr int  LOG_KEEP        = 10;
constexpr int  BUG_REPORT_LOGS = 3; // newest run logs in a bug report
// The emulator's stderr of a shader precompile (kyty_emulator --precompile-only), next to the emulator.
constexpr char PRECOMPILE_LOG_FILE[] = "_precompile_log.txt";
// The emulator's pipeline cache folder (relative to its working directory, the emulator's folder).
constexpr char PIPELINE_CACHE_DIR[] = "_PipelineCache";
// The shader hints folder next to the emulator: the package's hints (<title id>_<version>.kyhints) and the default of the
// hints file dialogs.
constexpr char HINTS_DIR[] = "hints";
// Saves a picture of every page into this folder and quits, without looking for the emulator (design check against
// the Figma frames, docs/launcher/DESIGN-SPEC.md).
constexpr char SCREENSHOT_DIR_ENV[] = "KYTY_LAUNCHER_SCREENSHOT_DIR";

constexpr int    PAGE_PLAY        = 0;
constexpr int    PAGE_DISPLAY     = 1;
constexpr int    PAGE_SHADERS     = 2;
constexpr int    PAGE_ADVANCED    = 3;
constexpr int    PAGE_MODS        = 4;
// v0.1.6: player guide pages (KytyPS5-Yotei-Player-Guide.pdf) of the first-start steps.
constexpr int    GUIDE_PAGE_IMPORT_HINTS = 4;
constexpr int    GUIDE_PAGE_PRECOMPILE   = 5;
constexpr int    PAGE_FIRST_START = 5; // not in the sidebar: shown while no game is found
constexpr int    PAGE_CONTROLS    = 6;
// Play background with a game selected: its picture from sce_sys (pic0.png, else pic1.png), scaled to this width
// (enough for the page on a 1.5x screen), under an ink layer of this alpha.
constexpr int   GAME_ART_WIDTH = 2048;
constexpr qreal GAME_ART_INK   = 0.62;

// A game's picture, decoded and scaled off the UI thread; key is the game's folder (basedir).
struct GameArt {
	QString key;
	QImage  image;
};

class MainDialogPrivate: public QObject {
	Q_OBJECT

public:
	explicit MainDialogPrivate(QObject* parent = nullptr): QObject(parent) {}
	~MainDialogPrivate() override;

	void Setup(MainDialog* main_dialog);

	/*slots:*/

	void Update();
	void FindInterpreter();
	void Run();
	// "Precompile shaders" / "Continue precompiling": starts kyty_emulator --precompile-only for the selected game.
	// `extra`: more emulator arguments (--import-hints <file> or --export-hints <file>, which ends the run after it).
	void Precompile(const QStringList& extra = {});
	// "Import hints..." / "Export hints...": a file dialog, then Precompile with the hints argument.
	void ImportHints();
	void ExportHints();
	// "Pause": asks the running precompile to stop (it finishes the running compiles and saves; the next precompile
	// goes on from there); a second press ends it at once.
	void PausePrecompile();

	[[nodiscard]] const QString& GetInterpreter() const { return m_interpreter; }
	// The game's environment: KYTY_SHADER_PRECOMPILE and its threads (Shaders).
	[[nodiscard]] QProcessEnvironment GameEnvironment(const Configuration& info) const;
	// A new run log in _Logs with a header (launcher, emulator, command line, KYTY_* env); keeps the newest LOG_KEEP logs.
	[[nodiscard]] QString StartRunLog(const QString& command, const QProcessEnvironment& env) const;

	static void WriteSettings(QSettings& s);
	static void ReadSettings(QSettings& s);

private:
	struct Check {
		StatusIcon::Status status = StatusIcon::Status::Ok;
		QString            title;
		QString            description;
	};

	// kyty_emulator next to the launcher (its folder or the one above).
	enum class Emulator {
		NotLooked, // until FindInterpreter
		Found,
		Missing,
		NoAnswer, // found, but it printed no version
	};

	void PrecompileOutput();
	void PrecompileLine(const QString& line);
	void PrecompileFinished(int exit_code, QProcess::ExitStatus exit_status);
	void ShowPage(int page);
	// The Mods page: the selected game's patches from its catalog (:/mods/<title id>.json), each with its measured gain;
	// a change is saved into the game's patch plan (Cheats::PlanPath), which Play passes as --game-patch.
	void BuildModsPage();
	void SaveModsPlan();
	[[nodiscard]] QSize EffectiveDisplayResolution(const Configuration& info) const;
	void SyncDirect1440Plan(const Configuration& info) const;
	void UpdatePlaySummary(const ConfigurationItem* item);
	void UpdateChecks(const ConfigurationItem* item);
	// Play background: starts loading the selected game's picture (the ukiyo-e art while none is shown).
	void UpdateGameArt(const ConfigurationItem* item);
	void ShowGameArt(const QImage& image);
	// Play over a game's picture: the [dark="true"] rules of launcher.qss (paper text, cards as dark glass).
	void SetPlayDark(bool dark);
	void LoadSettingsPages();
	void ConnectSettingsPages();
	void UpdateDlssStatus();
	void BrowseDlssFolder();
	void UpdateStreamlineStatus();
	void BrowseStreamlineFolder();
	void UpdateCacheInfo();
	void ChooseGameFolder();
	void ClearCache();
	void ExportBugReport();
	[[nodiscard]] QList<BugReport::File> BugReportFiles() const;
	[[nodiscard]] QString PipelineCacheDir() const;
	[[nodiscard]] QString HintsDir() const;
	// The hints file shipped for the game (hints/<title>_*.kyhints, the newest name) when the pipeline cache has no
	// shader journal of it yet: its first start. Empty otherwise.
	[[nodiscard]] QString FirstStartHints(const QString& title, const QString& version) const;
	[[nodiscard]] QString LogDir() const;
	[[nodiscard]] Check   CacheCheck(const ConfigurationItem* item) const;
	// What is wrong with the emulator; nothing while it is found (or not looked for yet).
	[[nodiscard]] std::optional<Check> EmulatorCheck() const;
	// The selected game's version against the one the fork is tested on (forkInfo.h); nothing without a game.
	[[nodiscard]] static std::optional<Check> VersionCheck(const ConfigurationItem* item);
	void SaveScreenshots(const QString& dir);

	static void SetCheck(StatusIcon* icon, QLabel* title, QLabel* description, const Check& check);

	static QByteArray                           g_last_geometry;
	static bool                                 g_check_updates_on_startup;
	static int                                  g_precompile_threads; // 0: the emulator's setting
	static bool                                 g_precompile_on_start;
	static QMap<QString, QPair<qint64, qint64>> g_precompile_progress; // title id -> compiled, all
	// READY (ASTRA-63): profile key ("<emu_ver>|<game_ver>|gpu:<idx>") last confirmed with saved=1 & exit 0.
	static QMap<QString, QString> g_precompile_saved_key;
	[[nodiscard]] QString PrecompileProfileKey(const ConfigurationItem* item) const;
	[[nodiscard]] int     ConfirmedPrecompiledPercent(const ConfigurationItem* item) const;
	// v0.1.6 first-start steps for a game version whose hints the package ships (hints\<title>_<version>.kyhints):
	// 1 = the hints were imported, 2 = a precompile then finished. Play waits for 2, Precompile for 1.
	static QMap<QString, int> g_shader_setup; // "<title id>_<version>" -> step
	// The shipped hints file the steps were made with (SHA-1 of its bytes): another file (a new package's hints) starts
	// the steps again, so its new shaders are imported too ([ShaderSetupHints] in Kyty.ini; none: an older launcher's).
	static QMap<QString, QString> g_shader_setup_hints; // "<title id>_<version>" -> hex SHA-1
	[[nodiscard]] QString ShippedHintsKey(const ConfigurationItem* item) const; // empty: no hints shipped for it
	[[nodiscard]] QString ShippedHintsId(const QString& key) const;             // SHA-1 of the shipped file, cached
	mutable QMap<QString, QString> m_hints_ids;
	[[nodiscard]] int     ShaderSetupStep(const ConfigurationItem* item) const;   // 2 when no hints are shipped
	// v0.1.6: the player guide (KytyPS5-Yotei-Player-Guide.pdf next to the launcher) opened at a step's page.
	void         OpenGuide(int page);
	QPushButton* m_guide_play_button = nullptr; // "How to do this?" on Play while a first-start step is missing

	Ui::MainDialog* m_ui             = {nullptr};
	MainDialog*     m_main_dialog    = nullptr;
	UpdateChecker*  m_update_checker = nullptr;
	QButtonGroup*               m_nav                     = nullptr;
	ExperimentalGraphicsWidget* m_experimental_widget     = nullptr;
	int                         m_experimental_page_index = -1;
	InputMappingWidget* m_mapping_widget = nullptr;
#ifdef KYTY_LAUNCHER_DEV_PAGE
	NavButton*            m_nav_dev        = nullptr;
	DevSaveManagerWidget* m_dev_saves      = nullptr;
	int                   m_dev_page_index = -1;
	[[nodiscard]] QString DevRuntimeDir() const {
		if (!m_interpreter.isEmpty()) {
			return QFileInfo(m_interpreter).absoluteDir().absolutePath();
		}
		return QApplication::applicationDirPath();
	}
#endif
	ControllerLightbar m_lightbar;
	QString         m_interpreter; // empty without a working emulator
	QString         m_emulator_path; // where it was looked for last (Missing: next to the launcher)
	Emulator        m_emulator = Emulator::NotLooked;
	QString         m_emulator_version; // the emulator's build line (its output without arguments)

	QFutureWatcher<GameArt> m_game_art;
	QString                 m_game_art_key; // basedir of the game whose picture is shown or loading

	QProcess m_process;
	// kyty_emulator --precompile-only: its stdout PRECOMPILE_* lines drive the progress bar.
	QProcess               m_precompile;
	bool                   m_precompile_stop_sent = false;
	QString                m_precompile_title; // title id of the game being precompiled
	QString                m_precompile_profile_key;
	std::optional<QPair<qint64, qint64>> m_precompile_saved_before;
	int                    m_precompile_cached    = 0;
	int                    m_precompile_old       = 0; // journal files an older emulator wrote (not read)
	QMap<QString, QString> m_precompile_done; // the PRECOMPILE_DONE line's fields
	QMap<QString, QString> m_precompile_hints; // the PRECOMPILE_HINTS line's fields (kind, status, counts)
	// The Mods page: its rows (rebuilt when the page is shown), the catalog, the toggles by mod name, the ladder's choice,
	// and the plan file's bytes as last read or written (SaveDocument refuses a file changed meanwhile).
	QWidget*                  m_mods_rows = nullptr;
	QJsonObject               m_mods_catalog;
	QMap<QString, QCheckBox*> m_mod_toggles;
	QComboBox*                m_mods_ladder = nullptr;
	QLabel*                   m_mods_status = nullptr;
	QString                   m_mods_title;
	QByteArray                m_mods_plan_data;
	QString                m_hints_file;       // the hints file of the running import or export
	bool                   m_play_after_precompile = false; // Play on a first start: the game starts once the shaders are ready
	QSet<QString>          m_first_start_hints; // titles whose shipped hints this session imported (or tried to)

	QPointer<ConfigurationItem> m_running_item;
};

QByteArray MainDialogPrivate::g_last_geometry;
bool       MainDialogPrivate::g_check_updates_on_startup = false;
int        MainDialogPrivate::g_precompile_threads       = 0;
bool       MainDialogPrivate::g_precompile_on_start      = true;
QMap<QString, QPair<qint64, qint64>> MainDialogPrivate::g_precompile_progress;
QMap<QString, QString>               MainDialogPrivate::g_precompile_saved_key;
QMap<QString, int>                   MainDialogPrivate::g_shader_setup;
QMap<QString, QString>               MainDialogPrivate::g_shader_setup_hints;

MainDialog::MainDialog(QWidget* parent): QDialog(parent), m_p(new MainDialogPrivate(this)) {
	m_p->Setup(this);
}

MainDialogPrivate::~MainDialogPrivate() {
	RestoreSavedDisplayMode();
	m_process.disconnect(this);
	m_precompile.disconnect(this);
	if (m_precompile.state() != QProcess::NotRunning) {
		// A killed precompile marks the shaders it was compiling as suspects (skipped for this emulator build): ask
		// it to stop and save first (its running compiles take up to about a minute).
		m_precompile.write("quit\n");
		if (!m_precompile.waitForFinished(180000)) {
			m_precompile.kill();
			m_precompile.waitForFinished(5000);
		}
	}
	delete m_ui;
}

void MainDialogPrivate::Setup(MainDialog* main_dialog) {
	m_ui = new Ui::MainDialog;
	m_ui->setupUi(main_dialog);

	m_main_dialog = main_dialog;
	m_update_checker = new UpdateChecker(main_dialog);
	m_ui->updates_section->setVisible(UpdateChecker::IsSupported());

	LauncherTheme::ApplyTextStyles(main_dialog);
	// v0.3.0: clean solid palette backgrounds on all settings pages and buttons (no stock ukiyo-e or ginkgo textures).
	m_ui->play_art->SetCardShadows();
	m_ui->first_start_art->SetCardShadows();

	SetCheck(m_ui->first_folder_check_status, m_ui->first_folder_check, m_ui->first_folder_check_description,
	         {StatusIcon::Status::Error, tr("No game found"), tr("Pick the folder that contains eboot.bin and sce_sys.")});
	m_ui->footer_version->setText(QString::fromLatin1(FORK_VERSION));
	m_ui->label_Version->setText(QString::fromUtf8("KytyPS5 \xC2\xB7 Y\xC5\x8Dtei fork \xC2\xB7 ") +
	                             QString::fromLatin1(FORK_VERSION));
	m_ui->row_version_description->setText(tr("by %1").arg(QString::fromLatin1(FORK_AUTHOR)));
	m_ui->source_code_button->setVisible(FORK_REPOSITORY_URL[0] != '\0');
	connect(m_ui->source_code_button, &QPushButton::clicked, this,
	        []() { QDesktopServices::openUrl(QUrl(QString::fromLatin1(FORK_REPOSITORY_URL))); });

	m_nav = new QButtonGroup(this);
	m_nav->addButton(m_ui->nav_play, PAGE_PLAY);
	m_nav->addButton(m_ui->nav_display, PAGE_DISPLAY);
	m_nav->addButton(m_ui->nav_shaders, PAGE_SHADERS);
	m_nav->addButton(m_ui->nav_advanced, PAGE_ADVANCED);
	m_nav->addButton(m_ui->nav_mods, PAGE_MODS);
	m_nav->addButton(m_ui->nav_controls, PAGE_CONTROLS);
	m_experimental_widget     = new ExperimentalGraphicsWidget(m_ui->pages);
	m_experimental_page_index = m_ui->pages->addWidget(m_experimental_widget);
	m_nav->addButton(m_ui->nav_experimental, m_experimental_page_index);
	connect(m_experimental_widget, &ExperimentalGraphicsWidget::PlanChanged, this, [this]() {
		if (m_ui->pages->currentIndex() == PAGE_MODS) BuildModsPage();
		Update();
	});
#ifdef KYTY_LAUNCHER_DEV_PAGE
	m_dev_saves      = new DevSaveManagerWidget(DevRuntimeDir(), m_ui->pages);
	m_dev_page_index = m_ui->pages->addWidget(m_dev_saves);
	m_nav_dev        = new NavButton(m_ui->sidebar);
	m_nav_dev->setObjectName(QStringLiteral("nav_developer"));
	m_nav_dev->setMinimumHeight(46);
	m_nav_dev->setMaximumHeight(46);
	m_nav_dev->setText(tr("Developer"));
	m_nav_dev->setProperty("accent", true);
	m_nav_dev->setProperty("textStyle", QStringLiteral("Label/Nav"));
	if (const int idx = m_ui->sidebarLayout->indexOf(m_ui->nav_advanced); idx >= 0) {
		m_ui->sidebarLayout->insertWidget(idx + 1, m_nav_dev);
	} else {
		m_ui->sidebarLayout->addWidget(m_nav_dev);
	}
	m_nav->addButton(m_nav_dev, m_dev_page_index);
	LauncherTheme::ApplyTextStyles(m_ui->sidebar);
#endif
	connect(m_nav, &QButtonGroup::idClicked, this, &MainDialogPrivate::ShowPage);
	m_mapping_widget = new InputMappingWidget(m_ui->widget->GlobalConfiguration().host_input_mapping, m_ui->controls_mapping_host);
	m_ui->controlsMappingHostLayout->addWidget(m_mapping_widget);
	connect(m_mapping_widget, &InputMappingWidget::MappingChanged, this, [this](const QStringList& mapping) {
		m_ui->widget->SetHostInputMapping(mapping);
	});
	connect(m_ui->play_button, &QPushButton::clicked, this, &MainDialogPrivate::Run);
	connect(m_ui->play_precompile_button, &QPushButton::clicked, this, [this]() {
		ShowPage(PAGE_SHADERS);
		if (m_precompile.state() == QProcess::NotRunning) {
			Precompile();
		}
	});
	connect(m_ui->cache_open_button, &QPushButton::clicked, this, [this]() {
		QDesktopServices::openUrl(QUrl::fromLocalFile(PipelineCacheDir()));
	});
	connect(m_ui->cache_clear_button, &QPushButton::clicked, this, &MainDialogPrivate::ClearCache);
	connect(m_ui->first_folder_button, &QPushButton::clicked, this, &MainDialogPrivate::ChooseGameFolder);
	connect(m_ui->game_folder_button, &QPushButton::clicked, this, &MainDialogPrivate::ChooseGameFolder);
	connect(m_ui->log_folder_button, &QPushButton::clicked, this, [this]() {
		QDir().mkpath(LogDir());
		QDesktopServices::openUrl(QUrl::fromLocalFile(LogDir()));
	});
	connect(m_ui->bug_report_button, &QPushButton::clicked, this, &MainDialogPrivate::ExportBugReport);
	{
		// v0.1.6: buttons that open the player guide at the page of the step (players skipped the guide).
		const auto find_box = [](auto&& self, QLayout* layout, QWidget* widget) -> QBoxLayout* {
			if (layout == nullptr) return nullptr;
			for (int i = 0; i < layout->count(); ++i) {
				auto* entry = layout->itemAt(i);
				if (entry->widget() == widget) return qobject_cast<QBoxLayout*>(layout);
				if (auto* found = self(self, entry->layout(), widget); found != nullptr) return found;
			}
			return nullptr;
		};
		const auto add_after = [&](QWidget* anchor, const QString& text, int page) -> QPushButton* {
			auto* button = new QPushButton(text, anchor->parentWidget());
			button->setProperty("kind", QStringLiteral("secondary"));
			button->setProperty("textStyle", QStringLiteral("Label/Button"));
			button->setCursor(Qt::PointingHandCursor);
			connect(button, &QPushButton::clicked, this, [this, page]() { OpenGuide(page); });
			if (auto* box = find_box(find_box, anchor->parentWidget()->layout(), anchor); box != nullptr) {
				box->insertWidget(box->indexOf(anchor) + 1, button, 0, Qt::AlignLeft);
			}
			return button;
		};
		m_guide_play_button = add_after(m_ui->play_title, tr("How to do this?"), GUIDE_PAGE_IMPORT_HINTS);
		m_guide_play_button->setVisible(false);
		auto* hints_help = add_after(m_ui->hints_import_button, QStringLiteral("?"), GUIDE_PAGE_IMPORT_HINTS);
		hints_help->setToolTip(tr("How to import the shader hints (player guide)"));
		add_after(m_ui->bug_report_button, tr("Player guide"), 1);
	}
	ConnectSettingsPages();

	main_dialog->setWindowFlags(Qt::Dialog /*| Qt::MSWindowsFixedSizeDialogHint*/);

	connect(main_dialog, &MainDialog::Start, this, &MainDialogPrivate::FindInterpreter,
	        Qt::QueuedConnection);
	connect(m_ui->widget, &ConfigurationListWidget::Select, this, &MainDialogPrivate::Update);
	connect(m_ui->widget, &ConfigurationListWidget::PreviewControllerColor, this,
	        [this](const QString& color) {
		        if (m_process.state() == QProcess::NotRunning) {
			        m_lightbar.SetColor(color);
		        }
	        });
	connect(m_ui->widget, &ConfigurationListWidget::Run, this, &MainDialogPrivate::Run);
	connect(m_ui->widget, &ConfigurationListWidget::AddGameFolder, this, &MainDialogPrivate::ChooseGameFolder);
	connect(&m_game_art, &QFutureWatcher<GameArt>::finished, this, [this]() {
		// Only the picture of the game still selected (a later selection may have no picture).
		if (const auto art = m_game_art.result(); art.key == m_game_art_key) {
			ShowGameArt(art.image);
		}
	});
	connect(m_ui->check_updates_link, &QLabel::linkActivated, this,
	        [this](const QString&) { m_update_checker->Check(true); });
	connect(m_update_checker, &UpdateChecker::CheckingChanged, m_ui->check_updates_link,
	        &QLabel::setDisabled);
	connect(main_dialog, &MainDialog::Resize, [this]() {
		g_last_geometry = m_main_dialog->saveGeometry();
		m_ui->widget->WriteSettings();
	});

	connect(&m_process, &QProcess::stateChanged, this, [this](QProcess::ProcessState state) {
		if (state == QProcess::NotRunning) {
			RestoreSavedDisplayMode();
			if (m_running_item != nullptr) {
				m_running_item->SetRunning(false);
			}
			Update();
		}
	});

	m_ui->precompile_progress->setVisible(false);
	m_ui->precompile_count->setVisible(false);
	m_ui->precompile_eta->setVisible(false);
	m_ui->precompile_status->setVisible(false);
	m_ui->precompile_pause_button->setVisible(false);
	m_ui->precompile_threads->setValue(g_precompile_threads);
	m_ui->precompile_on_start->setChecked(g_precompile_on_start);
	connect(m_ui->precompile_button, &QPushButton::clicked, this, [this]() { Precompile(); });
	connect(m_ui->precompile_pause_button, &QPushButton::clicked, this, &MainDialogPrivate::PausePrecompile);
	connect(m_ui->hints_import_button, &QPushButton::clicked, this, &MainDialogPrivate::ImportHints);
	connect(m_ui->hints_export_button, &QPushButton::clicked, this, &MainDialogPrivate::ExportHints);
	connect(m_ui->precompile_on_start, &QCheckBox::toggled, this, [this](bool checked) {
		g_precompile_on_start = checked;
		m_ui->widget->WriteSettings();
		Update();
	});
	connect(m_ui->precompile_threads, qOverload<int>(&QSpinBox::valueChanged), this, [this](int value) {
		g_precompile_threads = value;
		m_ui->widget->WriteSettings();
		Update();
	});
	connect(&m_precompile, &QProcess::readyReadStandardOutput, this, &MainDialogPrivate::PrecompileOutput);
	connect(&m_precompile, &QProcess::finished, this, &MainDialogPrivate::PrecompileFinished);
	connect(&m_precompile, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
		if (error == QProcess::FailedToStart) {
			m_ui->precompile_progress->setVisible(false);
			m_ui->precompile_count->setVisible(false);
			m_ui->precompile_eta->setVisible(false);
			m_ui->precompile_status->setText(tr("Could not start the emulator: %1").arg(m_precompile.errorString()));
			Update();
		}
	});
	connect(&m_precompile, &QProcess::stateChanged, this, [this](QProcess::ProcessState) { Update(); });

	m_ui->label_settings_file->setText(m_ui->widget->GetSettingsFile());

	m_main_dialog->restoreGeometry(g_last_geometry);

	Update();
}

void MainDialogPrivate::ShowPage(int page) {
	// Play without any game is the First start page (no sidebar item active, as in the Figma frame).
	if (page == PAGE_PLAY && m_ui->widget->GameCount() == 0) {
		page = PAGE_FIRST_START;
	}
	if (auto* button = m_nav->button(page); button != nullptr) {
		button->setChecked(true);
	} else if (auto* checked = m_nav->checkedButton(); checked != nullptr) {
		m_nav->setExclusive(false);
		checked->setChecked(false);
		m_nav->setExclusive(true);
	}
	m_ui->pages->setCurrentIndex(page);
#ifdef KYTY_LAUNCHER_DEV_PAGE
	if (page == m_dev_page_index && m_dev_saves != nullptr) {
		m_dev_saves->Refresh();
	}
#endif
	if (page == m_experimental_page_index && m_experimental_widget != nullptr) {
		const auto* item = m_ui->widget->GetSelectedItem();
		QSize       eff;
		if (item != nullptr) {
			const auto info = m_ui->widget->CreateConfiguration(*item);
			eff             = EffectiveDisplayResolution(*info);
		}
		m_experimental_widget->Refresh(item, eff);
	}
	if (page == PAGE_SHADERS) {
		UpdateCacheInfo();
	} else if (page == PAGE_DISPLAY || page == PAGE_CONTROLS) {
		LoadSettingsPages();
	} else if (page == PAGE_MODS) {
		BuildModsPage();
	}
}

// One row of the Mods page in the settings pages' layout (label column 280 px, control, description, divider).
static QWidget* ModsRow(const QString& label, QWidget* control, const QString& description) {
	auto* row   = new QWidget;
	auto* outer = new QVBoxLayout(row);
	outer->setContentsMargins(0, 12, 0, 0);
	outer->setSpacing(12);
	auto* line = new QHBoxLayout;
	line->setSpacing(24);
	auto* name = new QLabel(label);
	name->setMinimumWidth(280);
	name->setMaximumWidth(280);
	name->setWordWrap(true);
	name->setProperty("textStyle", QStringLiteral("Body/Strong"));
	line->addWidget(name, 0, Qt::AlignTop);
	auto* column = new QVBoxLayout;
	column->setSpacing(8);
	column->addWidget(control, 0, Qt::AlignLeft);
	auto* text = new QLabel(description);
	text->setWordWrap(true);
	text->setProperty("textStyle", QStringLiteral("Body/Description"));
	text->setProperty("tone", QStringLiteral("secondary"));
	column->addWidget(text);
	line->addLayout(column, 1);
	outer->addLayout(line);
	auto* divider = new QFrame;
	divider->setProperty("divider", true);
	outer->addWidget(divider);
	return row;
}

// The game's mods catalog: the one of its version (:/mods/<title id>_<version>.json) when there is one, else the title's
// (:/mods/<title id>.json, whose "version" says which game version it fits). Empty when the game has none.
static QJsonObject ModsCatalog(const QString& title_id, const QString& game_version) {
	const auto title = title_id.trimmed().toUpper();
	if (title.isEmpty()) return {};
	QFile file(QStringLiteral(":/mods/%1_%2.json").arg(title, game_version));
	if (game_version.isEmpty() || !file.open(QIODevice::ReadOnly)) {
		file.setFileName(QStringLiteral(":/mods/%1.json").arg(title));
		if (!file.open(QIODevice::ReadOnly)) return {};
	}
	return QJsonDocument::fromJson(file.readAll()).object();
}

// Matches an existing patch-plan entry against a catalog mod (current name, key, explicit "replaces" aliases,
// or older versioned titles of yotei_perf_pack so upgrades never leave duplicate/stale entries overriding env).
static bool EntryMatchesCatalogMod(const QJsonObject& entry, const QJsonObject& mod) {
	const auto entry_name = entry.value(QStringLiteral("name")).toString();
	const auto mod_name   = mod.value(QStringLiteral("name")).toString();
	if (!entry_name.isEmpty() && entry_name == mod_name) return true;
	const auto mod_key   = mod.value(QStringLiteral("key")).toString();
	const auto entry_key = entry.value(QStringLiteral("key")).toString();
	if (!mod_key.isEmpty() && !entry_key.isEmpty() && entry_key == mod_key) return true;
	for (const auto& alias: mod.value(QStringLiteral("replaces")).toArray()) {
		const auto alias_str = alias.toString();
		if (!alias_str.isEmpty() && entry_name == alias_str) return true;
	}
	if (mod_key == QLatin1String("yotei_perf_pack") &&
	    entry_name.startsWith(QStringLiteral("Yotei performance & anti-hitch pack"), Qt::CaseInsensitive)) {
		return true;
	}
	return false;
}

static QJsonObject MakeCatalogPlanEntry(const QJsonObject& mod, bool enabled) {
	QJsonObject entry {{QStringLiteral("name"), mod.value(QStringLiteral("name"))}, {QStringLiteral("enabled"), enabled}};
	const auto  key = mod.value(QStringLiteral("key")).toString();
	if (!key.isEmpty()) entry.insert(QStringLiteral("key"), key);
	if (mod.contains(QStringLiteral("memory"))) entry.insert(QStringLiteral("memory"), mod.value(QStringLiteral("memory")));
	if (mod.contains(QStringLiteral("env"))) entry.insert(QStringLiteral("env"), mod.value(QStringLiteral("env")));
	return entry;
}

// The mods that are on until the player turns them off ("default": true in the catalog) go into the patch plan
// when the game has none yet, or are merged/migrated when the catalog adds or upgrades defaults.
// Legacy versioned entries (e.g. v0.2.0 / v0.2.1 yotei_perf_pack) are deduplicated and upgraded in place so stale
// entries at the end of _Patches/<title>.json can never override newer env vars (such as KYTY_BAR_READS=1).
// Existing user selections (including turned-off defaults and custom cheats) are preserved.
static void WriteDefaultMods(const QString& title_id, const QString& game_version) {
	const auto path = Cheats::PlanPath(title_id);
	if (path.isEmpty()) return;
	const auto catalog = ModsCatalog(title_id, game_version);
	if (game_version.isEmpty() || catalog.value(QStringLiteral("version")).toString() != game_version) return;

	const auto default_key = [](const QJsonObject& mod) {
		const auto key = mod.value(QStringLiteral("key")).toString();
		return key.isEmpty() ? mod.value(QStringLiteral("name")).toString() : key;
	};

	const auto catalog_mods = catalog.value(QStringLiteral("mods")).toArray();

	if (!QFileInfo::exists(path)) {
		QJsonArray mods;
		QJsonArray seeded_defaults;
		for (const auto& value: catalog_mods) {
			const auto mod = value.toObject();
			if (!mod.value(QStringLiteral("default")).toBool(false)) continue;
			mods.append(MakeCatalogPlanEntry(mod, true));
			seeded_defaults.append(default_key(mod));
		}
		if (mods.isEmpty()) return;
		QJsonObject ui_state;
		if (seeded_defaults.contains(QStringLiteral("scaling_direct1440v2"))) {
			ui_state.insert(QStringLiteral("scaling_direct1440v2_wanted"), true);
		}
		(void)Cheats::SaveDocument(path,
		                           QJsonDocument(QJsonObject {{QStringLiteral("id"), title_id.trimmed().toUpper()},
		                                                      {QStringLiteral("version"), game_version},
		                                                      {QStringLiteral("process"), QStringLiteral("eboot.bin")},
		                                                      {QStringLiteral("ui_state"), ui_state},
		                                                      {QStringLiteral("seeded_defaults"), seeded_defaults},
		                                                      {QStringLiteral("mods"), mods}}),
		                           QByteArray());
		return;
	}

	QFile existing_file(path);
	if (!existing_file.open(QIODevice::ReadOnly)) return;
	const auto    existing_data = existing_file.readAll();
	existing_file.close();
	QJsonDocument existing_doc;
	if (!Cheats::ParseDocument(existing_data, &existing_doc).isEmpty()) return;

	auto       root             = existing_doc.object();
	const auto existing_version = root.value(QStringLiteral("version")).toString();
	if (!existing_version.isEmpty() && existing_version != game_version) return;

	const auto existing_mods = root.value(QStringLiteral("mods")).toArray();

	auto          seeded_defaults = root.value(QStringLiteral("seeded_defaults")).toArray();
	QSet<QString> seeded_keys;
	for (const auto& value: seeded_defaults) {
		seeded_keys.insert(value.toString());
	}

	QJsonArray migrated_mods;
	QVector<bool> consumed(existing_mods.size(), false);
	bool changed = false;

	for (const auto& cat_value: catalog_mods) {
		const auto cat_mod = cat_value.toObject();
		const auto key     = default_key(cat_mod);

		int         match_count       = 0;
		bool        effective_enabled = false;
		bool        exact_match       = false;
		QJsonObject last_matched_entry;
		for (qsizetype i = 0; i < existing_mods.size(); ++i) {
			if (consumed[i]) continue;
			const auto entry = existing_mods[i].toObject();
			if (!EntryMatchesCatalogMod(entry, cat_mod)) continue;
			consumed[i] = true;
			++match_count;
			const bool en      = entry.value(QStringLiteral("enabled")).toBool(true);
			effective_enabled  = en; // last matching entry wins (do not OR stale duplicates over user's off choice)
			last_matched_entry = entry;
			if (match_count == 1 && entry == MakeCatalogPlanEntry(cat_mod, en)) {
				exact_match = true;
			}
		}

		if (match_count > 0) {
			auto upgraded = MakeCatalogPlanEntry(cat_mod, effective_enabled);
			// Preserve any extra custom fields added by the user on the matched entry.
			for (auto it = last_matched_entry.begin(); it != last_matched_entry.end(); ++it) {
				if (!upgraded.contains(it.key())) {
					upgraded.insert(it.key(), it.value());
				}
			}
			migrated_mods.append(upgraded);
			if (match_count > 1 || !exact_match) {
				changed = true;
			}
			if (cat_mod.value(QStringLiteral("default")).toBool(false) && !seeded_keys.contains(key)) {
				seeded_defaults.append(key);
				seeded_keys.insert(key);
				changed = true;
			}
		} else if (cat_mod.value(QStringLiteral("default")).toBool(false) && !seeded_keys.contains(key) &&
		           !cat_mod.value(QStringLiteral("new_profile_only")).toBool(false)) {
			// Existing plans may omit an option the player disabled, or select a different limit.
			migrated_mods.append(MakeCatalogPlanEntry(cat_mod, true));
			seeded_defaults.append(key);
			seeded_keys.insert(key);
			changed = true;
		}
	}

	// Preserve non-catalog user cheats/entries untouched.
	for (qsizetype i = 0; i < existing_mods.size(); ++i) {
		if (!consumed[i]) {
			migrated_mods.append(existing_mods[i]);
		}
	}

	if (!changed && migrated_mods == existing_mods) return;
	root.insert(QStringLiteral("mods"), migrated_mods);
	root.insert(QStringLiteral("seeded_defaults"), seeded_defaults);
	(void)Cheats::SaveDocument(path, QJsonDocument(root), existing_data);
}

void MainDialogPrivate::BuildModsPage() {
	delete m_mods_rows;
	m_mod_toggles.clear();
	m_mods_ladder = nullptr;
	m_mods_rows   = new QWidget;
	auto* layout  = new QVBoxLayout(m_mods_rows);
	layout->setContentsMargins(0, 8, 0, 0);
	layout->setSpacing(0);
	m_ui->modsRows->addWidget(m_mods_rows);
	m_mods_status = new QLabel;
	m_mods_status->setWordWrap(true);
	m_mods_status->setContentsMargins(0, 16, 0, 0);
	m_mods_status->setProperty("textStyle", QStringLiteral("Body/Description"));
	m_mods_status->setProperty("tone", QStringLiteral("secondary"));
	const auto finish = [this]() { LauncherTheme::ApplyTextStyles(m_mods_rows); };

	const auto* item = m_ui->widget->GetSelectedItem();
	m_mods_title     = item != nullptr ? item->GetInfo().title_id.trimmed().toUpper() : QString();
	m_mods_catalog = item != nullptr ? ModsCatalog(m_mods_title, item->GetInfo().gameVersion) : QJsonObject();
	if (m_mods_catalog.isEmpty()) {
		m_mods_status->setText(item == nullptr ? tr("Select a game on the Play page to see its mods.")
		                                       : tr("No mods for this game yet."));
		layout->addWidget(m_mods_status);
		finish();
		return;
	}
	const auto version      = m_mods_catalog.value(QStringLiteral("version")).toString();
	const auto game_version = item->GetInfo().gameVersion;
	const bool fits         = game_version.isEmpty() || game_version == version;
	WriteDefaultMods(m_mods_title, game_version);

	// What the plan holds now (a mod is on when an enabled entry has its name).
	m_mods_plan_data.clear();
	QSet<QString> enabled;
	if (QFile plan(Cheats::PlanPath(m_mods_title)); plan.open(QIODevice::ReadOnly)) {
		m_mods_plan_data = plan.readAll();
		for (const auto& value:
		     QJsonDocument::fromJson(m_mods_plan_data).object().value(QStringLiteral("mods")).toArray()) {
			const auto mod = value.toObject();
			if (mod.value(QStringLiteral("enabled")).toBool(true)) enabled.insert(mod.value(QStringLiteral("name")).toString());
		}
	}

	const auto mods = m_mods_catalog.value(QStringLiteral("mods")).toArray();
	// The quality ladder: one choice of its levels (they all write the same place).
	QList<QJsonObject> ladder;
	for (const auto& value: mods) {
		if (value.toObject().value(QStringLiteral("surface")).toString() == QLatin1String("experimental")) continue;
		if (value.toObject().value(QStringLiteral("group")).toString() == QLatin1String("ladder")) ladder << value.toObject();
	}
	if (!ladder.isEmpty()) {
		m_mods_ladder = new QComboBox;
		m_mods_ladder->setProperty("select", true);
		m_mods_ladder->setProperty("textStyle", QStringLiteral("Body/Default"));
		m_mods_ladder->setMinimumSize(400, 40);
		m_mods_ladder->setMaximumSize(400, 40);
		m_mods_ladder->addItem(tr("Off (the game's full quality)"), QString());
		for (const auto& mod: ladder) {
			const auto name = mod.value(QStringLiteral("name")).toString();
			m_mods_ladder->addItem(QStringLiteral("%1 \u00b7 %2").arg(mod.value(QStringLiteral("title")).toString(),
			                                                         mod.value(QStringLiteral("gain")).toString()),
			                       name);
			if (enabled.contains(name)) m_mods_ladder->setCurrentIndex(m_mods_ladder->count() - 1);
		}
		m_mods_ladder->setEnabled(fits);
		connect(m_mods_ladder, &QComboBox::activated, this, [this](int) { SaveModsPlan(); });
		layout->addWidget(ModsRow(tr("Quality ladder"), m_mods_ladder,
		                          m_mods_catalog.value(QStringLiteral("ladder_description")).toString()));
	}
	for (const auto& value: mods) {
		const auto mod = value.toObject();
		if (mod.value(QStringLiteral("surface")).toString() == QLatin1String("experimental")) continue;
		if (mod.value(QStringLiteral("group")).toString() == QLatin1String("ladder")) continue;
		const auto name   = mod.value(QStringLiteral("name")).toString();
		auto*      toggle = new QCheckBox;
		toggle->setProperty("toggle", true);
		toggle->setChecked(enabled.contains(name));
		toggle->setEnabled(fits);
		connect(toggle, &QCheckBox::toggled, this, [this](bool) { SaveModsPlan(); });
		m_mod_toggles.insert(name, toggle);
		layout->addWidget(ModsRow(mod.value(QStringLiteral("title")).toString(), toggle,
		                          QStringLiteral("%1 \u00b7 %2").arg(mod.value(QStringLiteral("gain")).toString(),
		                                                             mod.value(QStringLiteral("description")).toString())));
	}
	m_mods_status->setText(fits ? tr("Changes apply on the next Play.")
	                            : tr("These mods are for game version %1; the selected game is %2.").arg(version, game_version));
	layout->addWidget(m_mods_status);
	finish();
}

void MainDialogPrivate::SaveModsPlan() {
	if (m_mods_title.isEmpty() || m_mods_catalog.isEmpty()) return;
	const auto path         = Cheats::PlanPath(m_mods_title);
	const auto catalog_mods = m_mods_catalog.value(QStringLiteral("mods")).toArray();
	const auto existing_root = QJsonDocument::fromJson(m_mods_plan_data).object();
	const auto existing_mods = existing_root.value(QStringLiteral("mods")).toArray();
	QJsonArray mods;
	bool       render1080_on = false;
	for (const auto& value: catalog_mods) {
		const auto mod = value.toObject();
		if (mod.value(QStringLiteral("surface")).toString() == QLatin1String("experimental")) continue;
		const auto name = mod.value(QStringLiteral("name")).toString();
		const auto key  = mod.value(QStringLiteral("key")).toString();
		const bool on   = m_mod_toggles.contains(name)
		                      ? m_mod_toggles.value(name)->isChecked()
		                      : m_mods_ladder != nullptr && m_mods_ladder->currentData().toString() == name;
		if (key == QLatin1String("render1080") && on) render1080_on = true;
		if (on) {
			auto entry = MakeCatalogPlanEntry(mod, true);
			// MOD (ASTRA-63): preserve user-defined extra fields on the latest matching existing entry.
			QJsonObject last_matched;
			for (const auto& ev: existing_mods) {
				const auto eo = ev.toObject();
				if (EntryMatchesCatalogMod(eo, mod)) {
					last_matched = eo;
				}
			}
			for (auto it = last_matched.begin(); it != last_matched.end(); ++it) {
				if (!entry.contains(it.key())) {
					entry.insert(it.key(), it.value());
				}
			}
			mods.append(entry);
		}
	}
	// Entries managed by Experimental (surface == "experimental") and custom user cheats (unknown to catalog)
	// are preserved untouched; if render1080 was just turned on in Mods, drop competing resolution overrides
	// so offset 0x00ee01ec is never written twice.
	for (const auto& value: existing_mods) {
		const auto entry = value.toObject();
		bool       is_mods_surface_mod = false;
		bool       is_competing_res    = false;
		for (const auto& cat_value: catalog_mods) {
			const auto cat_obj = cat_value.toObject();
			if (EntryMatchesCatalogMod(entry, cat_obj)) {
				const auto key     = cat_obj.value(QStringLiteral("key")).toString();
				const auto surface = cat_obj.value(QStringLiteral("surface")).toString();
				if (surface != QLatin1String("experimental")) {
					is_mods_surface_mod = true;
				} else if (render1080_on &&
				           (key == QLatin1String("render1440") || key == QLatin1String("render900_custom") ||
				            key == QLatin1String("render720"))) {
					is_competing_res = true;
				}
				break;
			}
		}
		if (!is_mods_surface_mod && !is_competing_res) mods.append(value);
	}
	QJsonArray    seeded_defaults;
	QSet<QString> seeded_keys;
	for (const auto& value: existing_root.value(QStringLiteral("seeded_defaults")).toArray()) {
		const auto key = value.toString();
		if (!key.isEmpty() && !seeded_keys.contains(key)) {
			seeded_defaults.append(key);
			seeded_keys.insert(key);
		}
	}
	for (const auto& value: m_mods_catalog.value(QStringLiteral("mods")).toArray()) {
		const auto mod = value.toObject();
		if (!mod.value(QStringLiteral("default")).toBool(false)) continue;
		const auto raw_key = mod.value(QStringLiteral("key")).toString();
		const auto key     = raw_key.isEmpty() ? mod.value(QStringLiteral("name")).toString() : raw_key;
		if (!key.isEmpty() && !seeded_keys.contains(key)) {
			seeded_defaults.append(key);
			seeded_keys.insert(key);
		}
	}
	QJsonObject out_root {{QStringLiteral("id"), m_mods_title},
	                      {QStringLiteral("version"), m_mods_catalog.value(QStringLiteral("version"))},
	                      {QStringLiteral("process"), QStringLiteral("eboot.bin")},
	                      {QStringLiteral("seeded_defaults"), seeded_defaults},
	                      {QStringLiteral("mods"), mods}};
	for (auto it = existing_root.begin(); it != existing_root.end(); ++it) {
		if (!out_root.contains(it.key())) {
			out_root.insert(it.key(), it.value());
		}
	}
	const QJsonDocument document(out_root);
	if (const auto error = Cheats::SaveDocument(path, document, m_mods_plan_data); !error.isEmpty()) {
		m_mods_status->setText(tr("Failed to save mods: %1").arg(error));
		return;
	}
	m_mods_plan_data = document.toJson();
	m_mods_status->setText(mods.isEmpty() ? tr("No mods on. Changes apply on the next Play.")
	                                      : tr("%n mod(s) on. Changes apply on the next Play.", nullptr, mods.size()));
}

QString MainDialogPrivate::PipelineCacheDir() const {
	if (m_interpreter.isEmpty()) {
		return {};
	}
	return QFileInfo(m_interpreter).absoluteDir().filePath(PIPELINE_CACHE_DIR);
}

QString MainDialogPrivate::HintsDir() const {
	if (m_interpreter.isEmpty()) {
		return QApplication::applicationDirPath() + QLatin1Char('/') + QString::fromLatin1(HINTS_DIR);
	}
	return QFileInfo(m_interpreter).absoluteDir().filePath(HINTS_DIR);
}

void MainDialogPrivate::OpenGuide(int page) {
	const auto pdf =
	    QDir(QApplication::applicationDirPath()).filePath(QStringLiteral("KytyPS5-Yotei-Player-Guide.pdf"));
	if (!QFileInfo::exists(pdf)) {
		QMessageBox::information(m_main_dialog, tr("Player guide"),
		                         tr("KytyPS5-Yotei-Player-Guide.pdf is not next to launcher.exe."));
		return;
	}
	auto url = QUrl::fromLocalFile(pdf);
	if (page > 1) url.setFragment(QStringLiteral("page=%1").arg(page)); // PDF viewers that know it open that page
	QDesktopServices::openUrl(url);
}

QString MainDialogPrivate::ShippedHintsKey(const ConfigurationItem* item) const {
	if (item == nullptr || m_interpreter.isEmpty()) return {};
	const auto& info = item->GetInfo();
	if (info.title_id.isEmpty() || info.gameVersion.isEmpty()) return {};
	const auto key = info.title_id + QLatin1Char('_') + info.gameVersion;
	return QDir(HintsDir()).exists(key + QStringLiteral(".kyhints")) ? key : QString();
}

QString MainDialogPrivate::ShippedHintsId(const QString& key) const {
	if (key.isEmpty()) return {};
	if (const auto found = m_hints_ids.constFind(key); found != m_hints_ids.constEnd()) return found.value();
	QFile file(QDir(HintsDir()).filePath(key + QStringLiteral(".kyhints")));
	QString id;
	if (file.open(QIODevice::ReadOnly)) {
		QCryptographicHash hash(QCryptographicHash::Sha1);
		if (hash.addData(&file)) id = QString::fromLatin1(hash.result().toHex());
	}
	m_hints_ids.insert(key, id);
	return id;
}

int MainDialogPrivate::ShaderSetupStep(const ConfigurationItem* item) const {
	const auto key = ShippedHintsKey(item);
	if (key.isEmpty()) return 2;
	// Steps made with another hints file (or by a launcher that did not record it) count as not done.
	if (g_shader_setup_hints.value(key) != ShippedHintsId(key)) return 0;
	return g_shader_setup.value(key, 0);
}

QString MainDialogPrivate::FirstStartHints(const QString& title, const QString& version) const {
	if (title.isEmpty() || version.isEmpty() || m_interpreter.isEmpty() || m_first_start_hints.contains(title)) {
		return {};
	}
	// The hints of this game version only (hints\<title id>_<version>.kyhints): another version's shaders are mostly
	// not in the game, and the scan would read the whole game looking for them.
	const QDir hints(HintsDir());
	const auto file = title + QLatin1Char('_') + version + QStringLiteral(".kyhints");
	if (!hints.exists(file)) {
		return {};
	}
	if (!QDir(PipelineCacheDir()).entryList({title + QStringLiteral("*.journal")}, QDir::Files).isEmpty()) {
		return {};
	}
	return hints.filePath(file);
}

QString MainDialogPrivate::LogDir() const {
	if (m_interpreter.isEmpty()) {
		return {};
	}
	return QFileInfo(m_interpreter).absoluteDir().filePath(LOG_DIR);
}

// The compiled share of the recorded shaders at the last precompile: 0..100 (100 only when all are compiled), -1 unknown.
static int PrecompiledPercent(const QPair<qint64, qint64>& progress) {
	if (progress.second <= 0) {
		return -1;
	}
	return progress.first >= progress.second ? 100
	                                         : static_cast<int>(std::min<qint64>(99, progress.first * 100 / progress.second));
}

QString MainDialogPrivate::PrecompileProfileKey(const ConfigurationItem* item) const {
	if (item == nullptr) return {};
	const auto& game = item->GetInfo();
	const auto* cfg  = m_ui != nullptr && m_ui->widget != nullptr ? m_ui->widget->EditableConfiguration() : nullptr;
	const int   gpu  = cfg != nullptr ? cfg->gpu_index : -1;
	return QStringLiteral("%1|%2|gpu:%3").arg(m_emulator_version, game.gameVersion).arg(gpu);
}

int MainDialogPrivate::ConfirmedPrecompiledPercent(const ConfigurationItem* item) const {
	if (item == nullptr || item->GetInfo().title_id.isEmpty()) return -1;
	const auto& title_id = item->GetInfo().title_id;
	const int   raw      = PrecompiledPercent(g_precompile_progress.value(title_id));
	if (raw < 0) return -1;
	if (raw == 100) {
		const auto saved_key = g_precompile_saved_key.value(title_id);
		const auto cur_key   = PrecompileProfileKey(item);
		if (saved_key.isEmpty() || saved_key != cur_key) {
			return 99;
		}
	}
	return raw;
}

struct CacheFiles {
	QStringList files;
	qint64      bytes = 0;
};

static CacheFiles ListCacheFiles(const QString& dir) {
	CacheFiles cache;
	for (QDirIterator it(dir, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories); it.hasNext();) {
		it.next();
		cache.files.append(it.filePath());
		cache.bytes += it.fileInfo().size();
	}
	return cache;
}

static QString ClearCacheQuestion(const QString& dir, const CacheFiles& cache) {
	return QObject::tr("Clear the shader cache?\n\nMoves %1 files (%2) from %3 to the Recycle Bin: the compiled shaders "
	                   "of every game and the list of shaders seen in play. The next start compiles shaders again "
	                   "while you play (short stutters on new effects).")
	    .arg(cache.files.size())
	    .arg(QLocale(QLocale::English).formattedDataSize(cache.bytes, 1, QLocale::DataSizeTraditionalFormat),
	         QDir::toNativeSeparators(dir));
}

// Moves the files to the Recycle Bin (nothing is deleted for good); returns the ones that could not be moved.
static QStringList MoveToTrash(const QStringList& files) {
	QStringList failed;
	for (const auto& file: files) {
		if (!QFile::moveToTrash(file)) {
			failed.append(file);
		}
	}
	return failed;
}

void MainDialogPrivate::UpdateCacheInfo() {
	const auto dir  = PipelineCacheDir();
	const bool busy = m_process.state() != QProcess::NotRunning || m_precompile.state() != QProcess::NotRunning;
	if (dir.isEmpty() || !QDir(dir).exists()) {
		m_ui->cache_size->setText(tr("No cache yet"));
		m_ui->cache_open_button->setEnabled(false);
		m_ui->cache_clear_button->setEnabled(false);
		return;
	}
	const auto cache = ListCacheFiles(dir);
	auto       text  = QLocale(QLocale::English).formattedDataSize(cache.bytes, 1, QLocale::DataSizeTraditionalFormat);
	if (const auto* item = m_ui->widget->GetSelectedItem(); item != nullptr) {
		if (const int percent = ConfirmedPrecompiledPercent(item); percent >= 0) {
			text += tr(" · %1% precompiled").arg(percent);
		}
	}
	m_ui->cache_size->setText(text);
	m_ui->cache_open_button->setEnabled(true);
	// The game and a precompile keep the cache files open.
	m_ui->cache_clear_button->setEnabled(!busy && !cache.files.isEmpty());
}

void MainDialogPrivate::ClearCache() {
	const auto dir = PipelineCacheDir();
	if (dir.isEmpty() || m_process.state() != QProcess::NotRunning || m_precompile.state() != QProcess::NotRunning) {
		return;
	}
	const auto cache = ListCacheFiles(dir);
	if (cache.files.isEmpty()) {
		UpdateCacheInfo();
		return;
	}
	if (QMessageBox::question(m_main_dialog, tr("Clear cache"), ClearCacheQuestion(dir, cache),
	                          QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) {
		return;
	}
	const auto failed = MoveToTrash(cache.files);
	g_precompile_progress.clear();
	g_precompile_saved_key.clear();
	m_ui->widget->WriteSettings();
	if (!failed.isEmpty()) {
		QMessageBox::warning(m_main_dialog, tr("Clear cache"),
		                     tr("%1 of %2 files could not be moved to the Recycle Bin (in use, or the drive has no "
		                        "Recycle Bin). They are still in %3.")
		                         .arg(failed.size())
		                         .arg(cache.files.size())
		                         .arg(QDir::toNativeSeparators(dir)));
	}
	UpdateCacheInfo();
	Update();
}

void MainDialogPrivate::SetCheck(StatusIcon* icon, QLabel* title, QLabel* description, const Check& check) {
	icon->SetStatus(check.status);
	title->setText(check.title);
	description->setText(check.description);
	description->setVisible(!check.description.isEmpty());
}

MainDialogPrivate::Check MainDialogPrivate::CacheCheck(const ConfigurationItem* item) const {
	using S = StatusIcon::Status;
	if (item == nullptr || item->GetInfo().title_id.isEmpty()) {
		return {S::Warn, tr("Shader cache"), tr("Select a game to see how much of it is precompiled.")};
	}
	const auto& title_id = item->GetInfo().title_id;
	// v0.1.6: with shipped hints, the first-start steps come first.
	const int percent = ConfirmedPrecompiledPercent(item);
	if (const int setup = ShaderSetupStep(item); setup == 0) {
		return {S::Warn, tr("Shader cache: hints not imported"), tr("Shaders page → Import hints… first; PLAY waits for it.")};
	} else if (setup == 1 && percent != 100) {
		return {S::Warn, tr("Shader cache: precompile not finished"), tr("Let the precompile finish; PLAY waits for it.")};
	}
	if (percent == 100) {
		return {S::Ok, tr("Shader cache: precompiled"), tr("As of the last saved precompile.")};
	}
	if (percent >= 0) {
		return {S::Warn, tr("Shader cache: %1% precompiled").arg(percent),
		        tr("As of the last precompile. Short stutters on new effects until it is done.")};
	}
	const auto dir = PipelineCacheDir();
	if (!dir.isEmpty() && !QDir(dir).entryList({title_id + QStringLiteral(".*")}, QDir::Files).isEmpty()) {
		return {S::Warn, tr("Shader cache: not precompiled yet"),
		        tr("Precompile shaders to avoid short stutters on new effects.")};
	}
	return {S::Warn, tr("Shader cache: empty"),
	        tr("The first start compiles shaders while you play (short stutters on new effects).")};
}

// A path that word wrap may break after its separators (one without spaces would be cut off at the card's edge).
static QString WrappablePath(const QString& path) {
	auto text = QDir::toNativeSeparators(path);
	text.replace(QLatin1Char('\\'), QStringLiteral("\\​"));
	text.replace(QLatin1Char('/'), QStringLiteral("/​"));
	return text;
}

std::optional<MainDialogPrivate::Check> MainDialogPrivate::EmulatorCheck() const {
	using S = StatusIcon::Status;
	if (m_emulator == Emulator::Missing) {
		return Check {S::Error, tr("Emulator not found"),
		              tr("%1 must be in the launcher's folder (%2) or the folder above it. Put the launcher next to "
		                 "the emulator and start it again.")
		                  .arg(QString::fromLatin1(EMULATOR_EXE), WrappablePath(QApplication::applicationDirPath()))};
	}
	if (m_emulator == Emulator::NoAnswer) {
		return Check {S::Error, tr("Emulator not responding"),
		              tr("%1 did not report its version. Replace it with a working build and start the launcher again.")
		                  .arg(WrappablePath(m_emulator_path))};
	}
	return std::nullopt;
}

std::optional<MainDialogPrivate::Check> MainDialogPrivate::VersionCheck(const ConfigurationItem* item) {
	using S = StatusIcon::Status;
	if (item == nullptr) {
		return std::nullopt;
	}
	const auto& info           = item->GetInfo();
	const auto  tested_version = QString::fromLatin1(TESTED_GAME_VERSIONS[0]);
	const auto  version        = info.gameVersion.isEmpty() ? tr("unknown") : info.gameVersion;
	const bool  tested_game    = info.title_id == QLatin1String(TESTED_TITLE_ID);
	const bool  tested_version_found =
	    std::any_of(std::begin(TESTED_GAME_VERSIONS), std::end(TESTED_GAME_VERSIONS),
	                [&](const char* v) { return info.gameVersion == QLatin1String(v); });
	if (tested_game && tested_version_found) {
		return Check {S::Ok, tr("Game version %1 · tested").arg(version), {}};
	}
	if (tested_game) {
		return Check {S::Warn, tr("Game version %1 · untested").arg(version),
		              tr("This fork is tuned for %1; it may run slower or stop with a message.").arg(tested_version)};
	}
	return Check {S::Warn, tr("Game version %1 · untested").arg(version),
	              tr("This fork is tuned for %1 (%2) %3; other games may run slower or stop with a message.")
	                  .arg(QString::fromUtf8(TESTED_GAME_NAME), QString::fromLatin1(TESTED_TITLE_ID), tested_version)};
}

// Play: the Checks card (emulator when it is missing, game folder, game version, graphics card, RAM, shader cache);
// First start: the System card.
void MainDialogPrivate::UpdateChecks(const ConfigurationItem* item) {
	using S = StatusIcon::Status;
	Check folder {S::Warn, tr("No game selected"), tr("Click a game tile to select it.")};
	int   gpu_index = m_ui->widget->EditableConfiguration()->gpu_index;
	if (item != nullptr) {
		const auto& info = item->GetInfo();
		const auto  path = WrappablePath(info.basedir);
		gpu_index        = m_ui->widget->CreateConfiguration(*item)->gpu_index;
		if (GameContent::IsArchive(info.basedir) && QFileInfo::exists(info.basedir)) {
			folder = {S::Ok, tr("Game archive found"), path};
		} else if (QDir(info.basedir).exists()) {
			const bool sce_sys = QDir(info.basedir).exists(QStringLiteral("sce_sys"));
			folder             = {sce_sys ? S::Ok : S::Warn, tr("Game folder found"),
			                      path + (sce_sys ? tr(" · eboot.bin, sce_sys") : tr(" · no sce_sys folder"))};
		} else {
			folder = {S::Error, tr("Game folder missing"), path};
		}
	}

	const auto& gpus = HostInfo::Gpus();
	Check       gpu {S::Error, tr("No Vulkan graphics card found"), tr("Install or update the graphics driver.")};
	if (const int index = HostInfo::ResolveGpuIndex(gpu_index); index >= 0) {
		gpu = {S::Ok, HostInfo::GpuText(gpus.at(index)), {}};
		if (gpu_index >= gpus.size()) {
			gpu.status      = S::Warn;
			gpu.description = tr("The chosen card %1 is not found; the emulator picks this one.").arg(gpu_index + 1);
		}
	}
	const Check ram {S::Ok, tr("%1 of RAM").arg(HostInfo::Gigabytes(HostInfo::TotalRamBytes())), {}};

	SetCheck(m_ui->check_folder_status, m_ui->check_folder, m_ui->check_folder_description, folder);
	SetCheck(m_ui->check_gpu_status, m_ui->check_gpu, m_ui->check_gpu_description, gpu);
	SetCheck(m_ui->check_ram_status, m_ui->check_ram, m_ui->check_ram_description, ram);
	SetCheck(m_ui->check_cache_status, m_ui->check_cache, m_ui->check_cache_description, CacheCheck(item));
	SetCheck(m_ui->system_gpu_status, m_ui->system_gpu, m_ui->system_gpu_description, gpu);
	SetCheck(m_ui->system_ram_status, m_ui->system_ram, m_ui->system_ram_description, ram);

	const auto version = VersionCheck(item);
	m_ui->check_version_row->setVisible(version.has_value());
	if (version.has_value()) {
		SetCheck(m_ui->check_version_status, m_ui->check_version, m_ui->check_version_description, *version);
	}

	const auto emulator = EmulatorCheck();
	m_ui->check_emulator_row->setVisible(emulator.has_value());
	m_ui->system_emulator_row->setVisible(emulator.has_value());
	if (emulator.has_value()) {
		SetCheck(m_ui->check_emulator_status, m_ui->check_emulator, m_ui->check_emulator_description, *emulator);
		SetCheck(m_ui->system_emulator_status, m_ui->system_emulator, m_ui->system_emulator_description, *emulator);
	}
}

void MainDialogPrivate::UpdateGameArt(const ConfigurationItem* item) {
	const auto key = item != nullptr ? item->GetInfo().basedir : QString();
	if (key == m_game_art_key) {
		return;
	}
	m_game_art_key = key;
	// Read here (archives keep their reader on this thread), decode and scale off the UI thread.
	QByteArray data;
	for (const auto& name: {QStringLiteral("sce_sys/pic0.png"), QStringLiteral("sce_sys/pic1.png")}) {
		if (!key.isEmpty() && data.isEmpty()) {
			data = GameContent::ReadFile(key, name, GameContent::MaxImageSize);
		}
	}
	if (data.isEmpty()) {
		ShowGameArt({});
		return;
	}
	m_game_art.setFuture(QtConcurrent::run([key, data]() {
		QImage image;
		if (image.loadFromData(data) && image.width() > GAME_ART_WIDTH) {
			image = image.scaledToWidth(GAME_ART_WIDTH, Qt::SmoothTransformation);
		}
		return GameArt {key, image};
	}));
}

void MainDialogPrivate::ShowGameArt(const QImage& image) {
	m_ui->play_art->SetPicture(QPixmap::fromImage(image), GAME_ART_INK);
	SetPlayDark(!image.isNull());
}

void MainDialogPrivate::SetPlayDark(bool dark) {
	if (m_ui->play_art->property("dark").toBool() == dark) {
		return;
	}
	m_ui->play_art->setProperty("dark", dark);
	for (auto* widget: m_ui->play_art->findChildren<QWidget*>()) {
		widget->style()->unpolish(widget);
		widget->style()->polish(widget);
		widget->update();
	}
	m_ui->widget->SetDark(dark);
}

static bool HasNvngxDlssDll(const QString& dir_path) {
	const auto trimmed = dir_path.trimmed();
	if (trimmed.isEmpty()) {
		return false;
	}
	const QDir dir(trimmed);
	if (!dir.exists()) {
		return false;
	}
	if (QFileInfo::exists(dir.filePath(QStringLiteral("nvngx_dlss.dll")))) {
		return true;
	}
	const auto matches = dir.entryList({QStringLiteral("nvngx_dlss.dll")}, QDir::Files);
	return !matches.isEmpty();
}

struct StreamlineCheckResult {
	QString     resolved_bin_dir;
	bool        dir_exists = false;
	bool        fg_ready   = false;
	bool        sr_ready   = false;
	QStringList missing_fg;
	QStringList missing_sr;
};

static StreamlineCheckResult InspectStreamlineDirUi(const QString& dir_path) {
	static const QStringList kReqFg = {
	    QStringLiteral("sl.interposer.dll"), QStringLiteral("sl.common.dll"),
	    QStringLiteral("sl.dlss_g.dll"),     QStringLiteral("sl.reflex.dll"),
	    QStringLiteral("sl.pcl.dll"),        QStringLiteral("nvngx_dlssg.dll"),
	};
	static const QStringList kOptSr = {
	    QStringLiteral("sl.dlss.dll"), QStringLiteral("nvngx_dlss.dll"),
	};
	StreamlineCheckResult res;
	const auto            trimmed = dir_path.trimmed();
	if (trimmed.isEmpty()) {
		res.missing_fg = kReqFg;
		res.missing_sr = kOptSr;
		return res;
	}
	const QDir input(trimmed);
	if (!input.exists()) {
		res.resolved_bin_dir = QDir::cleanPath(trimmed);
		res.missing_fg       = kReqFg;
		res.missing_sr       = kOptSr;
		return res;
	}
	res.dir_exists = true;
	QDir bin_dir   = input;
	if (!QFileInfo::exists(input.filePath(QStringLiteral("sl.interposer.dll")))) {
		const QDir nested(input.filePath(QStringLiteral("bin/x64")));
		if (nested.exists()) {
			bin_dir = nested;
		}
	}
	res.resolved_bin_dir = QDir::cleanPath(bin_dir.absolutePath());
	for (const auto& dll: kReqFg) {
		if (!QFileInfo::exists(bin_dir.filePath(dll))) {
			res.missing_fg << dll;
		}
	}
	for (const auto& dll: kOptSr) {
		if (!QFileInfo::exists(bin_dir.filePath(dll))) {
			res.missing_sr << dll;
		}
	}
	res.fg_ready = res.missing_fg.isEmpty();
	res.sr_ready = res.fg_ready && res.missing_sr.isEmpty();
	return res;
}

static QString DlssFgMultEnvValue(Configuration::DlssFgMode mode) {
	switch (mode) {
		case Configuration::DlssFgMode::X2: return QStringLiteral("2");
		case Configuration::DlssFgMode::X3: return QStringLiteral("3");
		case Configuration::DlssFgMode::X4: return QStringLiteral("4");
		default: return QStringLiteral("0");
	}
}

static QString NvidiaReflexEnvValue(Configuration::NvidiaReflexMode mode) {
	switch (mode) {
		case Configuration::NvidiaReflexMode::On: return QStringLiteral("on");
		case Configuration::NvidiaReflexMode::Boost: return QStringLiteral("boost");
		default: return QStringLiteral("off");
	}
}

static QString DlssQualityEnvValue(Configuration::DlssQuality quality) {
	switch (quality) {
		case Configuration::DlssQuality::Auto:        return QStringLiteral("auto");
		case Configuration::DlssQuality::Quality:     return QStringLiteral("quality");
		case Configuration::DlssQuality::Balanced:    return QStringLiteral("balanced");
		case Configuration::DlssQuality::Performance: return QStringLiteral("performance");
		case Configuration::DlssQuality::Dlaa:        return QStringLiteral("dlaa");
	}
	return QStringLiteral("auto");
}

// The Play page: the selected game, its checks and the status line of the bottom bar.
void MainDialogPrivate::UpdatePlaySummary(const ConfigurationItem* item) {
	UpdateChecks(item);
	UpdateGameArt(item);
	m_ui->label_game_folder->setText(item != nullptr ? QDir::toNativeSeparators(item->GetInfo().basedir)
	                                                 : tr("No game selected"));
	if (item == nullptr) {
		m_ui->play_eyebrow->setText(tr("No game selected").toUpper());
		m_ui->play_title->setText(tr("Select your game"));
		m_ui->play_status->setText(tr("No game selected"));
		return;
	}
	const auto& game_info = item->GetInfo();
	const bool  folder_ok =
	    !game_info.basedir.isEmpty() && (QDir(game_info.basedir).exists() || GameContent::IsArchive(game_info.basedir));
	const auto game = game_info.title_id.isEmpty() ? game_info.name : game_info.title_id;
	m_ui->play_eyebrow->setText((game + (folder_ok ? tr(" · found") : tr(" · folder missing"))).toUpper());
	const int setup = ShaderSetupStep(item);
	if (m_guide_play_button != nullptr) {
		m_guide_play_button->setVisible(folder_ok && !item->IsRunning() && setup < 2);
		m_guide_play_button->disconnect();
		const int page = setup == 0 ? GUIDE_PAGE_IMPORT_HINTS : GUIDE_PAGE_PRECOMPILE;
		connect(m_guide_play_button, &QPushButton::clicked, this, [this, page]() { OpenGuide(page); });
	}
	if (const auto emulator = EmulatorCheck(); emulator.has_value()) {
		m_ui->play_title->setText(emulator->title);
	} else if (!item->IsRunning() && folder_ok && setup == 0) {
		m_ui->play_title->setText(tr("Import shader hints first"));
	} else if (!item->IsRunning() && folder_ok && setup == 1) {
		m_ui->play_title->setText(tr("Precompile shaders first"));
	} else {
		m_ui->play_title->setText(item->IsRunning() ? tr("Playing") : (folder_ok ? tr("Ready to play") : tr("Game folder missing")));
	}

	// The settings the game starts with (its own, or the global ones).
	const auto info       = m_ui->widget->CreateConfiguration(*item);
	const auto resolution = info->screen_resolution == Configuration::Resolution::Auto
	                            ? tr("Auto (monitor)")
	                            : EnumToText(info->screen_resolution).replace(QLatin1Char('x'), QChar(0x00D7));
	auto       status     = resolution + QStringLiteral(" · ") + (info->fullscreen_enabled ? tr("full screen") : tr("window")) +
#ifdef KYTY_ENABLE_DLSS_NGX
	                 (info->upscaler_mode == Configuration::UpscalerMode::Dlss &&
	                          ((info->dlss_fg_mode != Configuration::DlssFgMode::Off &&
	                            InspectStreamlineDirUi(info->streamline_dir).sr_ready) ||
	                           (info->dlss_fg_mode == Configuration::DlssFgMode::Off &&
	                            HasNvngxDlssDll(info->dlss_dll_dir)))
	                      ? tr(" · DLSS")
	                      : tr(" · FSR3")) +
#else
	                 tr(" · FSR3") +
#endif
	                 (info->tessellation_enabled ? tr(" · tessellation on") : tr(" · tessellation off"));
	if (info->dlss_fg_mode != Configuration::DlssFgMode::Off &&
	    InspectStreamlineDirUi(info->streamline_dir).fg_ready) {
		status += tr(" · DLSS FG %1×").arg(DlssFgMultEnvValue(info->dlss_fg_mode));
	}
	if (info->nvidia_reflex_mode != Configuration::NvidiaReflexMode::Off) {
		status += tr(" · Reflex %1").arg(info->nvidia_reflex_mode == Configuration::NvidiaReflexMode::Boost
		                                     ? tr("Boost")
		                                     : tr("On"));
	}
	if (info->overlay_enabled) {
		status += tr(" · overlay");
	}
	if (const int percent = ConfirmedPrecompiledPercent(item); percent >= 0) {
		status += tr(" · cache %1%").arg(percent);
	}
	m_ui->play_status->setText(status);
}

// Display & Graphics and Controls: unified settings for the Ghost of Yōtei fork.
void MainDialogPrivate::LoadSettingsPages() {
	const auto* info    = m_ui->widget->EditableConfiguration();
	const auto  eyebrow = QString::fromUtf8("SETTINGS \xC2\xB7 GHOST OF Y\xC5\x8CTEI");
	m_ui->display_eyebrow->setText(eyebrow);

	const QSignalBlocker block_resolution(m_ui->display_resolution);
	const QSignalBlocker block_fullscreen(m_ui->display_fullscreen);
	const QSignalBlocker block_present(m_ui->display_present);
	const QSignalBlocker block_overlay(m_ui->display_overlay);
	const QSignalBlocker block_upscaler(m_ui->display_upscaler);
	const QSignalBlocker block_dlss_dir(m_ui->dlss_dll_dir);
	const QSignalBlocker block_dlss_quality(m_ui->dlss_quality);
	const QSignalBlocker block_tessellation(m_ui->graphics_tessellation);
	const QSignalBlocker block_gpu(m_ui->graphics_gpu);

	m_ui->display_resolution->clear();
	for (const auto& resolution: EnumToList<Configuration::Resolution>()) {
		const auto label = resolution == QLatin1String("Auto")
		                       ? tr("Auto (monitor)")
		                       : QString(resolution).replace(QLatin1Char('x'), QChar(0x00D7));
		m_ui->display_resolution->addItem(label, resolution);
	}
	m_ui->display_resolution->setCurrentIndex(
	    std::max(0, m_ui->display_resolution->findData(EnumToText(info->screen_resolution))));
	m_ui->display_fullscreen->setChecked(info->fullscreen_enabled);
	m_ui->display_present->clear();
	m_ui->display_present->addItems(EnumToList<Configuration::PresentMode>());
	m_ui->display_present->setCurrentText(EnumToText(info->present_mode));
	m_ui->display_overlay->clear();
	m_ui->display_overlay->addItem(tr("Off"), false);
	m_ui->display_overlay->addItem(tr("On"), true);
	m_ui->display_overlay->setCurrentIndex(info->overlay_enabled ? 1 : 0);

	m_ui->display_upscaler->clear();
	m_ui->display_upscaler->addItem(tr("FSR3 (default)"), QStringLiteral("Fsr3"));
#ifdef KYTY_ENABLE_DLSS_NGX
	m_ui->display_upscaler->addItem(tr("DLSS (NVIDIA RTX)"), QStringLiteral("Dlss"));
	m_ui->display_upscaler->setCurrentIndex(
	    std::max(0, m_ui->display_upscaler->findData(EnumToText(info->upscaler_mode))));
#else
	// This build does not provide the NGX bridge.
	m_ui->display_upscaler->setCurrentIndex(0);
#endif
	m_ui->dlss_dll_dir->setText(QDir::toNativeSeparators(info->dlss_dll_dir));

	m_ui->dlss_quality->clear();
	m_ui->dlss_quality->addItem(tr("Auto"), QStringLiteral("Auto"));
	m_ui->dlss_quality->addItem(tr("Quality"), QStringLiteral("Quality"));
	m_ui->dlss_quality->addItem(tr("Balanced"), QStringLiteral("Balanced"));
	m_ui->dlss_quality->addItem(tr("Performance"), QStringLiteral("Performance"));
	m_ui->dlss_quality->addItem(tr("DLAA"), QStringLiteral("Dlaa"));
	m_ui->dlss_quality->setCurrentIndex(
	    std::max(0, m_ui->dlss_quality->findData(EnumToText(info->dlss_quality))));
	UpdateDlssStatus();

	m_ui->dlss_fg_mode->clear();
	m_ui->dlss_fg_mode->addItem(tr("Off"), QStringLiteral("Off"));
	m_ui->dlss_fg_mode->addItem(tr("2× (RTX 40/50)"), QStringLiteral("X2"));
	m_ui->dlss_fg_mode->addItem(tr("3× (RTX 50)"), QStringLiteral("X3"));
	m_ui->dlss_fg_mode->addItem(tr("4× (RTX 50)"), QStringLiteral("X4"));
	m_ui->dlss_fg_mode->setCurrentIndex(
	    std::max(0, m_ui->dlss_fg_mode->findData(EnumToText(info->dlss_fg_mode))));
	m_ui->streamline_dir->setText(QDir::toNativeSeparators(info->streamline_dir));

	m_ui->nvidia_reflex_mode->clear();
	m_ui->nvidia_reflex_mode->addItem(tr("Off"), QStringLiteral("Off"));
	m_ui->nvidia_reflex_mode->addItem(tr("On"), QStringLiteral("On"));
	m_ui->nvidia_reflex_mode->addItem(tr("On + Boost"), QStringLiteral("Boost"));
	m_ui->nvidia_reflex_mode->setCurrentIndex(
	    std::max(0, m_ui->nvidia_reflex_mode->findData(EnumToText(info->nvidia_reflex_mode))));
	UpdateStreamlineStatus();

	m_ui->graphics_tessellation->setChecked(info->tessellation_enabled);
	const auto& gpus = HostInfo::Gpus();
	m_ui->graphics_gpu->clear();
	const int automatic = HostInfo::ResolveGpuIndex(-1);
	m_ui->graphics_gpu->addItem(automatic >= 0 ? tr("Auto (%1)").arg(HostInfo::GpuText(gpus.at(automatic))) : tr("Auto"), -1);
	for (int i = 0; i < gpus.size(); i++) {
		m_ui->graphics_gpu->addItem(HostInfo::GpuText(gpus.at(i)), i);
	}
	if (info->gpu_index >= gpus.size()) {
		m_ui->graphics_gpu->addItem(tr("Card %1 (not found)").arg(info->gpu_index + 1), info->gpu_index);
	}
	m_ui->graphics_gpu->setCurrentIndex(std::max(0, m_ui->graphics_gpu->findData(info->gpu_index)));

	const QSignalBlocker block_hdr(m_ui->display_hdr);
	const QSignalBlocker block_hide_cursor(m_ui->display_hide_cursor);
	const QSignalBlocker block_skip_notice(m_ui->display_skip_notice);
	m_ui->display_hdr->setChecked(info->hdr_enabled);
	m_ui->display_hide_cursor->setChecked(info->hide_cursor_enabled);
	m_ui->display_skip_notice->setChecked(info->skip_notice_screen);

	m_ui->controls_eyebrow->setText(eyebrow);
	const auto& global_cfg = m_ui->widget->GlobalConfiguration();
	const QSignalBlocker block_vib(m_ui->controls_vibration);
	const QSignalBlocker block_vib_spin(m_ui->controls_vibration_value);
	const QSignalBlocker block_spk(m_ui->controls_speaker_volume);
	const QSignalBlocker block_spk_spin(m_ui->controls_speaker_volume_value);
	const QSignalBlocker block_lbar(m_ui->controls_lightbar_color);
	const QSignalBlocker block_mic(m_ui->controls_mic_device);
	m_ui->controls_vibration->setValue(global_cfg.controller.vibration_intensity);
	m_ui->controls_vibration_value->setValue(global_cfg.controller.vibration_intensity);
	m_ui->controls_speaker_volume->setValue(global_cfg.controller.speaker_volume);
	m_ui->controls_speaker_volume_value->setValue(global_cfg.controller.speaker_volume);
	m_ui->controls_lightbar_color->setText(global_cfg.controller.color);
	m_ui->controls_mic_device->setText(global_cfg.audio_input_device);
	if (m_mapping_widget != nullptr) {
		m_mapping_widget->SetMapping(global_cfg.host_input_mapping);
	}
}

void MainDialogPrivate::UpdateDlssStatus() {
	const bool is_dlss = m_ui->display_upscaler->currentData().toString() == QLatin1String("Dlss");
	m_ui->dlss_settings_container->setVisible(is_dlss);
	if (!is_dlss) {
		return;
	}
	const auto dir = m_ui->dlss_dll_dir->text().trimmed();
	if (dir.isEmpty()) {
		m_ui->dlss_status_icon->SetStatus(StatusIcon::Status::Warn);
		m_ui->dlss_status_label->setText(
		    tr("Select a DLSS folder. Until then, the game will use FSR 3."));
	} else if (HasNvngxDlssDll(dir)) {
		m_ui->dlss_status_icon->SetStatus(StatusIcon::Status::Ok);
		m_ui->dlss_status_label->setText(tr("DLSS is ready."));
	} else {
		m_ui->dlss_status_icon->SetStatus(StatusIcon::Status::Error);
		m_ui->dlss_status_label->setText(
		    tr("DLSS was not found here. The game will use FSR 3."));
	}
}

void MainDialogPrivate::BrowseDlssFolder() {
	const auto current = m_ui->dlss_dll_dir->text().trimmed();
	const auto start   = !current.isEmpty() && QDir(current).exists() ? current : QDir::homePath();
	const auto dir     = QFileDialog::getExistingDirectory(m_main_dialog, tr("Choose the DLSS folder"), start);
	if (dir.isEmpty()) {
		return;
	}
	m_ui->dlss_dll_dir->setText(QDir::toNativeSeparators(dir));
	m_ui->widget->EditableConfiguration()->dlss_dll_dir = QDir::cleanPath(dir);
	m_ui->widget->CommitSettings();
	UpdateDlssStatus();
}

void MainDialogPrivate::UpdateStreamlineStatus() {
	const bool fg_on = m_ui->dlss_fg_mode->currentData().toString() != QLatin1String("Off");
	m_ui->streamline_settings_container->setVisible(fg_on);
	if (!fg_on) {
		return;
	}
	const auto dir = m_ui->streamline_dir->text().trimmed();
	if (dir.isEmpty()) {
		m_ui->streamline_status_icon->SetStatus(StatusIcon::Status::Warn);
		m_ui->streamline_status_label->setText(
		    tr("Select your NVIDIA Streamline folder to use frame generation."));
		return;
	}
	const auto sl = InspectStreamlineDirUi(dir);
	if (!sl.dir_exists) {
		m_ui->streamline_status_icon->SetStatus(StatusIcon::Status::Error);
		m_ui->streamline_status_label->setText(tr("Selected folder does not exist."));
	} else if (!sl.fg_ready) {
		m_ui->streamline_status_icon->SetStatus(StatusIcon::Status::Error);
		m_ui->streamline_status_label->setText(
		    tr("Some required files are missing. Select the complete NVIDIA Streamline folder."));
	} else if (m_ui->display_upscaler->currentData().toString() == QLatin1String("Dlss") && !sl.sr_ready) {
		m_ui->streamline_status_icon->SetStatus(StatusIcon::Status::Warn);
		m_ui->streamline_status_label->setText(
		    tr("Frame generation and Reflex are ready. DLSS upscaling is unavailable, so the game will use FSR 3."));
	} else if (sl.sr_ready) {
		m_ui->streamline_status_icon->SetStatus(StatusIcon::Status::Ok);
		m_ui->streamline_status_label->setText(
		    tr("Frame generation, Reflex and DLSS upscaling are ready in %1.")
		        .arg(QDir::toNativeSeparators(sl.resolved_bin_dir)));
	} else {
		m_ui->streamline_status_icon->SetStatus(StatusIcon::Status::Ok);
		m_ui->streamline_status_label->setText(
		    tr("Frame generation and Reflex are ready in %1.")
		        .arg(QDir::toNativeSeparators(sl.resolved_bin_dir)));
	}
}

void MainDialogPrivate::BrowseStreamlineFolder() {
	const auto current = m_ui->streamline_dir->text().trimmed();
	const auto start   = !current.isEmpty() && QDir(current).exists() ? current : QDir::homePath();
	const auto dir     = QFileDialog::getExistingDirectory(
	    m_main_dialog, tr("Choose the unpacked NVIDIA Streamline folder"), start);
	if (dir.isEmpty()) {
		return;
	}
	m_ui->streamline_dir->setText(QDir::toNativeSeparators(dir));
	m_ui->widget->EditableConfiguration()->streamline_dir = QDir::cleanPath(dir);
	m_ui->widget->CommitSettings();
	UpdateStreamlineStatus();
}

void MainDialogPrivate::ConnectSettingsPages() {
	// Changes go straight into the settings file; the next start uses them.
	const auto apply = [this](auto change) {
		change(*m_ui->widget->EditableConfiguration());
		m_ui->widget->CommitSettings();
	};
	connect(m_ui->display_resolution, &QComboBox::activated, this, [this, apply](int) {
		apply([this](Configuration& info) {
			info.screen_resolution =
			    TextToEnum<Configuration::Resolution>(m_ui->display_resolution->currentData().toString());
			SyncDirect1440Plan(info);
		});
		if (m_experimental_widget != nullptr) {
			const auto* item = m_ui->widget->GetSelectedItem();
			if (item != nullptr) {
				const auto cfg = m_ui->widget->CreateConfiguration(*item);
				m_experimental_widget->Refresh(item, EffectiveDisplayResolution(*cfg));
			}
		}
	});
	connect(m_ui->display_fullscreen, &QCheckBox::toggled, this,
	        [apply](bool checked) { apply([checked](Configuration& info) { info.fullscreen_enabled = checked; }); });
	connect(m_ui->display_present, &QComboBox::activated, this, [this, apply](int) {
		apply([this](Configuration& info) {
			info.present_mode = TextToEnum<Configuration::PresentMode>(m_ui->display_present->currentText());
		});
	});
	connect(m_ui->display_overlay, &QComboBox::activated, this, [this, apply](int) {
		apply([this](Configuration& info) { info.overlay_enabled = m_ui->display_overlay->currentData().toBool(); });
	});
	connect(m_ui->display_upscaler, &QComboBox::activated, this, [this, apply](int) {
		apply([this](Configuration& info) {
			info.upscaler_mode =
			    TextToEnum<Configuration::UpscalerMode>(m_ui->display_upscaler->currentData().toString());
		});
		UpdateDlssStatus();
		UpdateStreamlineStatus();
	});
	connect(m_ui->dlss_dll_dir, &QLineEdit::textChanged, this, [this](const QString&) { UpdateDlssStatus(); });
	connect(m_ui->dlss_dll_dir, &QLineEdit::editingFinished, this, [this, apply]() {
		const auto path = QDir::cleanPath(m_ui->dlss_dll_dir->text().trimmed());
		apply([path](Configuration& info) { info.dlss_dll_dir = path == QLatin1String(".") ? QString() : path; });
		UpdateDlssStatus();
	});
	connect(m_ui->dlss_browse_button, &QPushButton::clicked, this, &MainDialogPrivate::BrowseDlssFolder);
	connect(m_ui->dlss_quality, &QComboBox::activated, this, [this, apply](int) {
		apply([this](Configuration& info) {
			info.dlss_quality =
			    TextToEnum<Configuration::DlssQuality>(m_ui->dlss_quality->currentData().toString());
		});
	});
	connect(m_ui->dlss_fg_mode, &QComboBox::activated, this, [this, apply](int) {
		apply([this](Configuration& info) {
			info.dlss_fg_mode =
			    TextToEnum<Configuration::DlssFgMode>(m_ui->dlss_fg_mode->currentData().toString());
		});
		UpdateStreamlineStatus();
	});
	connect(m_ui->streamline_dir, &QLineEdit::textChanged, this, [this](const QString&) { UpdateStreamlineStatus(); });
	connect(m_ui->streamline_dir, &QLineEdit::editingFinished, this, [this, apply]() {
		const auto path = QDir::cleanPath(m_ui->streamline_dir->text().trimmed());
		apply([path](Configuration& info) { info.streamline_dir = path == QLatin1String(".") ? QString() : path; });
		UpdateStreamlineStatus();
	});
	connect(m_ui->streamline_browse_button, &QPushButton::clicked, this, &MainDialogPrivate::BrowseStreamlineFolder);
	connect(m_ui->nvidia_reflex_mode, &QComboBox::activated, this, [this, apply](int) {
		apply([this](Configuration& info) {
			info.nvidia_reflex_mode =
			    TextToEnum<Configuration::NvidiaReflexMode>(m_ui->nvidia_reflex_mode->currentData().toString());
		});
	});
	connect(m_ui->graphics_tessellation, &QCheckBox::toggled, this,
	        [apply](bool checked) { apply([checked](Configuration& info) { info.tessellation_enabled = checked; }); });
	connect(m_ui->graphics_gpu, &QComboBox::activated, this, [this, apply](int) {
		apply([this](Configuration& info) { info.gpu_index = m_ui->graphics_gpu->currentData().toInt(); });
	});
	connect(m_ui->display_hdr, &QCheckBox::toggled, this,
	        [apply](bool checked) { apply([checked](Configuration& info) { info.hdr_enabled = checked; }); });
	connect(m_ui->display_hide_cursor, &QCheckBox::toggled, this,
	        [apply](bool checked) { apply([checked](Configuration& info) { info.hide_cursor_enabled = checked; }); });
	connect(m_ui->display_skip_notice, &QCheckBox::toggled, this,
	        [apply](bool checked) { apply([checked](Configuration& info) { info.skip_notice_screen = checked; }); });

	const auto set_vibration = [this](int value) {
		const int clamped = std::clamp(value, 0, 100);
		{
			const QSignalBlocker b1(m_ui->controls_vibration);
			const QSignalBlocker b2(m_ui->controls_vibration_value);
			m_ui->controls_vibration->setValue(clamped);
			m_ui->controls_vibration_value->setValue(clamped);
		}
		m_ui->widget->GlobalConfiguration().controller.vibration_intensity = clamped;
		m_ui->widget->WriteSettings();
	};
	connect(m_ui->controls_vibration, &QSlider::valueChanged, this, set_vibration);
	connect(m_ui->controls_vibration_value, qOverload<int>(&QSpinBox::valueChanged), this, set_vibration);

	const auto set_speaker_volume = [this](int value) {
		const int clamped = std::clamp(value, 0, 100);
		{
			const QSignalBlocker b1(m_ui->controls_speaker_volume);
			const QSignalBlocker b2(m_ui->controls_speaker_volume_value);
			m_ui->controls_speaker_volume->setValue(clamped);
			m_ui->controls_speaker_volume_value->setValue(clamped);
		}
		m_ui->widget->GlobalConfiguration().controller.speaker_volume = clamped;
		m_ui->widget->WriteSettings();
	};
	connect(m_ui->controls_speaker_volume, &QSlider::valueChanged, this, set_speaker_volume);
	connect(m_ui->controls_speaker_volume_value, qOverload<int>(&QSpinBox::valueChanged), this, set_speaker_volume);

	connect(m_ui->controls_lightbar_color, &QLineEdit::editingFinished, this, [this]() {
		const QColor c(m_ui->controls_lightbar_color->text().trimmed());
		const QString norm = c.isValid() ? c.name(QColor::HexRgb) : QString{};
		m_ui->widget->GlobalConfiguration().controller.color = norm;
		m_ui->controls_lightbar_color->setText(norm);
		m_ui->widget->WriteSettings();
	});
	connect(m_ui->controls_mic_device, &QLineEdit::editingFinished, this, [this]() {
		m_ui->widget->GlobalConfiguration().audio_input_device = m_ui->controls_mic_device->text().trimmed();
		m_ui->widget->WriteSettings();
	});
}

// First start "Choose game folder" and Advanced "Game folder: Change...".
void MainDialogPrivate::ChooseGameFolder() {
	const auto* item  = m_ui->widget->GetSelectedItem();
	const auto  start = item != nullptr ? QFileInfo(item->GetInfo().basedir).absolutePath() : QDir::homePath();
	const auto  dir   = QFileDialog::getExistingDirectory(m_main_dialog, tr("Choose game folder"), start);
	if (dir.isEmpty()) {
		return;
	}
	const bool first_start = m_ui->pages->currentIndex() == PAGE_FIRST_START;
	if (m_ui->widget->AddGameDirectory(dir)) {
		m_ui->first_folder_path->setProperty("error", false);
		if (first_start) {
			ShowPage(PAGE_PLAY);
		}
	} else {
		const auto native = QDir::toNativeSeparators(dir);
		SetCheck(m_ui->first_folder_check_status, m_ui->first_folder_check, m_ui->first_folder_check_description,
		         {StatusIcon::Status::Error, tr("No game found"),
		          tr("No eboot.bin in this folder or below it. Pick the folder that contains eboot.bin and sce_sys.")});
		m_ui->first_folder_path->setText(native);
		m_ui->first_folder_path->setProperty("error", true);
		if (!first_start) {
			QMessageBox::warning(m_main_dialog, tr("Choose game folder"),
			                     tr("No game found in %1: pick the folder that contains eboot.bin and sce_sys.").arg(native));
		}
	}
	m_ui->first_folder_path->style()->unpolish(m_ui->first_folder_path);
	m_ui->first_folder_path->style()->polish(m_ui->first_folder_path);
	Update();
}

QList<BugReport::File> MainDialogPrivate::BugReportFiles() const {
	QString     system;
	QTextStream s(&system);
	s << "KytyPS5 Yōtei fork " << FORK_VERSION << " - bug report, "
	  << QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm")) << "\n";
	s << "Emulator build: " << (m_emulator_version.isEmpty() ? tr("(emulator not found)") : m_emulator_version) << "\n";
	s << "OS: " << QSysInfo::prettyProductName() << " (kernel " << QSysInfo::kernelVersion() << ", "
	  << QSysInfo::currentCpuArchitecture() << ")\n";
	s << "CPU: " << QString::fromStdString(Common::GetSystemInfo().ProcessorName) << "\n";
	s << "RAM: " << HostInfo::Gigabytes(HostInfo::TotalRamBytes()) << "\n";
	s << "Graphics cards (the emulator's --gpu order):\n";
	const auto& gpus = HostInfo::Gpus();
	for (int i = 0; i < gpus.size(); i++) {
		s << "  " << i << ": " << HostInfo::GpuText(gpus.at(i)) << ", driver " << gpus.at(i).driver << "\n";
	}
	if (const auto* item = m_ui->widget->GetSelectedItem(); item != nullptr) {
		const auto& game = item->GetInfo();
		const auto  info = m_ui->widget->CreateConfiguration(*item);
		s << "\nGame: " << game.name << " (" << game.title_id << "), version " << game.gameVersion << ", firmware "
		  << game.firmwareVer << "\n";
		s << "Game folder: " << QDir::toNativeSeparators(game.basedir) << "\n";
		s << "Settings: "
		  << EnumToText(info->screen_resolution) << ", " << (info->fullscreen_enabled ? "full screen" : "window")
		  << ", upscaler " << EnumToText(info->upscaler_mode)
		  << (info->upscaler_mode == Configuration::UpscalerMode::Dlss
		          ? QStringLiteral(" (quality=%1, dll_found=%2)")
		                .arg(DlssQualityEnvValue(info->dlss_quality),
		                     HasNvngxDlssDll(info->dlss_dll_dir) ? QStringLiteral("yes") : QStringLiteral("no"))
		          : QString())
		  << ", dlss_fg " << EnumToText(info->dlss_fg_mode)
		  << " (sl_fg_ready=" << (InspectStreamlineDirUi(info->streamline_dir).fg_ready ? "yes" : "no")
		  << ", sl_sr_ready=" << (InspectStreamlineDirUi(info->streamline_dir).sr_ready ? "yes" : "no")
		  << "), reflex " << EnumToText(info->nvidia_reflex_mode)
		  << ", tessellation " << (info->tessellation_enabled ? "on" : "off") << ", overlay "
		  << (info->overlay_enabled ? "on" : "off") << ", present mode " << EnumToText(info->present_mode) << ", gpu "
		  << (info->gpu_index < 0 ? QStringLiteral("auto") : QString::number(info->gpu_index)) << "\n";
		const auto progress = g_precompile_progress.value(game.title_id);
		s << "Shaders: precompile on start " << (g_precompile_on_start ? "on" : "off") << ", threads "
		  << (g_precompile_threads > 0 ? QString::number(g_precompile_threads) : QStringLiteral("default"))
		  << ", last precompile " << progress.first << " / " << progress.second << "\n";
	} else {
		s << "\nGame: none selected\n";
	}
	s.flush();

	QList<BugReport::File> files {{QStringLiteral("report/system.txt"), {}, system}};
	if (const auto settings = m_ui->widget->GetSettingsFile(); QFileInfo::exists(settings)) {
		files.append({QStringLiteral("launcher/") + QFileInfo(settings).fileName(), settings, {}});
	}
	if (const auto logs = LogDir(); !logs.isEmpty()) {
		const auto runs = QDir(logs).entryInfoList({QString::fromLatin1(LOG_PREFIX) + QStringLiteral("*.log")},
		                                           QDir::Files, QDir::Time);
		for (qsizetype i = 0; i < std::min<qsizetype>(runs.size(), BUG_REPORT_LOGS); i++) {
			files.append({QStringLiteral("logs/") + runs.at(i).fileName(), runs.at(i).absoluteFilePath(), {}});
		}
	}
	if (!m_interpreter.isEmpty()) {
		const auto log = QFileInfo(m_interpreter).absoluteDir().filePath(PRECOMPILE_LOG_FILE);
		if (QFileInfo::exists(log)) {
			files.append({QStringLiteral("logs/") + QString::fromLatin1(PRECOMPILE_LOG_FILE), log, {}});
		}
	}
	return files;
}

void MainDialogPrivate::ExportBugReport() {
	BugReport::Scrubber scrubber;
	for (const auto& name: m_ui->widget->UserNames()) {
		scrubber.AddUserName(name);
	}
	BugReport::Dialog dialog(BugReportFiles(), scrubber, m_main_dialog);
	dialog.exec();
}

// KYTY_LAUNCHER_SCREENSHOT_DIR: each page at the Figma frame size (1280x800), plus Shaders with a running precompile
// fed through the same PRECOMPILE_* parser as the emulator's output, the bug report dialog on a sample log (saved as
// bug-report-sample.zip) and, when <dir>/test-cache/_PipelineCache exists (a copy made for the test), Clear cache on
// that copy (clear-cache-test.txt). The emulator file is looked for (Checks) but never started, and its own cache is
// never touched here.
void MainDialogPrivate::SaveScreenshots(const QString& dir) {
	QDir().mkpath(dir);
	m_main_dialog->resize(1280, 800);
	const auto grab = [&dir](QWidget* widget, const QString& name) {
		QApplication::processEvents();
		QImage image(widget->size(), QImage::Format_ARGB32_Premultiplied);
		image.setDevicePixelRatio(1.0); // design pixels, whatever the display scale
		widget->render(&image);
		image.save(QDir(dir).filePath(QStringLiteral("launcher-%1.png").arg(name)));
	};
	const auto save = [this, &grab](int page, const QString& name) {
		ShowPage(page);
		m_ui->pages->setCurrentIndex(page); // also Play when no game is found
		if (auto* button = m_nav->button(page); button != nullptr) {
			button->setChecked(true);
		}
		if (page == PAGE_PLAY) {
			m_game_art.waitForFinished(); // the selected game's picture
			QApplication::processEvents();
		}
		grab(m_main_dialog, name);
	};
	Update();
	save(PAGE_PLAY, QStringLiteral("play"));
	if (auto* tiles = m_ui->widget->findChild<GameTileView*>(QStringLiteral("tiles"));
	    tiles != nullptr && tiles->model() != nullptr && tiles->model()->rowCount() > 1) {
		// The second tile under the mouse (its hover look).
		const auto centre = QPointF(tiles->visualRect(tiles->model()->index(1, 0)).center());
		QHoverEvent hover(QEvent::HoverMove, centre, tiles->viewport()->mapToGlobal(centre), QPointF(-1, -1));
		QApplication::sendEvent(tiles->viewport(), &hover);
		grab(m_main_dialog, QStringLiteral("play-hover"));
	}
	save(PAGE_DISPLAY, QStringLiteral("display"));
	{
		// Capture real open QComboBox popup over Display & Graphics to verify styling and downward placement.
		ShowPage(PAGE_DISPLAY);
		m_main_dialog->show();
		m_main_dialog->raise();
		m_main_dialog->activateWindow();
		QApplication::processEvents();
		QApplication::processEvents();
		auto* combo = m_ui->display_resolution;
		combo->showPopup();
		QWidget* popup = combo->view() != nullptr ? combo->view()->window() : nullptr;
		const bool popup_separate = (popup != nullptr && popup != m_main_dialog->window());
		if (popup_separate) {
			// Avoid processEvents() here: WM_ACTIVATEAPP(FALSE) in non-foreground ScheduledTask closes Qt::Popup.
			popup->ensurePolished();
			QCoreApplication::sendPostedEvents(popup, 0);
			if (combo->view() != nullptr) {
				combo->view()->ensurePolished();
				QCoreApplication::sendPostedEvents(combo->view(), 0);
			}
		}
		const bool popup_visible  = (popup_separate && popup->isVisible());
		QImage image(m_main_dialog->size(), QImage::Format_ARGB32_Premultiplied);
		image.setDevicePixelRatio(1.0);
		m_main_dialog->render(&image);
		const QPoint combo_tl = combo->mapToGlobal(QPoint(0, 0));
		const QPoint popup_tl = popup_separate ? popup->mapToGlobal(QPoint(0, 0)) : QPoint(-1, -1);
		const int below = popup_separate && popup_tl.y() >= combo_tl.y() + combo->height() - 4 ? 1 : 0;
		const QString geom_line = QStringLiteral(
		    "COMBO_POPUP_GEOM combo=(%1,%2 %3x%4) popup=(%5,%6 %7x%8) separate=%9 visible=%10 below=%11 view_obj=%12 popup_obj=%13 count=%14\n")
		    .arg(combo_tl.x()).arg(combo_tl.y()).arg(combo->width()).arg(combo->height())
		    .arg(popup_tl.x()).arg(popup_tl.y())
		    .arg(popup_separate ? popup->width() : 0).arg(popup_separate ? popup->height() : 0)
		    .arg(popup_separate ? 1 : 0).arg(popup_visible ? 1 : 0).arg(below)
		    .arg(combo->view() != nullptr ? combo->view()->objectName() : QStringLiteral("<null>"))
		    .arg(popup != nullptr ? popup->objectName() : QStringLiteral("<null>"))
		    .arg(combo->count());
		std::fprintf(stderr, "%s", geom_line.toUtf8().constData());
		std::fflush(stderr);
		if (QFile gf(QDir(dir).filePath(QStringLiteral("combo-popup-geom.txt"))); gf.open(QIODevice::WriteOnly | QIODevice::Text)) {
			gf.write(geom_line.toUtf8());
		}
		if (popup_separate && popup->width() > 0 && popup->height() > 0) {
			if (auto* l = popup->layout(); l != nullptr) {
				l->activate();
			}
			QImage popup_img(popup->size(), QImage::Format_ARGB32_Premultiplied);
			popup_img.fill(Qt::transparent);
			popup_img.setDevicePixelRatio(1.0);
			popup->render(&popup_img);
			popup_img.save(QDir(dir).filePath(QStringLiteral("launcher-display-combo-popup.png")));
			const QPoint rel = m_main_dialog->mapFromGlobal(popup_tl);
			QPainter     painter(&image);
			painter.drawImage(rel, popup_img);
		}
		image.save(QDir(dir).filePath(QStringLiteral("launcher-display-combo-open.png")));
		combo->hidePopup();
		QApplication::processEvents();
	}
	save(PAGE_MODS, QStringLiteral("mods"));
	if (m_experimental_page_index >= 0 && m_experimental_widget != nullptr) {
		m_experimental_widget->SetCurrentSubtab(0);
		m_experimental_widget->SetFirstSpoilerExpanded(false);
		save(m_experimental_page_index, QStringLiteral("experimental-graphics"));
		m_experimental_widget->SetFirstSpoilerExpanded(true);
		save(m_experimental_page_index, QStringLiteral("experimental-graphics-spoiler"));
		m_experimental_widget->SetFirstSpoilerExpanded(false);
		m_experimental_widget->SetCurrentSubtab(1);
		save(m_experimental_page_index, QStringLiteral("experimental-cutscenes"));
		m_experimental_widget->SetCurrentSubtab(2);
		save(m_experimental_page_index, QStringLiteral("experimental-cloth"));
		m_experimental_widget->SetCurrentSubtab(3);
		save(m_experimental_page_index, QStringLiteral("experimental-fabric"));
		m_experimental_widget->SetCurrentSubtab(4);
		save(m_experimental_page_index, QStringLiteral("experimental-particles"));
		m_experimental_widget->SetCurrentSubtab(5);
		save(m_experimental_page_index, QStringLiteral("experimental-diagnostics"));
	}
	save(PAGE_SHADERS, QStringLiteral("shaders"));
	m_ui->precompile_progress->setVisible(true);
	m_ui->precompile_pause_button->setVisible(true);
	m_ui->precompile_button->setText(tr("Continue precompiling"));
	PrecompileLine(QStringLiteral("PRECOMPILE_START total=10272 cached=0 old_journals=0"));
	PrecompileLine(QStringLiteral("PRECOMPILE_PROGRESS done=6420 total=10272 compute=1300 graphics=5120 eta_s=540 phase=compile"));
	save(PAGE_SHADERS, QStringLiteral("shaders-precompiling"));
	save(PAGE_ADVANCED, QStringLiteral("advanced"));
	save(PAGE_FIRST_START, QStringLiteral("first-start"));

	// The bug report on a sample log with this PC's real user, computer and temporary paths.
	const QDir sample(QDir(dir).filePath(QStringLiteral("bug-report-sample")));
	sample.mkpath(QStringLiteral("."));
	const auto sample_log = sample.filePath(QStringLiteral("kyty-20261023-170000.log"));
	if (QFile file(sample_log); file.open(QIODevice::WriteOnly | QIODevice::Text)) {
		const auto home = QDir::toNativeSeparators(QDir::homePath());
		QTextStream(&file) << "KytyPS5 Yōtei fork " << FORK_VERSION << " launcher, 2026-10-23T17:00:00\n"
		                   << "Emulator build: sample\n"
		                   << "Command: \"" << home << "\\Games\\KytyPS5\\kyty_emulator.exe\" \"--screen-width\" "
		                   << "\"3840\" \"--screen-height\" \"2160\" \"--user-name\" \"Erlou\" \"--user-id\" \"1000\" "
		                   << "\"--game\" \"D:\\Games\\PPSA26344\\eboot.bin\"\n\n"
		                   << "ENV_DEFAULT KYTY_SHADER_PRECOMPILE=1 source=code kind=config\n"
		                   << "Vulkan device: NVIDIA GeForce RTX 5070 Ti\n"
		                   << "pipeline cache: " << home << "\\Games\\KytyPS5\\_PipelineCache\\PPSA26344.bin\n"
		                   << "temp: " << QDir::toNativeSeparators(QDir::tempPath()) << "\\kyty_spirv.tmp\n"
		                   << "TEMP variable: " << qEnvironmentVariable("TEMP") << "\n"
		                   << "host: " << QSysInfo::machineHostName() << ", user Erlou signed in\n";
	}
	BugReport::Scrubber scrubber;
	scrubber.AddUserName(QStringLiteral("Erlou"));
	for (const auto& name: m_ui->widget->UserNames()) {
		scrubber.AddUserName(name);
	}
	auto files = BugReportFiles();
	files.append({QStringLiteral("logs/kyty-20261023-170000.log"), sample_log, {}});
	{
		BugReport::Dialog dialog(files, scrubber, m_main_dialog);
		dialog.show();
		if (auto* list = dialog.findChild<QTreeWidget*>(QStringLiteral("bug_report_files")); list != nullptr) {
			list->setCurrentItem(list->topLevelItem(list->topLevelItemCount() - 1)); // the sample log
		}
		grab(&dialog, QStringLiteral("bug-report"));
		dialog.SaveTo(QDir(dir).filePath(QStringLiteral("bug-report-sample.zip")));
		dialog.close();
	}

	const auto test_cache = QDir(dir).filePath(QStringLiteral("test-cache/_PipelineCache"));
	if (QDir(test_cache).exists()) {
		const auto cache = ListCacheFiles(test_cache);
		{
			QMessageBox box(QMessageBox::Question, tr("Clear cache"), ClearCacheQuestion(test_cache, cache),
			                QMessageBox::Yes | QMessageBox::No, m_main_dialog);
			box.show();
			grab(&box, QStringLiteral("clear-cache"));
		}
		const auto failed = MoveToTrash(cache.files);
		const auto left   = ListCacheFiles(test_cache);
		QFile      report(QDir(dir).filePath(QStringLiteral("clear-cache-test.txt")));
		if (report.open(QIODevice::WriteOnly | QIODevice::Text)) {
			QTextStream(&report) << "folder " << QDir::toNativeSeparators(test_cache) << "\nfiles " << cache.files.size()
			                     << " (" << cache.bytes << " bytes)\nmoved to the Recycle Bin "
			                     << cache.files.size() - failed.size() << "\nfailed " << failed.size() << "\nleft "
			                     << left.files.size() << "\n";
		}
	}
	QTimer::singleShot(0, qApp, &QApplication::quit);
}

void MainDialogPrivate::FindInterpreter() {
	// The picture mode looks for the emulator file the same way, but never starts it.
	const auto screenshot_dir = qEnvironmentVariable(SCREENSHOT_DIR_ENV);

	QDir search_dir(QApplication::applicationDirPath());
	m_emulator_path = search_dir.absoluteFilePath(EMULATOR_EXE);
	if (!QFile::exists(m_emulator_path)) {
		search_dir.cdUp();
		m_emulator_path = search_dir.absoluteFilePath(EMULATOR_EXE);
	}
	m_emulator = QFile::exists(m_emulator_path) ? Emulator::Found : Emulator::Missing;

	if (m_emulator == Emulator::Found && screenshot_dir.isEmpty()) {
		QProcess test;
		test.setProgram(m_emulator_path);
		test.start();
		test.waitForFinished();

		auto output = QString(test.readAllStandardOutput());
		auto lines  = output.split(QRegularExpression("[\r\n]"), Qt::SkipEmptyParts);

		if (lines.count() >= 2) {
			m_emulator_version = lines.at(0).startsWith("exe_name") ? lines.at(1) : lines.at(0);
			m_ui->row_version_description->setText(
			    tr("by %1 · emulator build %2").arg(QString::fromLatin1(FORK_AUTHOR), m_emulator_version));
		} else {
			m_emulator = Emulator::NoAnswer;
		}
	}

	// Without a working emulator the launcher stays open: Checks says what is wrong, PLAY and Precompile are off.
	const bool found = m_emulator == Emulator::Found;
	m_interpreter    = found ? m_emulator_path : QString();
	const QString runtime_dir =
	    found ? QFileInfo(m_emulator_path).absolutePath() : QApplication::applicationDirPath();
	m_ui->widget->SetRuntimeDirectory(runtime_dir);
#ifdef KYTY_LAUNCHER_DEV_PAGE
	if (m_dev_saves != nullptr) {
		m_dev_saves->SetRuntimeDir(runtime_dir);
	}
#endif
	m_ui->label_Interpreter->setText(found ? QDir::toNativeSeparators(m_emulator_path) : EmulatorCheck()->title);
	m_ui->label_settings_file->setText(m_ui->widget->GetSettingsFile());
	m_ui->label_log_folder->setText(found ? QDir::toNativeSeparators(LogDir()) : QStringLiteral("—"));
	m_ui->log_folder_button->setEnabled(found);

	if (!screenshot_dir.isEmpty()) {
		SaveScreenshots(screenshot_dir);
		return;
	}

	// Without any game the First start page asks for the game folder.
	ShowPage(PAGE_PLAY);
	Update();
}

static QString BoolArg(bool value) {
	return value ? QStringLiteral("true") : QStringLiteral("false");
}

static QPair<int, int> ResolveAutoResolution() {
	if (const QScreen* screen = QGuiApplication::primaryScreen(); screen != nullptr) {
		const qreal dpr    = screen->devicePixelRatio();
		const QSize size   = screen->size();
		const int   width  = qRound(static_cast<qreal>(size.width()) * dpr);
		const int   height = qRound(static_cast<qreal>(size.height()) * dpr);
		if (width > 0 && height > 0) {
			return {width, height};
		}
	}
	return {1920, 1080};
}

static QStringList CreateEmulatorArgs(const Configuration& info) {
	QStringList args;
	QString     width_arg;
	QString     height_arg;
	if (info.screen_resolution == Configuration::Resolution::Auto) {
		const auto [width, height] = ResolveAutoResolution();
		width_arg                  = QString::number(width);
		height_arg                 = QString::number(height);
	} else {
		const auto r = EnumToText(info.screen_resolution).split('x');
		if (r.size() != 2) {
			return {};
		}
		width_arg  = r.at(0);
		height_arg = r.at(1);
	}

	args << "--screen-width" << width_arg;
	args << "--screen-height" << height_arg;
	args << "--user-name" << info.user_name;
	args << "--user-id" << QString::number(info.user_id);
	if (!info.audio_input_device.isEmpty()) {
		args << "--mic" << info.audio_input_device;
	}
	if (!info.controller.color.isEmpty()) {
		args << "--controller-color" << info.controller.color;
	}
	args << "--controller-volume" << QString::number(info.controller.speaker_volume);
	args << "--controller-vibration" << QString::number(info.controller.vibration_intensity);
	args << "--present-mode" << EnumToText(info.present_mode);
	if (info.gpu_index >= 0) {
		args << "--gpu" << QString::number(info.gpu_index);
	}
	if (info.fullscreen_enabled) {
		args << "--fullscreen";
	}
	if (info.hide_cursor_enabled) {
		args << "--hide-cursor";
	}
	if (info.hdr_enabled) {
		args << "--hdr";
	}
	if (info.skip_notice_screen) {
		args << "--skip-notice-screen";
	}
	if (info.overlay_enabled) {
		args << "--perf-overlay";
	}
	args << "--readback-linear-images" << BoolArg(info.readback_linear_images);
	// (This fork's emulator: trophy toasts on by default, "--no-trophy-notifications" turns them off.)
	if (!info.trophy_enabled) {
		args << "--no-trophy-notifications";
	}
	// Both ways: the emulator's default is on, so "off" must be said.
	args << (info.tessellation_enabled ? "--tessellation" : "--no-tessellation");
	args << "--vblank-frequency" << QString::number(info.vblank_frequency);
	args << "--console-language" << QString::number(info.console_language);
	args << "--vulkan-validation" << BoolArg(info.vulkan_validation_enabled);
	args << "--shader-validation" << BoolArg(info.shader_validation_enabled);
	args << "--shader-optimization-type" << EnumToText(info.shader_optimization_type);
	args << "--shader-log-direction" << EnumToText(info.shader_log_direction);
	args << "--shader-log-folder" << info.shader_log_folder;
	args << "--command-buffer-dump" << BoolArg(info.command_buffer_dump_enabled);
	args << "--command-buffer-dump-folder" << info.command_buffer_dump_folder;
	args << "--printf-direction" << EnumToText(info.printf_direction);
	args << "--printf-output-file" << info.printf_output_file;
	if (info.profiler_enabled) {
		args << "--profile";
	}
	args << "--spirv-debug-printf" << "false";
	if (info.amd_cpu_enabled) {
		args << "--amd-cpu";
	}
#if defined(_WIN32)
	if (info.red_zone_protection_enabled) {
		args << "--redzone";
	}
#endif
	for (const auto& binding: info.host_input_mapping) {
		args << "--keymap" << binding;
	}
	if (info.renderdoc_enabled) {
		args << "--rd";
	}

	QString game = info.basedir;
	if (!info.elf.isEmpty() && !GameContent::IsArchive(info.basedir)) {
		game = QDir(info.basedir).filePath(info.elf);
	}
	args << "--game" << game;

	WriteDefaultMods(info.title_id, info.gameVersion);
	const auto patch_plan = Cheats::PlanPath(info.title_id);
	if (QFileInfo::exists(patch_plan)) {
		args << "--game-patch" << patch_plan;
	}

	return args;
}

#ifdef __linux__
static QString BashQuote(QString value) {
	value.replace('\'', "'\\''");
	return QStringLiteral("'") + value + QStringLiteral("'");
}

static bool CreateBashScript(const QString& interpreter, const QStringList& args,
                             const QString& file_name, const QString& log_file) {
	QFile file(file_name);
	if (file.open(QIODevice::WriteOnly | QIODevice::Text)) {
		QTextStream s(&file);

		s << "#!/bin/bash\n";
		s << BashQuote(interpreter);
		for (const auto& arg: args) {
			s << " " << BashQuote(arg);
		}
		if (!log_file.isEmpty()) {
			s << " 2>> " << BashQuote(log_file);
		}
		s << "\n";
		s << "echo Press any key...\n";
		s << "read -n1\n";

		file.close();

		return file.setPermissions(file.permissions() | QFile::ExeUser | QFile::ExeOwner |
		                           QFile::ExeGroup);
	}
	return false;
}

// Find a terminal and its command separator.
static bool FindTerminal(QString* program, QStringList* prefix) {
	struct TerminalSpec {
		const char* executable;
		const char* separator; // nullptr when the command follows immediately
	};

	static const TerminalSpec candidates[] = {
	    {"x-terminal-emulator", "-e"},
	    {"gnome-terminal", "--"},
	    {"konsole", "-e"},
	    {"xfce4-terminal", "-x"},
	    {"mate-terminal", "--"},
	    {"tilix", "-e"},
	    {"alacritty", "-e"},
	    {"kitty", nullptr},
	    {"foot", nullptr},
	    {"wezterm", "-e"},
	    {"urxvt", "-e"},
	    {"xterm", "-e"},
	};

	const auto try_candidate = [program, prefix](const QString& executable, const char* separator) {
		const auto resolved = QStandardPaths::findExecutable(executable);
		if (resolved.isEmpty()) {
			return false;
		}
		*program = resolved;
		prefix->clear();
		if (separator != nullptr) {
			*prefix << QString::fromLatin1(separator);
		}
		return true;
	};

	if (const auto from_env = qEnvironmentVariable("TERMINAL"); !from_env.isEmpty()) {
		// Reuse the known separator for an explicit terminal.
		const auto  env_name  = QFileInfo(from_env).fileName();
		const char* separator = "-e";
		for (const auto& candidate: candidates) {
			if (env_name == QLatin1String(candidate.executable)) {
				separator = candidate.separator;
				break;
			}
		}
		if (try_candidate(from_env, separator)) {
			return true;
		}
	}

	for (const auto& candidate: candidates) {
		if (try_candidate(QString::fromLatin1(candidate.executable), candidate.separator)) {
			return true;
		}
	}

	return false;
}
#endif

#if defined(_WIN32)
// Quote one token for cmd.exe so paths with spaces survive /K parsing.
static QString WinCmdQuote(QString value) {
	value.replace(QLatin1Char('"'), QStringLiteral("\\\""));
	return QLatin1Char('"') + value + QLatin1Char('"');
}

static QString BuildWinCmdKCommand(const QString& interpreter, const QStringList& args) {
	QString command = WinCmdQuote(QDir::toNativeSeparators(interpreter));
	for (const auto& arg: args) {
		command += QLatin1Char(' ');
		command += WinCmdQuote(arg);
	}
	return command;
}
#endif

void MainDialog::RunInterpreter(QProcess* process, const Configuration& info) {
	const auto& interpreter = m_p->GetInterpreter();

	QFileInfo f(interpreter);
	auto      dir = f.absoluteDir();

	auto args = CreateEmulatorArgs(info);
	if (args.isEmpty()) {
		QMessageBox::critical(this, tr("Error"), tr("Invalid emulator configuration"));
		QApplication::quit();
		return;
	}

	QString command = QDir::toNativeSeparators(interpreter);
	for (const auto& arg: args) {
		command += QStringLiteral(" \"") + arg + QLatin1Char('"');
	}
	const auto env      = m_p->GameEnvironment(info);
	const auto log_file = m_p->StartRunLog(command, env);
	process->setProcessEnvironment(env);

#ifdef __linux__
	auto bash_file_name = dir.filePath(KYTY_BASH_FILE);
	if (!CreateBashScript(interpreter, args, bash_file_name, log_file)) {
		QMessageBox::critical(this, tr("Error"), tr("Can't create file:\n") + bash_file_name);
		QApplication::quit();
		return;
	}

	{
		QString     terminal;
		QStringList terminal_prefix;
		// Pass the script as a file argument (not bash -c) so paths with spaces work.
		if (FindTerminal(&terminal, &terminal_prefix)) {
			process->setProgram(terminal);
			process->setArguments(terminal_prefix + QStringList {"bash", bash_file_name});
		} else {
			// Run without a terminal as a fallback.
			process->setProgram(QStringLiteral("bash"));
			process->setArguments({bash_file_name});
		}
	}
#elif defined(_WIN32)
	{
		// Use nativeArguments so Qt does not re-quote the /K command string.
		process->setProgram(CMD_EXE);
		process->setArguments({});
		// The emulator's stderr goes to the run log (its stdout stays in the console window).
		const auto redirect = log_file.isEmpty() ? QString() : QStringLiteral(" 2>>") + WinCmdQuote(QDir::toNativeSeparators(log_file));
		process->setNativeArguments(QStringLiteral("/K \"") + BuildWinCmdKCommand(interpreter, args) + redirect +
		                            QLatin1Char('"'));
	}
#else
	process->setProgram(interpreter);
	process->setArguments(args);
	if (!log_file.isEmpty()) {
		process->setStandardErrorFile(log_file, QIODevice::Append);
	}
#endif
	process->setWorkingDirectory(dir.path());
#if defined(_WIN32)
	process->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
		args->flags |= static_cast<uint32_t>(CREATE_NEW_CONSOLE);
		args->startupInfo->dwFlags &= ~static_cast<DWORD>(STARTF_USESTDHANDLES);
		args->startupInfo->dwFlags |= static_cast<DWORD>(STARTF_USECOUNTCHARS);
		args->startupInfo->dwXCountChars = CMD_X_CHARS;
		args->startupInfo->dwYCountChars = CMD_Y_CHARS;
		// args->startupInfo->dwFlags |= static_cast<DWORD>(STARTF_USEFILLATTRIBUTE);
		// args->startupInfo->dwFillAttribute =
		//     static_cast<DWORD>(BACKGROUND_BLUE) | static_cast<DWORD>(FOREGROUND_RED) |
		//     static_cast<DWORD>(FOREGROUND_INTENSITY);
	});
#endif
	process->start();
#if !defined(_WIN32)
	// Report immediate launch failures.
	if (!process->waitForStarted(5000)) {
		QMessageBox::critical(
		    this, tr("Error"),
		    tr("Failed to start:\n%1\n\n%2").arg(process->program(), process->errorString()));
		return;
	}
#endif
	process->waitForFinished(100);
}

QSize MainDialogPrivate::EffectiveDisplayResolution(const Configuration& info) const {
	switch (info.screen_resolution) {
	case Configuration::Resolution::R1280X720:  return QSize(1280, 720);
	case Configuration::Resolution::R1920X1080: return QSize(1920, 1080);
	case Configuration::Resolution::R2560X1440: return QSize(2560, 1440);
	case Configuration::Resolution::R3840X2160: return QSize(3840, 2160);
	case Configuration::Resolution::Auto:
	default:
		if (const auto* screen = m_main_dialog != nullptr ? m_main_dialog->screen() : QGuiApplication::primaryScreen();
		    screen != nullptr) {
			const auto dpr = screen->devicePixelRatio();
			const auto sz  = screen->size();
			return QSize(qRound(sz.width() * dpr), qRound(sz.height() * dpr));
		}
		return QSize(3840, 2160);
	}
}

void MainDialogPrivate::SyncDirect1440Plan(const Configuration& info) const {
	const auto* item = m_ui->widget->GetSelectedItem();
	if (item == nullptr) return;
	const auto title_id = item->GetInfo().title_id.trimmed().toUpper();
	const auto version  = item->GetInfo().gameVersion.trimmed();
	if (title_id != QLatin1String("PPSA26344") || version != QLatin1String("02.002.000")) return;
	const auto path = Cheats::PlanPath(title_id);
	QByteArray existing_data;
	if (QFile f(path); f.open(QIODevice::ReadOnly)) {
		existing_data = f.readAll();
	} else {
		return;
	}
	const auto root    = QJsonDocument::fromJson(existing_data).object();
	const auto catalog = ModsCatalog(title_id, version);
	const auto updated = ExperimentalGraphicsWidget::ApplyDirect1440State(root, catalog, EffectiveDisplayResolution(info));
	if (updated == root) return;
	(void)Cheats::SaveDocument(path, QJsonDocument(updated), existing_data);
}

static void ClearDetailedLogs(QProcessEnvironment& env) {
	for (const char* key: {"KYTY_TRACE_PERF", "KYTY_TRACE_FRAMETIME", "KYTY_TRACE_GPU_TIME",
	                       "KYTY_DETAIL_RESOURCES", "KYTY_WG_R8_LOG", "KYTY_BAR_STATS", "KYTY_SHADOW_WATCH",
	                       "KYTY_TRACE_GPU_TIME_MARKERS", "KYTY_TRACE_PERF_SAMPLE", "KYTY_SHADOW_WATCH_TEST"})
		env.remove(QString::fromLatin1(key));
}
static void ApplyPrecompileEnvironment(QProcessEnvironment* precompile_env, const Configuration& info,
                                       const QStringList& extra) {
	if (precompile_env && info.title_id == QLatin1String("PPSA26344") && info.gameVersion == QLatin1String("02.002.000"))
		ClearDetailedLogs(*precompile_env);
	if (precompile_env == nullptr || extra.contains(QStringLiteral("--export-hints"))) return;
	if (!precompile_env->contains(QStringLiteral("KYTY_PRECOMPILE_SYNTH_DEFAULT_SPEC"))) {
		precompile_env->insert(QStringLiteral("KYTY_PRECOMPILE_SYNTH_DEFAULT_SPEC"), QStringLiteral("1"));
	}
	if (!precompile_env->contains(QStringLiteral("KYTY_PRECOMPILE_SOFT_FAIL"))) {
		precompile_env->insert(QStringLiteral("KYTY_PRECOMPILE_SOFT_FAIL"), QStringLiteral("1"));
	}
	if (!precompile_env->contains(QStringLiteral("KYTY_PRECOMPILE_MAX_SPIRV_WORDS"))) {
		const bool yotei = info.title_id.trimmed().toUpper() == QLatin1String("PPSA26344") &&
		                   info.gameVersion.trimmed() == QLatin1String("02.002.000");
		precompile_env->insert(QStringLiteral("KYTY_PRECOMPILE_MAX_SPIRV_WORDS"),
		                       yotei ? QStringLiteral("800000") : QStringLiteral("350000"));
	}
	// Offline precompile builds the driver cache only: disable live game scene/hot preload.
	precompile_env->insert(QStringLiteral("KYTY_PSO_SCENE_PRELOAD"), QStringLiteral("0"));
	precompile_env->insert(QStringLiteral("KYTY_PSO_HOT_PRELOAD"), QStringLiteral("0"));
}

static QProcessEnvironment BuildGameEnvironmentCore(const Configuration& info, const QSize& eff_res,
                                                    const QProcessEnvironment& base_env,
                                                    bool precompile_on_start = true,
                                                    int  precompile_threads  = 0) {
	auto env = base_env;
	if (info.title_id == QLatin1String("PPSA26344") && info.gameVersion == QLatin1String("02.002.000")) {
		ClearDetailedLogs(env);
		env.insert(QStringLiteral("KYTY_BASIC_FRAME_STATS"), QStringLiteral("1"));
		env.insert(QStringLiteral("KYTY_TEST_DECAL_EMPTY"), QStringLiteral("1"));
		env.insert(QStringLiteral("KYTY_DIAG_VRAM_ANOMALY"), QStringLiteral("1"));
		env.insert(QStringLiteral("KYTY_DIAG_VRAM_ANOMALY_MIB"), QStringLiteral("256"));
	}
	if (!precompile_on_start) {
		// Off: no background compiles and no shader journals (Common::EnvDefaults has it on).
		env.insert(QStringLiteral("KYTY_SHADER_PRECOMPILE"), QStringLiteral("0"));
	}
	if (precompile_threads > 0) {
		env.insert(QStringLiteral("KYTY_SHADER_PRECOMPILE_THREADS"), QString::number(precompile_threads));
	}
	// Always clear inherited GFX Lead v3 keys so stale parent vars (especially SOFT_LIMIT) never leak.
	env.remove(QStringLiteral("KYTY_PERF_GFX_LEAD_SOFT_LIMIT"));
	env.remove(QStringLiteral("KYTY_PERF_GFX_LEAD_MODE"));
	env.remove(QStringLiteral("KYTY_PERF_GFX_LEAD_LIMIT"));
	env.remove(QStringLiteral("KYTY_PERF_PLAN_MARGIN"));

	// MOD (ASTRA-63 / unified 28.12): ensure single migrated patch plan is applied consistently for both Play and Precompile.
	WriteDefaultMods(info.title_id, info.gameVersion);
	if (const auto title_up = info.title_id.trimmed().toUpper();
	    title_up == QLatin1String("PPSA26344") && info.gameVersion.trimmed() == QLatin1String("02.002.000")) {
		const auto path = Cheats::PlanPath(title_up);
		if (QFile f(path); f.open(QIODevice::ReadOnly)) {
			const auto existing_data = f.readAll();
			f.close();
			const auto root          = QJsonDocument::fromJson(existing_data).object();
			const auto catalog       = ModsCatalog(title_up, info.gameVersion.trimmed());
			const auto updated       = ExperimentalGraphicsWidget::ApplyDirect1440State(root, catalog, eff_res);
			if (updated != root) {
				(void)Cheats::SaveDocument(path, QJsonDocument(updated), existing_data);
			}
		}
	}
	const auto catalog = ModsCatalog(info.title_id, info.gameVersion);
	QSet<QString> experimental_keys;
	for (const auto& cv: catalog.value(QStringLiteral("mods")).toArray()) {
		const auto co = cv.toObject();
		if (co.value(QStringLiteral("surface")).toString() == QLatin1String("experimental")) {
			experimental_keys.insert(co.value(QStringLiteral("key")).toString());
		}
	}
	if (QFile plan(Cheats::PlanPath(info.title_id)); plan.open(QIODevice::ReadOnly)) {
		QMap<QString, QPair<QString, QString>> applied_mod_env; // key -> (mod_key, value)
		bool                                   direct1440_active = false;
		for (const auto& value: QJsonDocument::fromJson(plan.readAll()).object().value(QStringLiteral("mods")).toArray()) {
			const auto mod = value.toObject();
			if (!mod.value(QStringLiteral("enabled")).toBool(true)) continue;
			const auto mod_key  = mod.value(QStringLiteral("key")).toString();
			const auto mod_name = mod.value(QStringLiteral("name")).toString();
			if (mod_key == QLatin1String("scaling_direct1440v2") &&
			    ExperimentalGraphicsWidget::IsDirect1440Eligible(eff_res)) {
				direct1440_active = true;
			}
			const auto vars = mod.value(QStringLiteral("env")).toObject();
			for (auto it = vars.begin(); it != vars.end(); ++it) {
				const auto k = it.key();
				const auto v = it.value().toString();
				if (k == QLatin1String("KYTY_PERF_GFX_LEAD_SOFT_LIMIT")) {
					continue;
				}
				if (k == QLatin1String("KYTY_DIAG_SKIP_CS_HASHES") && applied_mod_env.contains(k)) {
					QStringList   merged;
					QSet<QString> seen;
					for (const auto& raw: {applied_mod_env.value(k).second, v}) {
						for (const auto& tok: raw.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
							const auto t = tok.trimmed();
							if (!t.isEmpty() && !seen.contains(t)) {
								seen.insert(t);
								merged << t;
							}
						}
					}
					const auto union_val = merged.join(QLatin1Char(','));
					applied_mod_env.insert(k, {mod_key, union_val});
					env.insert(k, union_val);
					continue;
				}
				const bool expected_override = applied_mod_env.contains(k) &&
				                               applied_mod_env.value(k).first == QLatin1String("yotei_perf_pack") &&
				                               experimental_keys.contains(mod_key);
				if (applied_mod_env.contains(k) && applied_mod_env.value(k).second != v && !expected_override) {
					std::fprintf(stderr, "MOD_ENV_CONFLICT key=%s prev_mod=%s prev_val=%s new_mod=%s new_val=%s\n",
					             k.toUtf8().constData(), applied_mod_env.value(k).first.toUtf8().constData(),
					             applied_mod_env.value(k).second.toUtf8().constData(), mod_name.toUtf8().constData(),
					             v.toUtf8().constData());
				}
				applied_mod_env.insert(k, {mod_key, v});
				env.insert(k, v);
			}
		}
		if (direct1440_active) {
			env.insert(QStringLiteral("KYTY_PERF_DIRECT_RANGES"), QStringLiteral("0x2010000000-0x2015e00000"));
		}
	}
	env.remove(QStringLiteral("KYTY_PERF_GFX_LEAD_SOFT_LIMIT"));
	return env;
}

QProcessEnvironment MainDialogPrivate::GameEnvironment(const Configuration& info) const {
	auto env = BuildGameEnvironmentCore(info, EffectiveDisplayResolution(info), QProcessEnvironment::systemEnvironment(),
	                                    g_precompile_on_start, g_precompile_threads);
	// Always reset Streamline / Reflex / DLSS SR env keys so stale parent vars never leak across launches.
	env.remove(QStringLiteral("KYTY_DLSS_FG"));
	env.remove(QStringLiteral("KYTY_DLSS_FG_MULT"));
	env.remove(QStringLiteral("KYTY_STREAMLINE_DIR"));
	env.remove(QStringLiteral("KYTY_NVIDIA_REFLEX"));
	env.remove(QStringLiteral("KYTY_DLSS_SR"));
	env.remove(QStringLiteral("KYTY_DLSS_SR_MODE"));
	env.remove(QStringLiteral("KYTY_DLSS_QUALITY"));
	env.remove(QStringLiteral("KYTY_DLSS_DLL_DIR"));
	env.insert(QStringLiteral("KYTY_DLSS_PROBE"), QStringLiteral("0"));

	if (info.nvidia_reflex_mode != Configuration::NvidiaReflexMode::Off) {
		env.insert(QStringLiteral("KYTY_NVIDIA_REFLEX"), NvidiaReflexEnvValue(info.nvidia_reflex_mode));
	}

	// Decision 2-A routing:
	//  - DLSS FG ON + valid 6 Streamline DLLs -> Streamline owns FG + Reflex (+ SR if sl.dlss.dll+nvngx_dlss.dll exist).
	//  - Otherwise -> native VK_NV_low_latency2 Reflex (if requested) + existing _nvngx.dll DLSS SR bridge.
	const auto sl_check    = InspectStreamlineDirUi(info.streamline_dir);
	const bool use_sl_fg   = (info.dlss_fg_mode != Configuration::DlssFgMode::Off) && sl_check.fg_ready;
	if (use_sl_fg) {
		env.insert(QStringLiteral("KYTY_STREAMLINE_DIR"), QDir::toNativeSeparators(sl_check.resolved_bin_dir));
		env.insert(QStringLiteral("KYTY_DLSS_FG"), QStringLiteral("1"));
		env.insert(QStringLiteral("KYTY_DLSS_FG_MULT"), DlssFgMultEnvValue(info.dlss_fg_mode));
#ifdef KYTY_ENABLE_DLSS_NGX
		if (info.upscaler_mode == Configuration::UpscalerMode::Dlss && sl_check.sr_ready) {
			const auto qval = DlssQualityEnvValue(info.dlss_quality);
			env.insert(QStringLiteral("KYTY_DLSS_SR"), QStringLiteral("1"));
			env.insert(QStringLiteral("KYTY_DLSS_SR_MODE"), qval);
			env.insert(QStringLiteral("KYTY_DLSS_QUALITY"), qval);
		} else {
			env.insert(QStringLiteral("KYTY_DLSS_SR"), QStringLiteral("0"));
		}
#else
		env.insert(QStringLiteral("KYTY_DLSS_SR"), QStringLiteral("0"));
#endif
	} else {
		env.insert(QStringLiteral("KYTY_DLSS_FG"), QStringLiteral("0"));
		// The upscaler follows build support and the selected runtime folder.
#ifdef KYTY_ENABLE_DLSS_NGX
		if (info.upscaler_mode == Configuration::UpscalerMode::Dlss && HasNvngxDlssDll(info.dlss_dll_dir)) {
#else
		if (false) {
#endif
			const auto native_dir = QDir::toNativeSeparators(QDir::cleanPath(info.dlss_dll_dir.trimmed()));
			env.insert(QStringLiteral("KYTY_DLSS_SR"), QStringLiteral("1"));
			env.insert(QStringLiteral("KYTY_DLSS_QUALITY"), DlssQualityEnvValue(info.dlss_quality));
			env.insert(QStringLiteral("KYTY_DLSS_DLL_DIR"), native_dir);
#if defined(_WIN32)
			const auto normalize_win_path = [](QString p) {
				p = p.trimmed();
				if (p.size() >= 2 && p.startsWith(QLatin1Char('"')) && p.endsWith(QLatin1Char('"'))) {
					p = p.mid(1, p.size() - 2).trimmed();
				}
				p = QDir::toNativeSeparators(QDir::cleanPath(p));
				while (p.size() > 3 && (p.endsWith(QLatin1Char('\\')) || p.endsWith(QLatin1Char('/')))) {
					p.chop(1);
				}
				return p;
			};
			const auto target_norm  = normalize_win_path(native_dir);
			const auto current_path = env.value(QStringLiteral("PATH"));
			bool       path_present = false;
			for (const auto& entry: current_path.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
				if (normalize_win_path(entry).compare(target_norm, Qt::CaseInsensitive) == 0) {
					path_present = true;
					break;
				}
			}
			if (!path_present) {
				env.insert(QStringLiteral("PATH"),
				           current_path.isEmpty() ? native_dir : (native_dir + QLatin1Char(';') + current_path));
			}
#endif
		} else {
			env.insert(QStringLiteral("KYTY_DLSS_SR"), QStringLiteral("0"));
		}
	}
	return env;
}

QString MainDialogPrivate::StartRunLog(const QString& command, const QProcessEnvironment& env) const {
	const auto dir_path = LogDir();
	if (dir_path.isEmpty() || !QDir().mkpath(dir_path)) {
		return {};
	}
	const QDir dir(dir_path);
	const auto pattern = QString::fromLatin1(LOG_PREFIX) + QStringLiteral("*.log");
	const auto old     = dir.entryInfoList({pattern}, QDir::Files, QDir::Time);
	for (qsizetype i = LOG_KEEP - 1; i < old.size(); i++) {
		QFile::remove(old.at(i).absoluteFilePath());
	}
	const auto now  = QDateTime::currentDateTime();
	const auto path = dir.filePath(QString::fromLatin1(LOG_PREFIX) + now.toString(QStringLiteral("yyyyMMdd-HHmmss")) +
	                               QStringLiteral(".log"));
	QFile file(path);
	if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
		return {};
	}
	QStringList kyty_vars;
	for (const auto& key: env.keys()) {
		if (!key.startsWith(QStringLiteral("KYTY_"), Qt::CaseSensitive)) {
			continue;
		}
		if (key.contains(QStringLiteral("SECRET"), Qt::CaseInsensitive) ||
		    key.contains(QStringLiteral("TOKEN"), Qt::CaseInsensitive) ||
		    key.contains(QStringLiteral("PASSWORD"), Qt::CaseInsensitive)) {
			continue;
		}
		kyty_vars.append(key + QLatin1Char('=') + env.value(key));
	}
	kyty_vars.sort(Qt::CaseInsensitive);

	QTextStream out(&file);
	out << "KytyPS5 Y\xC5\x8Dtei fork " << FORK_VERSION << " launcher, " << now.toString(Qt::ISODate) << "\n"
	    << "Emulator build: " << m_emulator_version << "\n"
	    << "Command: " << command << "\n"
	    << "KYTY_* env (" << kyty_vars.size() << "): "
	    << (kyty_vars.isEmpty() ? QStringLiteral("(none)") : kyty_vars.join(QStringLiteral(" "))) << "\n\n";
	return path;
}

void MainDialog::WriteSettings(QSettings& s) {
	MainDialogPrivate::WriteSettings(s);
}

void MainDialog::ReadSettings(QSettings& s) {
	MainDialogPrivate::ReadSettings(s);
}

void MainDialog::resizeEvent(QResizeEvent* event) {
	emit Resize();
	QDialog::resizeEvent(event);
}

void MainDialogPrivate::WriteSettings(QSettings& s) {
	s.beginGroup(SETTINGS_MAIN_DIALOG);

	if (!g_last_geometry.isEmpty()) {
		s.setValue(SETTINGS_MAIN_LAST_GEOMETRY, g_last_geometry);
	}
	s.setValue(SETTINGS_CHECK_UPDATES, g_check_updates_on_startup);
	s.setValue(SETTINGS_PRECOMPILE_THREADS, g_precompile_threads);
	s.setValue(SETTINGS_PRECOMPILE_ON_START, g_precompile_on_start);
	s.remove(SETTINGS_PRECOMPILE_PROGRESS);
	s.beginGroup(SETTINGS_PRECOMPILE_PROGRESS);
	for (auto it = g_precompile_progress.constBegin(); it != g_precompile_progress.constEnd(); ++it) {
		s.setValue(it.key(), QStringLiteral("%1 %2").arg(it.value().first).arg(it.value().second));
	}
	s.endGroup();
	s.remove(QStringLiteral("PrecompileSavedKey"));
	s.beginGroup(QStringLiteral("PrecompileSavedKey"));
	for (auto it = g_precompile_saved_key.constBegin(); it != g_precompile_saved_key.constEnd(); ++it) {
		s.setValue(it.key(), it.value());
	}
	s.endGroup();
	s.beginGroup(QStringLiteral("ShaderSetup"));
	for (auto it = g_shader_setup.constBegin(); it != g_shader_setup.constEnd(); ++it) {
		s.setValue(it.key(), it.value());
	}
	s.endGroup();
	s.beginGroup(QStringLiteral("ShaderSetupHints"));
	for (auto it = g_shader_setup_hints.constBegin(); it != g_shader_setup_hints.constEnd(); ++it) {
		s.setValue(it.key(), it.value());
	}
	s.endGroup();

	s.endGroup();
}

void MainDialogPrivate::ReadSettings(QSettings& s) {
	s.beginGroup(SETTINGS_MAIN_DIALOG);

	g_last_geometry = s.value(SETTINGS_MAIN_LAST_GEOMETRY, g_last_geometry).toByteArray();
	g_check_updates_on_startup = s.value(SETTINGS_CHECK_UPDATES, false).toBool();
	g_precompile_threads       = std::clamp(s.value(SETTINGS_PRECOMPILE_THREADS, 0).toInt(), 0, 64);
	g_precompile_on_start      = s.value(SETTINGS_PRECOMPILE_ON_START, true).toBool();
	g_precompile_progress.clear();
	s.beginGroup(SETTINGS_PRECOMPILE_PROGRESS);
	for (const auto& title_id: s.childKeys()) {
		const auto parts = s.value(title_id).toString().split(QLatin1Char(' '));
		if (parts.size() == 2) {
			g_precompile_progress.insert(title_id, {parts.at(0).toLongLong(), parts.at(1).toLongLong()});
		}
	}
	s.endGroup();
	g_precompile_saved_key.clear();
	s.beginGroup(QStringLiteral("PrecompileSavedKey"));
	for (const auto& title_id: s.childKeys()) {
		g_precompile_saved_key.insert(title_id, s.value(title_id).toString());
	}
	s.endGroup();
	g_shader_setup.clear();
	s.beginGroup(QStringLiteral("ShaderSetup"));
	for (const auto& key: s.childKeys()) {
		g_shader_setup.insert(key, std::clamp(s.value(key).toInt(), 0, 2));
	}
	s.endGroup();
	g_shader_setup_hints.clear();
	s.beginGroup(QStringLiteral("ShaderSetupHints"));
	for (const auto& key: s.childKeys()) {
		g_shader_setup_hints.insert(key, s.value(key).toString());
	}
	s.endGroup();

	s.endGroup();
}

void MainDialogPrivate::Run() {
	m_running_item = m_ui->widget->GetSelectedItem();
	if (m_running_item == nullptr || m_interpreter.isEmpty()) {
		return;
	}

	// The first start of a game whose hints the package ships: its shaders are prepared from them first (the game and
	// a precompile use the same cache files), then the game starts by itself.
	const auto& running = m_running_item->GetInfo();
	if (const auto hints = FirstStartHints(running.title_id, running.gameVersion); !hints.isEmpty()) {
		m_first_start_hints.insert(m_running_item->GetInfo().title_id);
		m_running_item          = nullptr;
		m_play_after_precompile = true;
		ShowPage(PAGE_SHADERS);
		m_hints_file = hints;
		Precompile({QStringLiteral("--import-hints"), QDir::toNativeSeparators(hints)});
		return;
	}

	auto info = m_ui->widget->CreateConfiguration(*m_running_item);
	SyncDirect1440Plan(*info);
#ifdef KYTY_ENABLE_DLSS_NGX
	if (info->upscaler_mode == Configuration::UpscalerMode::Dlss && !HasNvngxDlssDll(info->dlss_dll_dir)) {
		const auto answer = QMessageBox::warning(
		    m_main_dialog, tr("DLSS unavailable"),
		    tr("DLSS could not be found in the selected folder.\n\n"
		       "Continue launching with FSR3 instead, or cancel and select the folder in Display & Graphics?"),
		    QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Yes);
		if (answer != QMessageBox::Yes) {
			m_running_item = nullptr;
			Update();
			return;
		}
	}
#endif

	m_running_item->SetRunning(true);
	m_lightbar.Stop();

	SwitchDisplayModeForGame(m_main_dialog, *info);
	m_main_dialog->RunInterpreter(&m_process, *info);
	if (m_process.state() == QProcess::NotRunning) {
		RestoreSavedDisplayMode();
	}

	Update();
}

// "1:02:03" or "12:34".
static QString FormatDuration(qint64 seconds) {
	seconds = std::max<qint64>(seconds, 0);
	const auto hours   = seconds / 3600;
	const auto minutes = (seconds / 60) % 60;
	const auto rest    = seconds % 60;
	if (hours > 0) {
		return QStringLiteral("%1:%2:%3")
		    .arg(hours)
		    .arg(minutes, 2, 10, QLatin1Char('0'))
		    .arg(rest, 2, 10, QLatin1Char('0'));
	}
	return QStringLiteral("%1:%2").arg(minutes).arg(rest, 2, 10, QLatin1Char('0'));
}

// The key=value fields of a PRECOMPILE_* line (kyty_emulator --precompile-only).
static QMap<QString, QString> PrecompileFields(const QString& line) {
	QMap<QString, QString> fields;
	for (const auto& part: line.split(QLatin1Char(' '), Qt::SkipEmptyParts)) {
		const auto separator = part.indexOf(QLatin1Char('='));
		if (separator > 0) {
			fields.insert(part.left(separator), part.mid(separator + 1));
		}
	}
	return fields;
}

// "17 840" (groups of three, as in the Figma progress line).
static QString GroupDigits(qint64 value) {
	auto text = QString::number(value);
	for (auto i = text.size() - 3; i > (value < 0 ? 1 : 0); i -= 3) {
		text.insert(i, QLatin1Char(' '));
	}
	return text;
}

// "~31 min left", "~1 h 5 min left", "< 1 min left"; negative: not known yet.
static QString EtaText(qint64 seconds) {
	if (seconds < 0) {
		return QObject::tr("estimating the time left");
	}
	const auto minutes = (seconds + 59) / 60;
	if (minutes <= 1) {
		return QObject::tr("< 1 min left");
	}
	if (minutes < 60) {
		return QObject::tr("~%1 min left").arg(minutes);
	}
	return QObject::tr("~%1 h %2 min left").arg(minutes / 60).arg(minutes % 60);
}

void MainDialogPrivate::ImportHints() {
	if (m_precompile.state() != QProcess::NotRunning || m_ui->widget->GetSelectedItem() == nullptr) {
		return;
	}
	const auto file = QFileDialog::getOpenFileName(m_main_dialog, tr("Import shader hints"),
	                                               QDir(HintsDir()).exists() ? HintsDir() : QDir::homePath(),
	                                               tr("Shader hints (*.kyhints);;All files (*)"));
	if (file.isEmpty()) {
		return;
	}
	m_hints_file = file;
	Precompile({QStringLiteral("--import-hints"), QDir::toNativeSeparators(file)});
}

void MainDialogPrivate::ExportHints() {
	const auto* item = m_ui->widget->GetSelectedItem();
	if (m_precompile.state() != QProcess::NotRunning || item == nullptr) {
		return;
	}
	const auto& info = item->GetInfo();
	QDir().mkpath(HintsDir());
	const auto suggested = QDir(HintsDir()).filePath(
        QStringLiteral("%1_%2.kyhints").arg(info.title_id.isEmpty() ? QStringLiteral("game") : info.title_id,
                                             info.gameVersion.isEmpty() ? QStringLiteral("shaders") : info.gameVersion));
	const auto file = QFileDialog::getSaveFileName(m_main_dialog, tr("Export shader hints"), suggested,
	                                               tr("Shader hints (*.kyhints)"));
	if (file.isEmpty()) {
		return;
	}
	m_hints_file = file;
	Precompile({QStringLiteral("--export-hints"), QDir::toNativeSeparators(file)});
}

void MainDialogPrivate::Precompile(const QStringList& extra) {
	if (m_precompile.state() != QProcess::NotRunning) {
		return;
	}
	if (extra.isEmpty()) {
		m_hints_file.clear();
	}
	m_precompile_hints.clear();

	auto* item = m_ui->widget->GetSelectedItem();
	if (item == nullptr) {
		return;
	}
	// "Precompile shaders" on a first start: the shipped hints are imported with it.
	if (const auto hints = FirstStartHints(item->GetInfo().title_id, item->GetInfo().gameVersion); extra.isEmpty() && !hints.isEmpty()) {
		m_first_start_hints.insert(item->GetInfo().title_id);
		m_hints_file = hints;
		Precompile({QStringLiteral("--import-hints"), QDir::toNativeSeparators(hints)});
		return;
	}
	auto info = m_ui->widget->CreateConfiguration(*item);
	auto args = CreateEmulatorArgs(*info);
	if (args.isEmpty()) {
		QMessageBox::critical(m_main_dialog, tr("Error"), tr("Invalid emulator configuration"));
		return;
	}
	// The same arguments as the game's run (the same device and settings, so the same pipelines), without the game.
	args << QStringLiteral("--precompile-only") << extra;
	if (g_precompile_threads > 0) {
		args << QStringLiteral("--precompile-threads") << QString::number(g_precompile_threads);
	}

	const QDir runtime_dir = QFileInfo(m_interpreter).absoluteDir();
	m_precompile.setProgram(m_interpreter);
	m_precompile.setArguments(args);
	m_precompile.setWorkingDirectory(runtime_dir.path());
	auto precompile_env = GameEnvironment(*info);
	ApplyPrecompileEnvironment(&precompile_env, *info, extra);
	m_precompile.setProcessEnvironment(precompile_env);
	m_precompile.setStandardErrorFile(runtime_dir.filePath(PRECOMPILE_LOG_FILE));
#if defined(_WIN32)
	m_precompile.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* process_args) {
		process_args->flags |= static_cast<uint32_t>(CREATE_NO_WINDOW);
	});
#endif

	m_precompile_stop_sent    = false;
	m_precompile_title        = info->title_id;
	m_precompile_profile_key  = PrecompileProfileKey(item);
	m_precompile_saved_before = g_precompile_progress.contains(info->title_id)
	                                ? std::optional<QPair<qint64, qint64>>(g_precompile_progress.value(info->title_id))
	                                : std::nullopt;
	m_precompile_cached       = 0;
	m_precompile_old          = 0;
	m_precompile_done.clear();
	m_ui->precompile_progress->setRange(0, 0); // busy until PRECOMPILE_START
	m_ui->precompile_progress->setVisible(true);
	m_ui->precompile_count->setVisible(false);
	m_ui->precompile_eta->setVisible(false);
	m_ui->precompile_status->setVisible(true);
	m_ui->precompile_status->setText(
	    m_play_after_precompile
	        ? tr("First start: preparing this game's shaders from the included hints (a few minutes). The game starts "
	             "when they are ready.")
	    : extra.contains(QStringLiteral("--import-hints"))
	        ? tr("Importing hints: looking for their shaders in the game files (can take a few minutes)...")
	    : extra.contains(QStringLiteral("--export-hints")) ? tr("Exporting hints...")
	                                                       : tr("Loading previously prepared effects..."));
	m_ui->precompile_pause_button->setText(tr("Pause"));
	m_precompile.start();
	Update();
}

void MainDialogPrivate::PausePrecompile() {
	if (m_precompile.state() == QProcess::NotRunning) {
		return;
	}
	if (!m_precompile_stop_sent) {
		// The emulator finishes the shaders it is compiling, saves the pipeline cache and exits.
		m_precompile_stop_sent = true;
		m_precompile.write("quit\n");
		m_ui->precompile_pause_button->setText(tr("Force stop"));
		m_ui->precompile_status->setVisible(true);
		m_ui->precompile_status->setText(
		    tr("Pausing: finishing the shaders being compiled (up to about a minute), then saving..."));
	} else {
		m_precompile.kill();
	}
}

void MainDialogPrivate::PrecompileOutput() {
	while (m_precompile.canReadLine()) {
		const auto line = QString::fromUtf8(m_precompile.readLine()).trimmed();
		if (line.startsWith(QLatin1String("PRECOMPILE_"))) {
			PrecompileLine(line);
		}
	}
}

void MainDialogPrivate::PrecompileLine(const QString& line) {
	const auto kind   = line.section(QLatin1Char(' '), 0, 0);
	const auto fields = PrecompileFields(line);
	if (kind == QLatin1String("PRECOMPILE_START")) {
		const int total     = fields.value(QStringLiteral("total")).toInt();
		m_precompile_cached = fields.value(QStringLiteral("cached")).toInt();
		m_precompile_old    = fields.value(QStringLiteral("old_journals")).toInt();
		m_ui->precompile_progress->setRange(0, std::max(total, 1));
		m_ui->precompile_progress->setValue(0);
		g_precompile_progress[m_precompile_title] = {m_precompile_cached, m_precompile_cached + total};
	} else if (kind == QLatin1String("PRECOMPILE_PROGRESS")) {
		const int  done  = fields.value(QStringLiteral("done")).toInt();
		const int  total = fields.value(QStringLiteral("total")).toInt();
		const auto phase = fields.value(QStringLiteral("phase"));
		const auto eta   = fields.value(QStringLiteral("eta_s")).toLongLong();
		m_ui->precompile_progress->setRange(0, std::max(total, 1));
		m_ui->precompile_progress->setValue(total == 0 ? 1 : done);
		m_ui->precompile_count->setText(tr("%1 / %2 shaders").arg(GroupDigits(done), GroupDigits(total)));
		m_ui->precompile_count->setVisible(true);
		m_ui->precompile_eta->setText(EtaText(eta));
		m_ui->precompile_eta->setVisible(phase == QLatin1String("compile"));
		// READY (ASTRA-63): never commit 100% (done == total) to persistent progress before PRECOMPILE_DONE saved=1.
		const qint64 uncommitted_done = (total > 0) ? std::min<qint64>(done, total - 1) : 0;
		g_precompile_progress[m_precompile_title] = {m_precompile_cached + uncommitted_done, m_precompile_cached + total};
		QStringList notes;
		if (phase == QLatin1String("stopping")) {
			notes << tr("Pausing: finishing the shaders being compiled (up to about a minute), then saving...");
		} else if (phase == QLatin1String("save")) {
			notes << tr("Saving prepared effects...");
		}
		if (m_precompile_cached > 0) {
			notes << tr("%1 compiled before.").arg(GroupDigits(m_precompile_cached));
		}
		if (m_precompile_old > 0) {
			notes << tr("%1 shader journal(s) from an older emulator version skipped.").arg(m_precompile_old);
		}
		m_ui->precompile_status->setText(notes.join(QLatin1Char(' ')));
		m_ui->precompile_status->setVisible(!notes.isEmpty());
	} else if (kind == QLatin1String("PRECOMPILE_DONE")) {
		m_precompile_done = fields;
	} else if (kind == QLatin1String("PRECOMPILE_HINTS")) {
		m_precompile_hints = fields;
	}
}

// The PRECOMPILE_HINTS line in words: what an import found, or why it was not used.
static QString HintsText(const QMap<QString, QString>& hints) {
	if (hints.isEmpty() || hints.value(QStringLiteral("kind")) != QLatin1String("import")) {
		return {};
	}
	if (hints.value(QStringLiteral("status")) != QLatin1String("ok")) {
		const auto reason = hints.value(QStringLiteral("reason"));
		if (reason == QLatin1String("other_emulator_version")) {
			return QObject::tr("Hints not used: they were made by another emulator version.");
		}
		if (reason == QLatin1String("other_shader_mode")) {
			return QObject::tr("Hints not used: they were made with other shader settings.");
		}
		if (reason == QLatin1String("other_game")) {
			return QObject::tr("Hints not used: they are for another game.");
		}
		if (reason == QLatin1String("other_version")) {
			return QObject::tr("Hints not used: they are for game version %1, your game is %2.")
			    .arg(hints.value(QStringLiteral("hints_version")), hints.value(QStringLiteral("game_version")));
		}
		return QObject::tr("Hints not used: this is not a shader hints file.");
	}
	return QObject::tr("Hints: %1 of %2 shaders found in your game files, %3 new.")
	    .arg(hints.value(QStringLiteral("found")), hints.value(QStringLiteral("hints")))
	    .arg(hints.value(QStringLiteral("added_compute")).toInt() + hints.value(QStringLiteral("added_stages")).toInt());
}

void MainDialogPrivate::PrecompileFinished(int exit_code, QProcess::ExitStatus exit_status) {
	PrecompileOutput();
	const auto status         = m_precompile_done.value(QStringLiteral("status"));
	const auto done           = m_precompile_done.value(QStringLiteral("done")).toInt();
	const auto total          = m_precompile_done.value(QStringLiteral("total")).toInt();
	const auto elapsed        = m_precompile_done.value(QStringLiteral("elapsed_s")).toLongLong();
	const bool save_confirmed = m_precompile_done.value(QStringLiteral("saved")) == QLatin1String("1");
	const bool save_bad       = !save_confirmed;
	const auto log_path       = QFileInfo(m_interpreter).absoluteDir().filePath(PRECOMPILE_LOG_FILE);
	QString    text;
	m_ui->precompile_eta->setVisible(false);
	if (status == QLatin1String("exported") || status == QLatin1String("export_failed")) {
		const auto& hints = m_precompile_hints;
		if (status == QLatin1String("exported")) {
			text = tr("Hints saved to %1: %2 shaders, %3 pipelines. The file holds no game code.")
			           .arg(QDir::toNativeSeparators(m_hints_file))
			           .arg(hints.value(QStringLiteral("compute")).toInt() + hints.value(QStringLiteral("stages")).toInt())
			           .arg(hints.value(QStringLiteral("pipelines")).toInt());
		} else if (hints.value(QStringLiteral("reason")) == QLatin1String("no_journal")) {
			text = tr("No hints to save yet: play the game first, the shaders it uses are recorded then.");
		} else {
			text = tr("Hints not saved: the file could not be written. Log: %1").arg(log_path);
		}
		m_ui->precompile_progress->setVisible(false);
		m_ui->precompile_count->setVisible(false);
		m_ui->precompile_status->setText(text);
		m_ui->precompile_status->setVisible(true);
		Update();
		return;
	}
	const bool save_ok             = save_confirmed && exit_status == QProcess::NormalExit && exit_code == 0;
	const bool completed_and_saved = (status == QLatin1String("complete")) && save_ok;
	const bool stopped_and_saved   = (status == QLatin1String("stopped")) && save_confirmed &&
	                                 exit_status == QProcess::NormalExit && (exit_code == 0 || exit_code == 3);
	const auto revert_unsaved_progress = [&]() {
		if (m_precompile_saved_before.has_value()) {
			g_precompile_progress[m_precompile_title] = *m_precompile_saved_before;
		} else {
			g_precompile_progress.remove(m_precompile_title);
		}
		g_precompile_saved_key.remove(m_precompile_title);
	};
	if (completed_and_saved) {
		text = total == 0 ? tr("Shaders ready: nothing new to compile (%1 compiled before).").arg(m_precompile_cached)
		                  : tr("Shaders ready: %1 compiled in %2.").arg(total).arg(FormatDuration(elapsed));
		m_ui->precompile_progress->setRange(0, 1);
		m_ui->precompile_progress->setValue(1);
		g_precompile_progress[m_precompile_title]  = {m_precompile_cached + total, m_precompile_cached + total};
		g_precompile_saved_key[m_precompile_title] = m_precompile_profile_key;
	} else if (status == QLatin1String("complete") && !save_ok) {
		// READY (ASTRA-63): never report 100% ready, keep unsaved progress, or auto-launch when save was not confirmed.
		revert_unsaved_progress();
		text = tr("Shaders compiled (%1), but saving prepared effects was not confirmed (exit code %2). Log: %3")
		           .arg(total)
		           .arg(exit_code)
		           .arg(log_path);
		m_ui->precompile_progress->setVisible(false);
	} else if (status == QLatin1String("stopped")) {
		if (stopped_and_saved) {
			text = tr("Paused: %1 of %2 done and saved. Continue precompiling goes on from there.").arg(done).arg(total);
			const qint64 capped_done = (total > 0) ? std::min<qint64>(done, total - 1) : done;
			g_precompile_progress[m_precompile_title] = {m_precompile_cached + capped_done, m_precompile_cached + total};
			g_precompile_saved_key.remove(m_precompile_title);
		} else {
			revert_unsaved_progress();
			text = tr("Paused at %1 of %2, but saving prepared effects failed. Log: %3")
			           .arg(done)
			           .arg(total)
			           .arg(log_path);
		}
	} else if (status == QLatin1String("unavailable")) {
		revert_unsaved_progress();
		text = m_precompile_done.value(QStringLiteral("reason")) == QLatin1String("precompile_off")
		           ? tr("Turn on shader preparation to use this option.")
		           : tr("Effect preparation is unavailable for this game or emulator version.");
		m_ui->precompile_progress->setVisible(false);
		m_ui->precompile_count->setVisible(false);
	} else {
		revert_unsaved_progress();
		text = exit_status == QProcess::CrashExit || m_precompile_stop_sent
		           ? tr("Precompile ended early; what was saved is kept. Log: %1").arg(log_path)
		           : tr("Precompile ended without finishing (exit code %1). Log: %2").arg(exit_code).arg(log_path);
	}
	if (save_bad && status != QLatin1String("complete") && status != QLatin1String("stopped")) {
		text += tr(" Saving prepared effects failed. Log: %1").arg(log_path);
	}
	if (const auto hints = HintsText(m_precompile_hints); !hints.isEmpty()) {
		text = hints + QLatin1Char(' ') + text;
	}
	m_ui->precompile_status->setText(text);
	m_ui->precompile_status->setVisible(true);
	// v0.1.6 first-start steps: an import that found the hints usable, then a precompile that finished AND saved.
	if (const auto key = ShippedHintsKey(m_ui->widget->GetSelectedItem()); !key.isEmpty()) {
		int step = ShaderSetupStep(m_ui->widget->GetSelectedItem()); // 0 when the steps were for another hints file
		if (m_precompile_hints.value(QStringLiteral("kind")) == QLatin1String("import") &&
		    m_precompile_hints.value(QStringLiteral("status")) == QLatin1String("ok")) {
			step = std::max(step, 1);
		}
		if (step >= 1 && completed_and_saved) step = 2;
		g_shader_setup[key]       = step;
		g_shader_setup_hints[key] = ShippedHintsId(key);
	}
	m_ui->widget->WriteSettings();
	Update();
	// Play on a first start: ONLY when shaders finished AND saved successfully (never after saved=0 / exit 4).
	if (std::exchange(m_play_after_precompile, false) && completed_and_saved) {
		Run();
	}
}

void MainDialogPrivate::Update() {
#ifdef KYTY_LAUNCHER_DEV_PAGE
	if (m_dev_saves != nullptr) {
		m_dev_saves->SetEmulatorRunning(m_process.state() != QProcess::NotRunning ||
		                                m_precompile.state() != QProcess::NotRunning);
	}
#endif
	const auto* item = m_ui->widget->GetSelectedItem();

	bool run_enabled = (m_process.state() == QProcess::NotRunning && item != nullptr && !m_interpreter.isEmpty());

	if (run_enabled) {
		const auto& info = item->GetInfo();
		auto        dir  = info.basedir;
		run_enabled      = !dir.isEmpty() && (QDir(dir).exists() || GameContent::IsArchive(dir));
	}

	// The game and a shader precompile use the same pipeline cache files: one at a time.
	const bool precompiling = m_precompile.state() != QProcess::NotRunning;
	if (!precompiling) {
		const auto progress = item != nullptr ? g_precompile_progress.value(item->GetInfo().title_id) : QPair<qint64, qint64> {};
		m_ui->precompile_button->setText(progress.first > 0 && progress.first < progress.second ? tr("Continue precompiling")
		                                                                                        : tr("Precompile shaders"));
	}
	// v0.1.6: with shipped hints, Precompile waits for their import and Play for a finished precompile.
	const int setup = ShaderSetupStep(item);
	{
		// v0.1.6: red frame until the shipped hints' shaders are prepared to the end, green when done.
		const QString state = ShippedHintsKey(item).isEmpty() ? QString() : (setup >= 2 ? QStringLiteral("done") : QStringLiteral("todo"));
		for (QWidget* button: {static_cast<QWidget*>(m_ui->precompile_button), static_cast<QWidget*>(m_ui->play_precompile_button)}) {
			if (button->property("shaderState").toString() != state) {
				button->setProperty("shaderState", state);
				button->style()->unpolish(button);
				button->style()->polish(button);
				button->update();
			}
		}
	}
	m_ui->precompile_button->setEnabled(!precompiling && run_enabled && setup >= 1);
	m_ui->hints_import_button->setEnabled(!precompiling && run_enabled);
	m_ui->hints_export_button->setEnabled(!precompiling && run_enabled);
	m_ui->precompile_pause_button->setVisible(precompiling);
	m_ui->play_precompile_button->setEnabled(precompiling || (run_enabled && setup >= 1));
	m_ui->precompile_threads->setEnabled(!precompiling);
	run_enabled = run_enabled && !precompiling && setup >= 2;

	m_ui->widget->SetRunEnabled(run_enabled);
	m_ui->play_button->setEnabled(run_enabled);
	UpdatePlaySummary(item);
	if (const int page = m_ui->pages->currentIndex(); page == PAGE_SHADERS) {
		UpdateCacheInfo();
	} else if (page == PAGE_DISPLAY || page == PAGE_CONTROLS) {
		LoadSettingsPages();
	}
	if (m_process.state() != QProcess::NotRunning) {
		m_lightbar.Stop();
		return;
	}
	m_lightbar.SetColor(m_ui->widget->GetGlobalControllerColor());
}

int MainDialog::MigrateProfileOnly(const QString& title_id, const QString& game_version) {
	WriteDefaultMods(title_id.trimmed().toUpper(), game_version.trimmed());
	return QFileInfo::exists(Cheats::PlanPath(title_id)) ? 0 : 1;
}

int MainDialog::VerifyExperimentalDryRun(const QString& report_path, const QString& old_profile_path) {
	QJsonObject report;
	QJsonArray  checks;
	int         failed = 0;

	auto record = [&](const QString& name, bool ok, const QString& detail = {}) {
		checks.append(QJsonObject {
		    {QStringLiteral("name"), name},
		    {QStringLiteral("ok"), ok},
		    {QStringLiteral("detail"), detail},
		});
		if (!ok) ++failed;
	};

	QTemporaryDir tmp;
	if (!tmp.isValid()) return 2;
	Cheats::SetPlanDirOverride(tmp.path());

    // Exercise the shipped dialog without touching the player's profile or loading a library.
    {
        MainDialog shell;
        auto* version = shell.findChild<QLabel*>(QStringLiteral("footer_version"));
        auto* about = shell.findChild<QLabel*>(QStringLiteral("label_Version"));
        record(QStringLiteral("release_version"), version && about &&
               version->text() == QString::fromLatin1(FORK_VERSION) &&
               about->text().endsWith(QString::fromLatin1(FORK_VERSION)), version ? version->text() : QString());
#ifndef KYTY_LAUNCHER_DEV_PAGE
        record(QStringLiteral("public_navigation"), !shell.findChild<QWidget*>(QStringLiteral("nav_developer")));
#endif
#ifdef KYTY_ENABLE_DLSS_NGX
        Configuration screen;
        screen.title_id = QStringLiteral("PPSA26344");
        screen.gameVersion = QStringLiteral("02.002.000");
        screen.screen_resolution = Configuration::Resolution::R1920X1080;
        screen.upscaler_mode = Configuration::UpscalerMode::Dlss;
        screen.dlss_dll_dir = tmp.path();
        auto sr = [&]() {return shell.m_p->GameEnvironment(screen).value(QStringLiteral("KYTY_DLSS_SR"));};
        bool fallback = sr() == QLatin1String("0");
        QFile marker(tmp.filePath(QStringLiteral("nvngx_dlss.dll")));
        bool ok = marker.open(QIODevice::WriteOnly);
        marker.close();
        bool dlss = ok && sr() == QLatin1String("1");
        screen.upscaler_mode = Configuration::UpscalerMode::Fsr3;
        record(QStringLiteral("public_upscaler_selection"), fallback && dlss && sr() == QLatin1String("0"));
#endif
    }

    QTreeWidget dummy_tree;
	auto make_item = [&](const QString& title, const QString& ver) {
		auto cfg = std::make_unique<Configuration>();
		cfg->title_id    = title;
		cfg->gameVersion = ver;
		cfg->name        = title;
		cfg->basedir     = tmp.path();
		cfg->game_path   = tmp.path();
		cfg->elf         = QStringLiteral("eboot.bin");
		cfg->screen_resolution = Configuration::Resolution::R1920X1080;
		return std::make_unique<ConfigurationItem>(std::move(cfg), &dummy_tree);
	};

	ExperimentalGraphicsWidget widget;
	widget.SetSuppressConfirmForTest(true);
	const QStringList subtabs = widget.SubtabIds();
	record(QStringLiteral("six_subtabs"),
	       subtabs == QStringList({QStringLiteral("graphics"), QStringLiteral("cutscenes"),
	                               QStringLiteral("diagnostics"), QStringLiteral("cloth"),
	                               QStringLiteral("fabric"), QStringLiteral("particles")}),
	       subtabs.join(QLatin1Char(',')));

	// 1. Clean profile (no _Patches/PPSA26344.json)
	const QString clean_plan = Cheats::PlanPath(QStringLiteral("PPSA26344"));
	QFile::remove(clean_plan);
	auto yotei_item = make_item(QStringLiteral("PPSA26344"), QStringLiteral("02.002.000"));
	auto base_env = QProcessEnvironment::systemEnvironment();
	base_env.insert(QStringLiteral("KYTY_PERF_GFX_LEAD_SOFT_LIMIT"), QStringLiteral("128"));
	base_env.insert(QStringLiteral("KYTY_PERF_GFX_LEAD_MODE"), QStringLiteral("hybrid"));
	base_env.insert(QStringLiteral("KYTY_PERF_GFX_LEAD_LIMIT"), QStringLiteral("512"));
	base_env.insert(QStringLiteral("KYTY_PERF_PLAN_MARGIN"), QStringLiteral("16"));

	const auto clean_env = BuildGameEnvironmentCore(yotei_item->GetInfo(), QSize(2560, 1440), base_env);
	widget.Refresh(yotei_item.get(), QSize(2560, 1440));
	record(QStringLiteral("clean_default_mode_a"),
	       widget.ControlValueForTest(QStringLiteral("gfx_lead_queue")) == QLatin1String("a") &&
	           clean_env.value(QStringLiteral("KYTY_PERF_GFX_LEAD_MODE")) == QLatin1String("hard") &&
	           clean_env.value(QStringLiteral("KYTY_PERF_GFX_LEAD_LIMIT")) == QLatin1String("256") &&
	           clean_env.value(QStringLiteral("KYTY_PERF_PLAN_MARGIN")) == QLatin1String("32") &&
	           !clean_env.contains(QStringLiteral("KYTY_PERF_GFX_LEAD_SOFT_LIMIT")),
	       QStringLiteral("ui=%1 mode=%2 limit=%3 pm=%4 soft_present=%5")
	           .arg(widget.ControlValueForTest(QStringLiteral("gfx_lead_queue")),
	                clean_env.value(QStringLiteral("KYTY_PERF_GFX_LEAD_MODE")),
	                clean_env.value(QStringLiteral("KYTY_PERF_GFX_LEAD_LIMIT")),
	                clean_env.value(QStringLiteral("KYTY_PERF_PLAN_MARGIN")),
	                clean_env.contains(QStringLiteral("KYTY_PERF_GFX_LEAD_SOFT_LIMIT")) ? QStringLiteral("1") : QStringLiteral("0")));
	record(QStringLiteral("clean_release_defaults"),
	       widget.ControlValueForTest(QStringLiteral("cut_economy")) == QLatin1String("true") &&
	           widget.ControlValueForTest(QStringLiteral("terrain_closeup_keep_gameplay")) == QLatin1String("true") &&
	           widget.ControlValueForTest(QStringLiteral("scaling_direct1440v2")) == QLatin1String("true") &&
	           widget.ControlValueForTest(QStringLiteral("skip_2_cutscene_surface_emitters")) == QLatin1String("true") &&
	           widget.ControlValueForTest(QStringLiteral("cloth_simulation")) == QLatin1String("npc") &&
	           widget.ControlValueForTest(QStringLiteral("cloth_cut_lite")) == QLatin1String("true") &&
	           clean_env.value(QStringLiteral("KYTY_CLOTH_CUT_LITE")) == QLatin1String("1") &&
	           clean_env.value(QStringLiteral("KYTY_PARTICLE_LIMIT_DIV")) == QLatin1String("8") &&
	           clean_env.value(QStringLiteral("KYTY_DIAG_SKIP_CS_HASHES")).split(QLatin1Char(',')).size() == 9 &&
	           widget.ControlValueForTest(QStringLiteral("shadow_watch")) == QLatin1String("false") &&
	           widget.ControlValueForTest(QStringLiteral("cloth_disable_all_collisions")) == QLatin1String("false") &&
	           widget.ControlValueForTest(QStringLiteral("particle_density")) == QLatin1String("stock") &&
	           widget.ControlValueForTest(QStringLiteral("particle_limit")) == QLatin1String("8") &&
	           clean_env.value(QStringLiteral("KYTY_BDA_AC")) == QLatin1String("4") &&
	           clean_env.value(QStringLiteral("KYTY_BAR_MIN_BLOCKS")) == QLatin1String("6") &&
	           clean_env.value(QStringLiteral("KYTY_PF28_VILLAGE")) == QLatin1String("1") &&
	           clean_env.value(QStringLiteral("KYTY_DIAG_VRAM_ANOMALY")) == QLatin1String("1"));

	auto plan_has_direct = [&]() {
		QFile plan(clean_plan);
		if (!plan.open(QIODevice::ReadOnly)) return -1;
		int count = 0;
		for (const auto& entry: QJsonDocument::fromJson(plan.readAll()).object().value(QStringLiteral("mods")).toArray()) {
			if (entry.toObject().value(QStringLiteral("key")).toString() == QLatin1String("scaling_direct1440v2")) ++count;
		}
		return count;
	};
	const bool active1440 = plan_has_direct() == 1;
	BuildGameEnvironmentCore(yotei_item->GetInfo(), QSize(3840, 2160), base_env);
	widget.Refresh(yotei_item.get(), QSize(3840, 2160));
	const bool paused4k = plan_has_direct() == 0;
	BuildGameEnvironmentCore(yotei_item->GetInfo(), QSize(2560, 1440), base_env);
	widget.Refresh(yotei_item.get(), QSize(2560, 1440));
	record(QStringLiteral("direct_output_resume"), active1440 && paused4k && plan_has_direct() == 1);
	const bool switched = widget.SetToggleForTest(QStringLiteral("cloth_cut_lite"), false) &&
	                      widget.SelectControlOptionForTest(QStringLiteral("particle_limit"), QStringLiteral("4"));
	const auto custom_env = BuildGameEnvironmentCore(yotei_item->GetInfo(), QSize(2560, 1440), base_env);
	widget.Refresh(yotei_item.get(), QSize(2560, 1440));
	record(QStringLiteral("saved_effect_choices"), switched &&
	       widget.ControlValueForTest(QStringLiteral("cloth_cut_lite")) == QLatin1String("false") &&
	       custom_env.value(QStringLiteral("KYTY_CLOTH_CUT_LITE")) != QLatin1String("1") &&
	       custom_env.value(QStringLiteral("KYTY_PARTICLE_LIMIT_DIV")) == QLatin1String("4"),
	       QStringLiteral("changed=%1 cloth=%2 limit=%3").arg(int(switched))
	           .arg(widget.ControlValueForTest(QStringLiteral("cloth_cut_lite")),
	                custom_env.value(QStringLiteral("KYTY_PARTICLE_LIMIT_DIV"))));
	widget.SetToggleForTest(QStringLiteral("cloth_cut_lite"), true);
	widget.SelectControlOptionForTest(QStringLiteral("particle_limit"), QStringLiteral("8"));

	// 2. Transitions D -> A -> 0 + persistence across WriteDefaultMods
	const bool d_ok = widget.SelectControlOptionForTest(QStringLiteral("gfx_lead_queue"), QStringLiteral("d"));
	const auto env_d = BuildGameEnvironmentCore(yotei_item->GetInfo(), QSize(2560, 1440), base_env);
	widget.Refresh(yotei_item.get(), QSize(2560, 1440));
	record(QStringLiteral("queue_d_128_8"),
	       d_ok && widget.ControlValueForTest(QStringLiteral("gfx_lead_queue")) == QLatin1String("d") &&
	           env_d.value(QStringLiteral("KYTY_PERF_GFX_LEAD_LIMIT")) == QLatin1String("128") &&
	           env_d.value(QStringLiteral("KYTY_PERF_PLAN_MARGIN")) == QLatin1String("8") &&
	           !env_d.contains(QStringLiteral("KYTY_PERF_GFX_LEAD_SOFT_LIMIT")));

	const bool a_ok = widget.SelectControlOptionForTest(QStringLiteral("gfx_lead_queue"), QStringLiteral("a"));
	const auto env_a = BuildGameEnvironmentCore(yotei_item->GetInfo(), QSize(2560, 1440), base_env);
	record(QStringLiteral("queue_d_to_a_resets_pm8"),
	       a_ok && env_a.value(QStringLiteral("KYTY_PERF_GFX_LEAD_LIMIT")) == QLatin1String("256") &&
	           env_a.value(QStringLiteral("KYTY_PERF_PLAN_MARGIN")) == QLatin1String("32") &&
	           !env_a.contains(QStringLiteral("KYTY_PERF_GFX_LEAD_SOFT_LIMIT")));

	const bool z_ok = widget.SelectControlOptionForTest(QStringLiteral("gfx_lead_queue"), QStringLiteral("0"));
	WriteDefaultMods(QStringLiteral("PPSA26344"), QStringLiteral("02.002.000"));
	const auto env_0 = BuildGameEnvironmentCore(yotei_item->GetInfo(), QSize(2560, 1440), base_env);
	widget.Refresh(yotei_item.get(), QSize(2560, 1440));
	record(QStringLiteral("queue_a_to_0_persists"),
	       z_ok && widget.ControlValueForTest(QStringLiteral("gfx_lead_queue")) == QLatin1String("0") &&
	           env_0.value(QStringLiteral("KYTY_PERF_GFX_LEAD_LIMIT")) == QLatin1String("0") &&
	           env_0.value(QStringLiteral("KYTY_PERF_PLAN_MARGIN")) == QLatin1String("32") &&
	           !env_0.contains(QStringLiteral("KYTY_PERF_GFX_LEAD_SOFT_LIMIT")),
	       QStringLiteral("z=%1 ui=%2 lim=%3 pm=%4")
	           .arg(int(z_ok))
	           .arg(widget.ControlValueForTest(QStringLiteral("gfx_lead_queue")),
	                env_0.value(QStringLiteral("KYTY_PERF_GFX_LEAD_LIMIT")),
	                env_0.value(QStringLiteral("KYTY_PERF_PLAN_MARGIN"))));

	// 3. Emulator launch args check (no actual game start)
	const auto emu_args = CreateEmulatorArgs(yotei_item->GetInfo());
	record(QStringLiteral("emulator_args_nonempty"), !emu_args.isEmpty(), emu_args.join(QLatin1Char(' ')));

	// Check the actual widgets and the environment after saving and reopening.
	auto* tabs = widget.findChild<QTabWidget*>(QStringLiteral("experimental_tabs"));
	QStringList copy;
	if (tabs) {
		for (int i=0; i<tabs->count(); ++i) {
			tabs->setCurrentIndex(i);
			copy << tabs->tabText(i);
		}
	}
	for (auto* lbl : widget.findChildren<QLabel*>()) copy << lbl->text();
	for (auto* box : widget.findChildren<QComboBox*>())
		for (int i=0; i<box->count(); ++i) copy << box->itemText(i);
	for (auto* btn : widget.findChildren<QAbstractButton*>()) copy << btn->text();
	for (auto* txt : widget.findChildren<QPlainTextEdit*>()) copy << txt->toPlainText();
	auto corpus = copy.join(QLatin1Char('\n'));
	record(QStringLiteral("english_effects"),
	       tabs && tabs->count()==6 && tabs->tabText(5)==QLatin1String("Debug") &&
	       corpus.contains(QStringLiteral("New particle density")) && corpus.contains(QStringLiteral("Sun shadow detail")) &&
	       !corpus.contains(QRegularExpression(QStringLiteral("[\\x{0400}-\\x{04ff}]|KYTY_|0x[0-9a-fA-F]+|[0-9a-fA-F]{12}|CLOTH_|_Patches|GFX Lead"))),corpus);
	for (const auto& pair: {qMakePair("debug_frame","KYTY_TRACE_FRAMETIME"),qMakePair("debug_cpu","KYTY_TRACE_PERF"),
	                       qMakePair("debug_gpu","KYTY_TRACE_GPU_TIME"),qMakePair("debug_resources","KYTY_DETAIL_RESOURCES"),
	                       qMakePair("shadow_watch","KYTY_SHADOW_WATCH")}) {
		auto id=QString::fromLatin1(pair.first), k=QString::fromLatin1(pair.second);
		auto polluted=base_env;
		polluted.insert(k,QStringLiteral("1"));
		bool ok = clean_env.value(k)!=QLatin1String("1") && widget.SetToggleForTest(id,true);
		widget.Refresh(yotei_item.get(),QSize(2560,1440));
		auto enabled=BuildGameEnvironmentCore(yotei_item->GetInfo(),QSize(2560,1440),base_env);
		ok = ok && widget.ControlValueForTest(id)==QLatin1String("true") && enabled.value(k)==QLatin1String("1");
		ApplyPrecompileEnvironment(&enabled,yotei_item->GetInfo(),{});
		ok = ok && !enabled.contains(k);
		widget.SetToggleForTest(id,false);
		widget.Refresh(yotei_item.get(),QSize(2560,1440));
		auto disabled=BuildGameEnvironmentCore(yotei_item->GetInfo(),QSize(2560,1440),polluted);
		record(id,ok && disabled.value(k)!=QLatin1String("1") && disabled.value(QStringLiteral("KYTY_BASIC_FRAME_STATS"))==QLatin1String("1") &&
		       disabled.value(QStringLiteral("KYTY_DIAG_VRAM_ANOMALY"))==QLatin1String("1"));
	}
	// 4. Dependent control locking + ui_state preservation + isolated tab resets
	widget.SetToggleForTest(QStringLiteral("cloth_contacts"), true);
	widget.SetToggleForTest(QStringLiteral("cloth_no_edge_collisions"), true);
	widget.SelectControlOptionForTest(QStringLiteral("fabric_plane_offset"), QStringLiteral("0"));
	widget.SetToggleForTest(QStringLiteral("cloth_disable_all_collisions"), true);
	const bool locks_ok = !widget.ControlEnabledForTest(QStringLiteral("cloth_contacts")) &&
	                      !widget.ControlEnabledForTest(QStringLiteral("cloth_no_edge_collisions")) &&
	                      !widget.ControlEnabledForTest(QStringLiteral("fabric_plane_offset"));
	widget.Refresh(yotei_item.get(), QSize(2560, 1440));
	widget.SetToggleForTest(QStringLiteral("cloth_disable_all_collisions"), false);
	const bool restored_ok = widget.ControlEnabledForTest(QStringLiteral("cloth_contacts")) &&
	                         widget.ControlValueForTest(QStringLiteral("cloth_contacts")) == QLatin1String("true") &&
	                         widget.ControlValueForTest(QStringLiteral("cloth_no_edge_collisions")) == QLatin1String("true") &&
	                         widget.ControlValueForTest(QStringLiteral("fabric_plane_offset")) == QLatin1String("0");
	record(QStringLiteral("collision_dependent_lock_and_restore"), locks_ok && restored_ok);

	widget.SelectControlOptionForTest(QStringLiteral("cloth_solver_iterations"), QStringLiteral("cap_2"));
	const bool iter_locks_override = !widget.ControlEnabledForTest(QStringLiteral("cloth_ignore_actor_overrides"));
	const bool pdens_locks_cut = !widget.ControlEnabledForTest(QStringLiteral("particle_density_cut"));
	widget.SelectControlOptionForTest(QStringLiteral("particle_density"), QStringLiteral("50"));
	const bool pdens_unlocks_cut = widget.ControlEnabledForTest(QStringLiteral("particle_density_cut"));
	widget.SetToggleForTest(QStringLiteral("particle_density_cut"), true);
	widget.ResetSubtabForTest(QStringLiteral("cloth"));
	const bool reset_cloth_isolated =
	    widget.ControlValueForTest(QStringLiteral("cloth_solver_iterations")) == QLatin1String("stock") &&
	    widget.ControlValueForTest(QStringLiteral("particle_density")) == QLatin1String("50") &&
	    widget.ControlValueForTest(QStringLiteral("fabric_plane_offset")) == QLatin1String("0");
	record(QStringLiteral("dependent_locks_and_isolated_reset"),
	       iter_locks_override && pdens_locks_cut && pdens_unlocks_cut && reset_cloth_isolated);

	// 5. Cloth preset Physics Off applies both global zero and skip extra colliders
	widget.ApplyClothPresetForTest(QStringLiteral("physics_off"));
	record(QStringLiteral("cloth_preset_physics_off"),
	       widget.ControlValueForTest(QStringLiteral("cloth_simulation")) == QLatin1String("zero") &&
	           widget.ControlValueForTest(QStringLiteral("cloth_contacts")) == QLatin1String("true"));

	// 6. Diagnostic override mod (disable_pf28) changes env cleanly
	widget.SetToggleForTest(QStringLiteral("disable_pf28"), true);
	const auto env_pf0 = BuildGameEnvironmentCore(yotei_item->GetInfo(), QSize(2560, 1440), base_env);
	record(QStringLiteral("disable_pf28_override"),
	       env_pf0.value(QStringLiteral("KYTY_PF28_VILLAGE")) == QLatin1String("0"));

	// 7. Old profile migration (with custom cheat preserved)
	if (!old_profile_path.isEmpty() && QFileInfo::exists(old_profile_path)) {
		QFile src(old_profile_path);
		if (src.open(QIODevice::ReadOnly)) {
			auto root = QJsonDocument::fromJson(src.readAll()).object();
			auto mods = root.value(QStringLiteral("mods")).toArray();
			mods.append(QJsonObject {
			    {QStringLiteral("name"), QStringLiteral("Custom User Cheat Test")},
			    {QStringLiteral("enabled"), true},
			});
			root.insert(QStringLiteral("mods"), mods);
			const QString dst = Cheats::PlanPath(QStringLiteral("PPSA26344"));
			QDir().mkpath(QFileInfo(dst).absolutePath());
			QFile out(dst);
			if (out.open(QIODevice::WriteOnly)) {
				out.write(QJsonDocument(root).toJson());
				out.close();
			}
			const auto mig_env = BuildGameEnvironmentCore(yotei_item->GetInfo(), QSize(2560, 1440), base_env);
			widget.Refresh(yotei_item.get(), QSize(2560, 1440));
			QFile verify_f(dst);
			verify_f.open(QIODevice::ReadOnly);
			const auto mig_root = QJsonDocument::fromJson(verify_f.readAll()).object();
			bool has_custom = false;
			bool has_direct = false;
			for (const auto& mv: mig_root.value(QStringLiteral("mods")).toArray()) {
				const auto mo = mv.toObject();
				if (mo.value(QStringLiteral("name")).toString() == QLatin1String("Custom User Cheat Test")) has_custom = true;
				if (mo.value(QStringLiteral("key")).toString() == QLatin1String("scaling_direct1440v2")) has_direct = true;
			}
			record(QStringLiteral("old_profile_migration"),
			       has_custom && has_direct &&
			           widget.ControlValueForTest(QStringLiteral("cloth_simulation")) == QLatin1String("npc") &&
			           widget.ControlValueForTest(QStringLiteral("cloth_solver_iterations")) == QLatin1String("cap_2") &&
			           widget.ControlValueForTest(QStringLiteral("gfx_lead_queue")) == QLatin1String("a") &&
			           mig_env.value(QStringLiteral("KYTY_PERF_GFX_LEAD_LIMIT")) == QLatin1String("256") &&
			           mig_root.value(QStringLiteral("ui_state")).toObject().value(QStringLiteral("scaling_direct1440v2_wanted")).toBool(false),
			       QStringLiteral("custom=%1 direct=%2 cloth=%3 iter=%4 q=%5")
			           .arg(int(has_custom))
			           .arg(int(has_direct))
			           .arg(widget.ControlValueForTest(QStringLiteral("cloth_simulation")),
			                widget.ControlValueForTest(QStringLiteral("cloth_solver_iterations")),
			                widget.ControlValueForTest(QStringLiteral("gfx_lead_queue"))));
		}
	}

	// 8. Other game isolation + precompile word limits (800000 vs 350000 vs user override)
	auto other_item = make_item(QStringLiteral("CUSA00000"), QStringLiteral("01.00"));
	widget.Refresh(other_item.get(), QSize(1920, 1080));
	const auto other_env = BuildGameEnvironmentCore(other_item->GetInfo(), QSize(1920, 1080), base_env);
	record(QStringLiteral("other_game_isolated"),
	       !widget.ControlEnabledForTest(QStringLiteral("gfx_lead_queue")) &&
	           !other_env.contains(QStringLiteral("KYTY_PERF_GFX_LEAD_LIMIT")) &&
	           !other_env.contains(QStringLiteral("KYTY_BDA_AC")));

	auto p_yotei = QProcessEnvironment::systemEnvironment();
	p_yotei.remove(QStringLiteral("KYTY_PRECOMPILE_MAX_SPIRV_WORDS"));
	ApplyPrecompileEnvironment(&p_yotei, yotei_item->GetInfo(), {});

	auto p_other = QProcessEnvironment::systemEnvironment();
	p_other.remove(QStringLiteral("KYTY_PRECOMPILE_MAX_SPIRV_WORDS"));
	ApplyPrecompileEnvironment(&p_other, other_item->GetInfo(), {});

	auto p_user = QProcessEnvironment::systemEnvironment();
	p_user.insert(QStringLiteral("KYTY_PRECOMPILE_MAX_SPIRV_WORDS"), QStringLiteral("500000"));
	ApplyPrecompileEnvironment(&p_user, yotei_item->GetInfo(), {});

	record(QStringLiteral("precompile_word_limits"),
	       p_yotei.value(QStringLiteral("KYTY_PRECOMPILE_MAX_SPIRV_WORDS")) == QLatin1String("800000") &&
	           p_other.value(QStringLiteral("KYTY_PRECOMPILE_MAX_SPIRV_WORDS")) == QLatin1String("350000") &&
	           p_user.value(QStringLiteral("KYTY_PRECOMPILE_MAX_SPIRV_WORDS")) == QLatin1String("500000"),
	       QStringLiteral("yotei=%1 other=%2 user=%3")
	           .arg(p_yotei.value(QStringLiteral("KYTY_PRECOMPILE_MAX_SPIRV_WORDS")),
	                p_other.value(QStringLiteral("KYTY_PRECOMPILE_MAX_SPIRV_WORDS")),
	                p_user.value(QStringLiteral("KYTY_PRECOMPILE_MAX_SPIRV_WORDS"))));

	Cheats::SetPlanDirOverride({});
	report.insert(QStringLiteral("passed"), checks.size() - failed);
	report.insert(QStringLiteral("failed"), failed);
	report.insert(QStringLiteral("checks"), checks);

	QFile rf(report_path);
	if (rf.open(QIODevice::WriteOnly)) {
		rf.write(QJsonDocument(report).toJson(QJsonDocument::Indented));
		rf.close();
	}
	return failed == 0 ? 0 : 1;
}

#include "mainDialog.moc"
