// Modified 2026-12-20: M00-A/B/C Save Manager UI + SceneMemory + strict ZIP limits (GPL-2.0-only).
#ifdef KYTY_LAUNCHER_DEV_PAGE

#include "devSaveManagerWidget.h"

#include "devSaveManagerCore.h"
#include "launcherTheme.h"
#include "launcherWidgets.h"

#include <QAbstractItemView>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProcess>
#include <QProcessEnvironment>
#include <QPushButton>
#include <QScrollArea>
#include <QSettings>
#include <QStringList>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QUrl>
#include <QVBoxLayout>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace {

constexpr char TITLE_ID[]              = "PPSA26344";
constexpr char SAVE_ROOT_NAME[]        = "_SaveData";
constexpr char PROFILES_ROOT_NAME[]    = "_SaveDataProfiles";
constexpr char BACKUP_ORIGINAL_NAME[]  = "_backup_original";
constexpr char BACKUP_LAST_NAME[]      = "_backup_last";
constexpr char STAGING_EXTRACT_NAME[]  = "_staging_extract";
constexpr char BACKUP_MANIFEST_NAME[]  = "_backup_manifest.json";
constexpr char BACKUP_PREFIX[]         = "_backup_";
constexpr char SCE_SDMEMORY_NAME[]     = "sce_sdmemory";
constexpr char DEFAULT_SCENE_SAVES[]   = "Yotei-Scene-Saves";

constexpr int ROLE_ITEM_KIND = Qt::UserRole;     // "zip" | "dir"
constexpr int ROLE_ITEM_PATH = Qt::UserRole + 1; // absolute path to .zip or directory
constexpr int ROLE_ITEM_NAME = Qt::UserRole + 2; // display/profile name

bool IsReparseOrSymlink(const QFileInfo& entry) {
	if (entry.isSymLink() || entry.isSymbolicLink()) {
		return true;
	}
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
	if (entry.isJunction()) {
		return true;
	}
#endif
#if defined(_WIN32)
	const std::wstring wpath = QDir::toNativeSeparators(entry.absoluteFilePath()).toStdWString();
	const DWORD        attrs = GetFileAttributesW(wpath.c_str());
	if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
		return true;
	}
#endif
	return false;
}

bool HasTraversalSegment(const QString& raw_path) {
	QString normalized = raw_path;
	normalized.replace(QLatin1Char('\\'), QLatin1Char('/'));
	const auto parts = normalized.split(QLatin1Char('/'), Qt::SkipEmptyParts);
	for (const auto& part: parts) {
		if (part == QLatin1String("..")) {
			return true;
		}
	}
	return false;
}

QString NormalizeAbsolutePath(const QString& path) {
	QFileInfo info(path);
	QString   resolved = info.exists() ? info.canonicalFilePath() : QString();
	if (resolved.isEmpty()) {
		resolved = QDir::cleanPath(info.absoluteFilePath());
	}
	resolved = QDir::fromNativeSeparators(resolved);
	while (resolved.size() > 1 && resolved.endsWith(QLatin1Char('/'))) {
		if (resolved.size() == 3 && resolved.at(1) == QLatin1Char(':')) {
			break;
		}
		resolved.chop(1);
	}
	return resolved;
}

qint64 EntrySizeBytes(const QFileInfo& entry, int depth = 0) {
	if (depth > 8 || IsReparseOrSymlink(entry)) {
		return 0;
	}
	if (entry.isFile()) {
		return entry.size();
	}
	if (!entry.isDir()) {
		return 0;
	}
	qint64     total = 0;
	const QDir dir(entry.absoluteFilePath());
	const auto children = dir.entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
	for (const auto& child: children) {
		total += EntrySizeBytes(child, depth + 1);
	}
	return total;
}

QString FormatBytes(qint64 bytes) {
	if (bytes < 1024) {
		return QStringLiteral("%1 B").arg(bytes);
	}
	const double kib = static_cast<double>(bytes) / 1024.0;
	if (kib < 1024.0) {
		return QStringLiteral("%1 KiB").arg(kib, 0, 'f', 1);
	}
	const double mib = kib / 1024.0;
	return QStringLiteral("%1 MiB").arg(mib, 0, 'f', 2);
}

bool IsSlotEntryName(const QString& name) {
	return name.startsWith(QStringLiteral("suckerpunchAuto"), Qt::CaseInsensitive) ||
	       name.startsWith(QStringLiteral("suckerpunchUser"), Qt::CaseInsensitive);
}

bool IsKeepMetadataName(const QString& name) {
	return name.compare(QString::fromLatin1(SCE_SDMEMORY_NAME), Qt::CaseInsensitive) == 0;
}

bool IsInternalProfileDir(const QString& name) {
	return DevSaveCore::IsReservedInternalName(name.toStdString());
}

bool RemoveEntrySafe(const QString& entry_path, const QString& allowed_root, QString* error_out) {
	if (!DevSaveManagerWidget::IsPathStrictlyInside(allowed_root, entry_path)) {
		if (error_out != nullptr) {
			*error_out = QStringLiteral("Refused to remove path outside allowed root: %1").arg(entry_path);
		}
		return false;
	}
	QFileInfo info(entry_path);
	if (!info.exists() && !info.isSymLink()) {
		return true;
	}
	if (info.isDir() && !IsReparseOrSymlink(info)) {
		QDir dir(entry_path);
		if (!dir.removeRecursively()) {
			if (error_out != nullptr) {
				*error_out = QStringLiteral("Failed to remove directory: %1").arg(entry_path);
			}
			return false;
		}
		return true;
	}
	if (!QFile::remove(entry_path)) {
		if (error_out != nullptr) {
			*error_out = QStringLiteral("Failed to remove file: %1").arg(entry_path);
		}
		return false;
	}
	return true;
}

bool ClearDirectorySafe(const QString& dir_path, const QString& allowed_root, QString* error_out) {
	if (!DevSaveManagerWidget::IsPathStrictlyInside(allowed_root, dir_path)) {
		if (error_out != nullptr) {
			*error_out = QStringLiteral("Refused to clear directory outside allowed root: %1").arg(dir_path);
		}
		return false;
	}
	QDir dir(dir_path);
	if (!dir.exists()) {
		return true;
	}
	const auto entries = dir.entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
	for (const auto& entry: entries) {
		if (!RemoveEntrySafe(entry.absoluteFilePath(), allowed_root, error_out)) {
			return false;
		}
	}
	return true;
}

bool ExtractZipSafe(const QString& zip_path, const QString& dest_dir, const QString& allowed_root, QString* error_out) {
	if (!DevSaveManagerWidget::IsPathStrictlyInside(allowed_root, dest_dir)) {
		if (error_out != nullptr) {
			*error_out = QStringLiteral("Refused to extract outside allowed root.");
		}
		return false;
	}
	if (!QDir().mkpath(dest_dir)) {
		if (error_out != nullptr) {
			*error_out = QStringLiteral("Failed to create extraction directory: %1").arg(dest_dir);
		}
		return false;
	}
#if defined(_WIN32)
	// Safe zip-slip, duplicate, and size-limit checked extraction via .NET ZipFile (paths passed via environment).
	const QString script = QStringLiteral(
	    "$ErrorActionPreference='Stop'\n"
	    "$ZipPath=$env:KYTY_ZIP_SRC\n"
	    "$DestDir=$env:KYTY_ZIP_DST\n"
	    "if([string]::IsNullOrEmpty($ZipPath) -or [string]::IsNullOrEmpty($DestDir)){\n"
	    "  throw 'Missing KYTY_ZIP_SRC or KYTY_ZIP_DST'\n"
	    "}\n"
	    "Add-Type -AssemblyName System.IO.Compression.FileSystem\n"
	    "$destFull=[System.IO.Path]::GetFullPath($DestDir)\n"
	    "if(-not $destFull.EndsWith([System.IO.Path]::DirectorySeparatorChar)){$destFull+=[System.IO.Path]::DirectorySeparatorChar}\n"
	    "$maxEntries=256; $maxTotal=[int64](64*1024*1024); $maxFile=[int64](32*1024*1024)\n"
	    "$archive=[System.IO.Compression.ZipFile]::OpenRead($ZipPath)\n"
	    "try{\n"
	    "  if($archive.Entries.Count -gt $maxEntries){ throw 'Zip archive exceeds entry limit (256)' }\n"
	    "  $seen=New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)\n"
	    "  [int64]$totalBytes=0\n"
	    "  foreach($entry in $archive.Entries){\n"
	    "    $target=[System.IO.Path]::GetFullPath([System.IO.Path]::Combine($destFull,$entry.FullName))\n"
	    "    if(-not $target.StartsWith($destFull,[System.StringComparison]::OrdinalIgnoreCase)){\n"
	    "      throw ('Unsafe zip entry (zip-slip): ' + $entry.FullName)\n"
	    "    }\n"
	    "    if([string]::IsNullOrEmpty($entry.Name)){\n"
	    "      [System.IO.Directory]::CreateDirectory($target) | Out-Null\n"
	    "    } else {\n"
	    "      if(-not $seen.Add($target)){ throw ('Duplicate/case-colliding zip entry: ' + $entry.FullName) }\n"
	    "      if($entry.Length -gt $maxFile){ throw ('Zip file exceeds 32 MiB limit: ' + $entry.FullName) }\n"
	    "      $parent=[System.IO.Path]::GetDirectoryName($target)\n"
	    "      if($parent){[System.IO.Directory]::CreateDirectory($parent) | Out-Null}\n"
	    "      if([System.IO.File]::Exists($target)){ throw ('Refused to overwrite existing file: ' + $entry.FullName) }\n"
	    "      $inStream=$entry.Open()\n"
	    "      try{\n"
	    "        $outStream=[System.IO.File]::Open($target,[System.IO.FileMode]::CreateNew,[System.IO.FileAccess]::Write)\n"
	    "        try{\n"
	    "          $buf=New-Object byte[] 65536; [int64]$written=0\n"
	    "          while(($read=$inStream.Read($buf,0,$buf.Length)) -gt 0){\n"
	    "            $written+=$read; $totalBytes+=$read\n"
	    "            if($written -gt $maxFile -or $totalBytes -gt $maxTotal){ throw 'Zip extracted size exceeds limit' }\n"
	    "            $outStream.Write($buf,0,$read)\n"
	    "          }\n"
	    "        } finally { $outStream.Dispose() }\n"
	    "      } finally { $inStream.Dispose() }\n"
	    "    }\n"
	    "  }\n"
	    "} finally { $archive.Dispose() }\n");
	QProcess            proc;
	QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
	env.insert(QStringLiteral("KYTY_ZIP_SRC"), QDir::toNativeSeparators(zip_path));
	env.insert(QStringLiteral("KYTY_ZIP_DST"), QDir::toNativeSeparators(dest_dir));
	proc.setProcessEnvironment(env);
	proc.setProgram(QStringLiteral("powershell.exe"));
	proc.setArguments({QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"), QStringLiteral("-Command"),
	                   script});
	proc.start();
	if (!proc.waitForFinished(60000) || proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
		if (error_out != nullptr) {
			const auto err = QString::fromUtf8(proc.readAllStandardError()).trimmed();
			*error_out     = err.isEmpty() ? QStringLiteral("PowerShell zip extraction failed.") : err;
		}
		return false;
	}
	return true;
#else
	QProcess list_proc;
	list_proc.setProgram(QStringLiteral("unzip"));
	list_proc.setArguments({QStringLiteral("-Z1"), zip_path});
	list_proc.start();
	if (!list_proc.waitForFinished(30000) || list_proc.exitStatus() != QProcess::NormalExit ||
	    list_proc.exitCode() != 0) {
		if (error_out != nullptr) {
			*error_out = QStringLiteral("Failed to inspect zip archive (unzip -Z1).");
		}
		return false;
	}
	const auto lines = QString::fromUtf8(list_proc.readAllStandardOutput()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
	if (static_cast<size_t>(lines.size()) > DevSaveCore::MAX_ZIP_ENTRIES) {
		if (error_out != nullptr) *error_out = QStringLiteral("Zip archive exceeds entry limit (256).");
		return false;
	}
	QSet<QString> seen_lower;
	for (const auto& raw_line: lines) {
		const QString entry = raw_line.trimmed();
		if (entry.startsWith(QLatin1Char('/')) || entry.startsWith(QLatin1Char('\\')) || HasTraversalSegment(entry) ||
		    (entry.size() >= 2 && entry.at(1) == QLatin1Char(':'))) {
			if (error_out != nullptr) {
				*error_out = QStringLiteral("Unsafe zip entry (zip-slip): %1").arg(entry);
			}
			return false;
		}
		if (!entry.endsWith(QLatin1Char('/'))) {
			const QString lower = entry.toLower();
			if (seen_lower.contains(lower)) {
				if (error_out != nullptr) {
					*error_out = QStringLiteral("Duplicate/case-colliding zip entry: %1").arg(entry);
				}
				return false;
			}
			seen_lower.insert(lower);
		}
	}
	QProcess extract_proc;
	extract_proc.setProgram(QStringLiteral("unzip"));
	extract_proc.setArguments({QStringLiteral("-q"), QStringLiteral("-n"), zip_path, QStringLiteral("-d"), dest_dir});
	extract_proc.start();
	if (!extract_proc.waitForFinished(60000) || extract_proc.exitStatus() != QProcess::NormalExit ||
	    extract_proc.exitCode() != 0) {
		if (error_out != nullptr) {
			const auto err = QString::fromUtf8(extract_proc.readAllStandardError()).trimmed();
			*error_out     = err.isEmpty() ? QStringLiteral("unzip extraction failed.") : err;
		}
		return false;
	}
	return true;
#endif
}

int CountValidSlotsInDir(const QString& dir_path) {
	const QDir dir(dir_path);
	if (!dir.exists()) {
		return 0;
	}
	int        count   = 0;
	const auto entries = dir.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot);
	for (const auto& e: entries) {
		if (IsReparseOrSymlink(e) || !IsSlotEntryName(e.fileName())) {
			continue;
		}
		if (EntrySizeBytes(e) > 0) {
			++count;
		}
	}
	return count;
}

// Finds the actual PPSA26344 save payload root inside an extracted zip or save folder using unified DevSaveCore classifier.
// Supports Slots, SceneMemory (Field/HorseField), and Mixed; rejects non-save folders (e.g. benchmark 'runs/').
QString ResolveSavePayloadRoot(const QString& root_dir, DevSaveCore::TreeClassification* class_out = nullptr) {
	const auto resolved = DevSaveCore::ResolveSavePayloadRoot(std::filesystem::path(root_dir.toStdU16String()), class_out);
	if (resolved.empty()) return {};
	return QString::fromStdU16String(resolved.u16string());
}

bool HasValidSaveTree(const QString& root_dir) {
	return !ResolveSavePayloadRoot(root_dir).isEmpty();
}

bool IsValidBackupDir(const QString& backup_dir, bool require_manifest_if_present) {
	return DevSaveCore::VerifyBackupDir(std::filesystem::path(backup_dir.toStdU16String()), require_manifest_if_present) ==
	       DevSaveCore::BackupDirStatus::Valid;
}

} // namespace

DevSaveManagerWidget::DevSaveManagerWidget(const QString& runtime_dir, QWidget* parent)
    : QWidget(parent), m_runtime_dir(runtime_dir) {
	setObjectName(QStringLiteral("page_dev_saves"));
	LoadLibraryDirSetting();
	BuildUi();
	LauncherTheme::ApplyTextStyles(this);
	Refresh();
}

bool DevSaveManagerWidget::IsValidProfileName(const QString& name, bool allow_backup_prefix) {
	return DevSaveCore::IsValidProfileName(name.toStdString(), allow_backup_prefix);
}

bool DevSaveManagerWidget::IsPathStrictlyInside(const QString& root_dir, const QString& candidate_path) {
	if (root_dir.isEmpty() || candidate_path.isEmpty() || HasTraversalSegment(candidate_path)) {
		return false;
	}
	const QString root_norm      = NormalizeAbsolutePath(root_dir);
	const QString candidate_norm = NormalizeAbsolutePath(candidate_path);
	if (root_norm.isEmpty() || candidate_norm.isEmpty()) {
		return false;
	}
	const Qt::CaseSensitivity cs =
#if defined(_WIN32)
	    Qt::CaseInsensitive;
#else
	    Qt::CaseSensitive;
#endif
	if (candidate_norm.compare(root_norm, cs) == 0) {
		return false;
	}
	const QString prefix = root_norm.endsWith(QLatin1Char('/')) ? root_norm : (root_norm + QLatin1Char('/'));
	return candidate_norm.startsWith(prefix, cs);
}

bool DevSaveManagerWidget::PathsOverlap(const QString& path_a, const QString& path_b) {
	const QString a = NormalizeAbsolutePath(path_a);
	const QString b = NormalizeAbsolutePath(path_b);
	if (a.isEmpty() || b.isEmpty()) {
		return false;
	}
	const Qt::CaseSensitivity cs =
#if defined(_WIN32)
	    Qt::CaseInsensitive;
#else
	    Qt::CaseSensitive;
#endif
	if (a.compare(b, cs) == 0) {
		return true;
	}
	const QString pa = a.endsWith(QLatin1Char('/')) ? a : (a + QLatin1Char('/'));
	const QString pb = b.endsWith(QLatin1Char('/')) ? b : (b + QLatin1Char('/'));
	return b.startsWith(pa, cs) || a.startsWith(pb, cs);
}

QString DevSaveManagerWidget::SaveRootDir() const {
	return QDir(m_runtime_dir).filePath(QString::fromLatin1(SAVE_ROOT_NAME));
}

QString DevSaveManagerWidget::SaveGameDir() const {
	return QDir(SaveRootDir()).filePath(QString::fromLatin1(TITLE_ID));
}

QString DevSaveManagerWidget::ProfilesRootDir() const {
	return QDir(m_runtime_dir).filePath(QString::fromLatin1(PROFILES_ROOT_NAME));
}

QString DevSaveManagerWidget::OriginalBackupDir() const {
	return QDir(ProfilesRootDir()).filePath(QString::fromLatin1(BACKUP_ORIGINAL_NAME));
}

QString DevSaveManagerWidget::LastBackupDir() const {
	return QDir(ProfilesRootDir()).filePath(QString::fromLatin1(BACKUP_LAST_NAME));
}

QString DevSaveManagerWidget::SettingsFilePath() const {
	return QDir(m_runtime_dir).filePath(QStringLiteral("Kyty.ini"));
}

QString DevSaveManagerWidget::EffectiveLibraryDir() const {
	if (!m_library_dir.isEmpty() && QDir(m_library_dir).exists()) {
		return m_library_dir;
	}
	const QString default_scenes = QString::fromLatin1(DEFAULT_SCENE_SAVES);
	if (QDir(default_scenes).exists()) {
		return default_scenes;
	}
	return ProfilesRootDir();
}

void DevSaveManagerWidget::LoadLibraryDirSetting() {
	if (m_runtime_dir.isEmpty()) {
		return;
	}
	QSettings s(SettingsFilePath(), QSettings::IniFormat);
	s.beginGroup(QStringLiteral("DevSaveManager"));
	m_library_dir = s.value(QStringLiteral("library_dir")).toString().trimmed();
	s.endGroup();
}

void DevSaveManagerWidget::SaveLibraryDirSetting(const QString& dir) const {
	if (m_runtime_dir.isEmpty()) {
		return;
	}
	QSettings s(SettingsFilePath(), QSettings::IniFormat);
	s.beginGroup(QStringLiteral("DevSaveManager"));
	s.setValue(QStringLiteral("library_dir"), QDir::fromNativeSeparators(dir.trimmed()));
	s.endGroup();
	s.sync();
}

void DevSaveManagerWidget::SetRuntimeDir(const QString& runtime_dir) {
	if (m_runtime_dir == runtime_dir) {
		return;
	}
	m_runtime_dir = runtime_dir;
	LoadLibraryDirSetting();
	Refresh();
}

void DevSaveManagerWidget::SetEmulatorRunning(bool running) {
	if (m_emulator_running == running) {
		return;
	}
	m_emulator_running = running;
	UpdateActionStates();
}

void DevSaveManagerWidget::BuildUi() {
	auto* outer = new QVBoxLayout(this);
	outer->setContentsMargins(0, 0, 0, 0);
	outer->setSpacing(0);

	auto* scroll = new QScrollArea(this);
	scroll->setObjectName(QStringLiteral("dev_saves_scroll"));
	scroll->setWidgetResizable(true);
	scroll->setFrameShape(QFrame::NoFrame);
	outer->addWidget(scroll);

	auto* body = new QWidget(scroll);
	body->setObjectName(QStringLiteral("dev_saves_body"));
	scroll->setWidget(body);

	auto* layout = new QVBoxLayout(body);
	layout->setContentsMargins(48, 36, 48, 36);
	layout->setSpacing(14);

	auto* kicker = new QLabel(tr("DEVELOPER \xC2\xB7 GHOST OF Y\xC5\x8CTEI"), body);
	kicker->setProperty("textStyle", QStringLiteral("Label/Category"));
	kicker->setProperty("tone", QStringLiteral("secondary"));
	layout->addWidget(kicker);

	auto* heading = new BrushHeading(body);
	heading->setObjectName(QStringLiteral("dev_saves_heading"));
	heading->setText(tr("Save Manager"));
	heading->setProperty("textStyle", QStringLiteral("Heading/Title"));
	heading->setMinimumHeight(56);
	layout->addWidget(heading);

	auto* subtitle = new QLabel(
	    tr("Pick any existing save (.zip or folder) from your library to load into _SaveData/PPSA26344 so "
	       "Continue in-game opens that exact save."),
	    body);
	subtitle->setWordWrap(true);
	subtitle->setProperty("textStyle", QStringLiteral("Body/Description"));
	subtitle->setProperty("tone", QStringLiteral("secondary"));
	layout->addWidget(subtitle);

	m_running_notice = new QLabel(
	    tr("Emulator is running \xE2\x80\x94 save modifications are locked until kyty_emulator exits."), body);
	m_running_notice->setWordWrap(true);
	m_running_notice->setProperty("field", true);
	m_running_notice->setProperty("error", true);
	m_running_notice->setProperty("textStyle", QStringLiteral("Body/Strong"));
	m_running_notice->setVisible(false);
	layout->addWidget(m_running_notice);

	// Section 1 (Primary): Existing Saved Games Library
	auto* div1 = new QFrame(body);
	div1->setProperty("divider", true);
	layout->addWidget(div1);

	auto* lib_heading = new BrushHeading(body);
	lib_heading->setObjectName(QStringLiteral("dev_library_heading"));
	lib_heading->setText(tr("Saved Games Library"));
	lib_heading->setProperty("textStyle", QStringLiteral("Heading/Section"));
	lib_heading->setMinimumHeight(38);
	layout->addWidget(lib_heading);

	auto* lib_path_row = new QHBoxLayout();
	lib_path_row->setSpacing(8);
	m_library_dir_edit = new QLineEdit(body);
	m_library_dir_edit->setReadOnly(true);
	m_library_dir_edit->setPlaceholderText(tr("Folder with .zip or unpacked save scenes..."));
	m_library_dir_edit->setProperty("textStyle", QStringLiteral("Mono/Path"));
	lib_path_row->addWidget(m_library_dir_edit, 1);

	m_browse_lib_btn = new QPushButton(tr("Browse\xE2\x80\xA6"), body);
	m_browse_lib_btn->setProperty("kind", QStringLiteral("secondary"));
	m_browse_lib_btn->setProperty("textStyle", QStringLiteral("Label/Button"));
	connect(m_browse_lib_btn, &QPushButton::clicked, this, &DevSaveManagerWidget::BrowseLibraryDir);
	lib_path_row->addWidget(m_browse_lib_btn);

	m_open_lib_btn = new QPushButton(tr("Open folder"), body);
	m_open_lib_btn->setProperty("kind", QStringLiteral("secondary"));
	m_open_lib_btn->setProperty("textStyle", QStringLiteral("Label/Button"));
	connect(m_open_lib_btn, &QPushButton::clicked, this, [this]() {
		const QString dir = EffectiveLibraryDir();
		QDir().mkpath(dir);
		QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
	});
	lib_path_row->addWidget(m_open_lib_btn);

	m_refresh_btn = new QPushButton(tr("Refresh"), body);
	m_refresh_btn->setProperty("kind", QStringLiteral("secondary"));
	m_refresh_btn->setProperty("textStyle", QStringLiteral("Label/Button"));
	connect(m_refresh_btn, &QPushButton::clicked, this, &DevSaveManagerWidget::Refresh);
	lib_path_row->addWidget(m_refresh_btn);
	layout->addLayout(lib_path_row);

	m_library_tree = new QTreeWidget(body);
	m_library_tree->setObjectName(QStringLiteral("dev_library_tree"));
	m_library_tree->setColumnCount(4);
	m_library_tree->setHeaderLabels({tr("Save / Scene"), tr("Source"), tr("Modified"), tr("Size")});
	m_library_tree->setRootIsDecorated(false);
	m_library_tree->setAlternatingRowColors(true);
	m_library_tree->setSelectionMode(QAbstractItemView::SingleSelection);
	m_library_tree->setMinimumHeight(210);
	m_library_tree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
	m_library_tree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
	m_library_tree->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
	m_library_tree->header()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
	connect(m_library_tree, &QTreeWidget::itemSelectionChanged, this, &DevSaveManagerWidget::UpdateActionStates);
	connect(m_library_tree, &QTreeWidget::itemDoubleClicked, this,
	        [this](QTreeWidgetItem*, int) { LoadSelectedSaveForContinue(); });
	layout->addWidget(m_library_tree);

	auto* lib_buttons = new QHBoxLayout();
	lib_buttons->setSpacing(10);
	m_load_save_btn = new QPushButton(tr("Load selected save for Continue"), body);
	m_load_save_btn->setProperty("kind", QStringLiteral("danger"));
	m_load_save_btn->setProperty("textStyle", QStringLiteral("Label/Button"));
	connect(m_load_save_btn, &QPushButton::clicked, this, &DevSaveManagerWidget::LoadSelectedSaveForContinue);
	lib_buttons->addWidget(m_load_save_btn);

	m_restore_orig_btn = new QPushButton(tr("Restore original saves"), body);
	m_restore_orig_btn->setProperty("kind", QStringLiteral("secondary"));
	m_restore_orig_btn->setProperty("textStyle", QStringLiteral("Label/Button"));
	connect(m_restore_orig_btn, &QPushButton::clicked, this, &DevSaveManagerWidget::RestoreOriginalSaves);
	lib_buttons->addWidget(m_restore_orig_btn);

	m_snapshot_btn = new QPushButton(tr("Snapshot current\xE2\x80\xA6"), body);
	m_snapshot_btn->setProperty("kind", QStringLiteral("secondary"));
	m_snapshot_btn->setProperty("textStyle", QStringLiteral("Label/Button"));
	connect(m_snapshot_btn, &QPushButton::clicked, this, &DevSaveManagerWidget::SnapshotCurrentSaves);
	lib_buttons->addWidget(m_snapshot_btn);

	m_import_zip_btn = new QPushButton(tr("Import .zip\xE2\x80\xA6"), body);
	m_import_zip_btn->setProperty("kind", QStringLiteral("secondary"));
	m_import_zip_btn->setProperty("textStyle", QStringLiteral("Label/Button"));
	connect(m_import_zip_btn, &QPushButton::clicked, this, &DevSaveManagerWidget::ImportZipProfile);
	lib_buttons->addWidget(m_import_zip_btn);
	lib_buttons->addStretch(1);
	layout->addLayout(lib_buttons);

	m_status_label = new QLabel(body);
	m_status_label->setWordWrap(true);
	m_status_label->setProperty("textStyle", QStringLiteral("Body/Strong"));
	m_status_label->setProperty("tone", QStringLiteral("secondary"));
	layout->addWidget(m_status_label);

	// Section 2: Active _SaveData/PPSA26344 slots
	auto* div2 = new QFrame(body);
	div2->setProperty("divider", true);
	layout->addWidget(div2);

	auto* slots_heading = new BrushHeading(body);
	slots_heading->setObjectName(QStringLiteral("dev_slots_heading"));
	slots_heading->setText(tr("Active _SaveData Slots"));
	slots_heading->setProperty("textStyle", QStringLiteral("Heading/Section"));
	slots_heading->setMinimumHeight(38);
	layout->addWidget(slots_heading);

	auto* save_path_row = new QHBoxLayout();
	save_path_row->setSpacing(8);
	m_save_dir_label = new QLabel(body);
	m_save_dir_label->setProperty("field", true);
	m_save_dir_label->setProperty("textStyle", QStringLiteral("Mono/Path"));
	m_save_dir_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
	save_path_row->addWidget(m_save_dir_label, 1);

	m_open_saves_btn = new QPushButton(tr("Open _SaveData"), body);
	m_open_saves_btn->setProperty("kind", QStringLiteral("secondary"));
	m_open_saves_btn->setProperty("textStyle", QStringLiteral("Label/Button"));
	connect(m_open_saves_btn, &QPushButton::clicked, this, [this]() {
		if (m_conflict_locked) {
			QMessageBox::warning(this, tr("Save conflict active"),
			                     tr("Resolve the reported save-transaction conflict before modifying _SaveData."));
			return;
		}
		const QString dir = SaveGameDir();
		if (QFileInfo::exists(dir)) {
			QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
		} else if (QFileInfo::exists(SaveRootDir())) {
			QDesktopServices::openUrl(QUrl::fromLocalFile(SaveRootDir()));
		}
	});
	save_path_row->addWidget(m_open_saves_btn);
	layout->addLayout(save_path_row);

	m_slots_tree = new QTreeWidget(body);
	m_slots_tree->setObjectName(QStringLiteral("dev_slots_tree"));
	m_slots_tree->setColumnCount(3);
	m_slots_tree->setHeaderLabels({tr("Slot"), tr("Modified"), tr("Size")});
	m_slots_tree->setRootIsDecorated(false);
	m_slots_tree->setAlternatingRowColors(true);
	m_slots_tree->setSelectionMode(QAbstractItemView::SingleSelection);
	m_slots_tree->setMinimumHeight(150);
	m_slots_tree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
	m_slots_tree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
	m_slots_tree->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
	connect(m_slots_tree, &QTreeWidget::itemSelectionChanged, this, &DevSaveManagerWidget::UpdateActionStates);
	layout->addWidget(m_slots_tree);

	auto* slots_buttons = new QHBoxLayout();
	slots_buttons->setSpacing(10);
	m_leave_only_btn = new QPushButton(tr("Leave only selected slot (backup others)"), body);
	m_leave_only_btn->setProperty("kind", QStringLiteral("secondary"));
	m_leave_only_btn->setProperty("textStyle", QStringLiteral("Label/Button"));
	connect(m_leave_only_btn, &QPushButton::clicked, this, &DevSaveManagerWidget::LeaveOnlySelectedSlot);
	slots_buttons->addWidget(m_leave_only_btn);
	slots_buttons->addStretch(1);
	layout->addLayout(slots_buttons);

	layout->addStretch(1);
}

void DevSaveManagerWidget::Refresh() {
	m_conflict_locked  = false;
	m_has_valid_backup = false;
	m_active_tree_kind = static_cast<int>(DevSaveCore::SaveTreeKind::Missing);

	// Recover any interrupted transaction under ONE process lock for both roots before reading/acting (M00-B).
	if (!m_runtime_dir.isEmpty() && !m_emulator_running) {
		std::string msg, err;
		const auto  save_root     = std::filesystem::path(SaveRootDir().toStdU16String());
		const auto  profiles_root = std::filesystem::path(ProfilesRootDir().toStdU16String());
		if (!DevSaveCore::RecoverBothRootsSafe(save_root, profiles_root, &msg, &err)) {
			m_conflict_locked = true;
			m_status_label->setText(QString::fromStdString(err));
		} else if (!msg.empty()) {
			m_status_label->setText(QString::fromStdString(msg));
		}

		// Cache backup validity and active tree kind once per Refresh (not on every tree click).
		m_has_valid_backup = IsValidBackupDir(OriginalBackupDir(), true) || IsValidBackupDir(LastBackupDir(), false);
		DevSaveCore::TreeClassification active_tc;
		if (DevSaveCore::ClassifySaveTree(std::filesystem::path(SaveGameDir().toStdU16String()), active_tc)) {
			m_active_tree_kind = static_cast<int>(active_tc.kind);
		} else {
			m_active_tree_kind = static_cast<int>(DevSaveCore::SaveTreeKind::Error);
		}
	}
	m_library_dir_edit->setText(QDir::toNativeSeparators(EffectiveLibraryDir()));
	m_save_dir_label->setText(QDir::toNativeSeparators(SaveGameDir()));
	PopulateLibrary();
	PopulateSlots();
	UpdateActionStates();
}

void DevSaveManagerWidget::PopulateLibrary() {
	m_library_tree->clear();
	QSet<QString> seen_paths;

	const auto add_entries_from = [&](const QString& root_dir, const QString& source_label) {
		const QDir dir(root_dir);
		if (!dir.exists()) {
			return;
		}
		// 1. Existing .zip save archives (e.g. Village.zip, Field.zip, Gate.zip)
		const auto zips =
		    dir.entryInfoList({QStringLiteral("*.zip")}, QDir::Files | QDir::NoDotAndDotDot, QDir::Name | QDir::IgnoreCase);
		for (const auto& entry: zips) {
			const QString abs = NormalizeAbsolutePath(entry.absoluteFilePath());
			if (seen_paths.contains(abs)) continue;
			seen_paths.insert(abs);
			auto* item = new QTreeWidgetItem(m_library_tree);
			item->setText(0, entry.completeBaseName());
			item->setText(1, source_label + QStringLiteral(" (.zip)"));
			item->setText(2, entry.lastModified().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
			item->setText(3, FormatBytes(entry.size()));
			item->setData(0, ROLE_ITEM_KIND, QStringLiteral("zip"));
			item->setData(0, ROLE_ITEM_PATH, entry.absoluteFilePath());
			item->setData(0, ROLE_ITEM_NAME, entry.completeBaseName());
		}
		// 2. Unpacked save folders / snapshots (Slots, SceneMemory, or Mixed via unified classifier, never junctions)
		const auto dirs = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name | QDir::IgnoreCase);
		for (const auto& entry: dirs) {
			if (IsInternalProfileDir(entry.fileName()) || IsReparseOrSymlink(entry)) continue;
			if (!HasValidSaveTree(entry.absoluteFilePath())) continue;
			const QString abs = NormalizeAbsolutePath(entry.absoluteFilePath());
			if (seen_paths.contains(abs)) continue;
			seen_paths.insert(abs);
			auto* item = new QTreeWidgetItem(m_library_tree);
			item->setText(0, entry.fileName());
			item->setText(1, source_label + QStringLiteral(" (folder)"));
			item->setText(2, entry.lastModified().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
			item->setText(3, FormatBytes(EntrySizeBytes(entry)));
			item->setData(0, ROLE_ITEM_KIND, QStringLiteral("dir"));
			item->setData(0, ROLE_ITEM_PATH, entry.absoluteFilePath());
			item->setData(0, ROLE_ITEM_NAME, entry.fileName());
		}
	};

	const QString lib_dir      = EffectiveLibraryDir();
	const QString profiles_dir = ProfilesRootDir();
	if (NormalizeAbsolutePath(lib_dir).compare(NormalizeAbsolutePath(profiles_dir), Qt::CaseInsensitive) != 0) {
		add_entries_from(lib_dir, tr("Library"));
	}
	add_entries_from(profiles_dir, tr("Profile"));
}

void DevSaveManagerWidget::PopulateSlots() {
	m_slots_tree->clear();
	const QDir dir(SaveGameDir());
	if (!dir.exists()) {
		return;
	}
	const auto entries = dir.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot, QDir::Time);
	for (const auto& entry: entries) {
		if (!IsSlotEntryName(entry.fileName())) {
			continue;
		}
		auto* item = new QTreeWidgetItem(m_slots_tree);
		item->setText(0, entry.fileName());
		item->setData(0, Qt::UserRole, entry.fileName());
		item->setText(1, entry.lastModified().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
		item->setText(2, FormatBytes(EntrySizeBytes(entry)));
	}
}

void DevSaveManagerWidget::UpdateActionStates() {
	m_running_notice->setVisible(m_emulator_running);

	const auto active_kind = static_cast<DevSaveCore::SaveTreeKind>(m_active_tree_kind);
	const bool can_modify  = !m_emulator_running && !m_conflict_locked && !m_runtime_dir.isEmpty();
	const bool has_lib_item = m_library_tree->currentItem() != nullptr;
	const bool has_slot     = m_slots_tree->currentItem() != nullptr;
	const bool active_known = DevSaveCore::IsRecognizedNonEmptyKind(active_kind);
	const bool allow_leave_only =
	    (active_kind == DevSaveCore::SaveTreeKind::Slots || active_kind == DevSaveCore::SaveTreeKind::Mixed);

	m_load_save_btn->setEnabled(can_modify && has_lib_item);
	m_restore_orig_btn->setEnabled(can_modify && m_has_valid_backup);
	m_snapshot_btn->setEnabled(can_modify && active_known);
	m_import_zip_btn->setEnabled(can_modify);
	m_leave_only_btn->setEnabled(can_modify && allow_leave_only && has_slot);
}

bool DevSaveManagerWidget::EnsureOriginalBackup(QString* error_out) const {
	DevSaveCore::ScopedProcessLock lock;
	std::string                    err;
	const auto                     profiles_root = std::filesystem::path(ProfilesRootDir().toStdU16String());
	if (!lock.Acquire(profiles_root / std::string(DevSaveCore::LOCK_FILE_NAME), &err) ||
	    !DevSaveCore::EnsureOriginalBackupLocked(lock, std::filesystem::path(SaveGameDir().toStdU16String()),
	                                             profiles_root, &err)) {
		if (error_out != nullptr) *error_out = QString::fromStdString(err);
		return false;
	}
	return true;
}

bool DevSaveManagerWidget::BackupCurrentSaves(const QString& backup_prefix, QString* error_out) const {
	DevSaveCore::ScopedProcessLock lock;
	std::string                    err;
	const auto                     profiles_root = std::filesystem::path(ProfilesRootDir().toStdU16String());
	if (!lock.Acquire(profiles_root / std::string(DevSaveCore::LOCK_FILE_NAME), &err) ||
	    !DevSaveCore::BackupCurrentSavesLocked(lock, std::filesystem::path(SaveGameDir().toStdU16String()),
	                                           profiles_root, backup_prefix.toStdString(), nullptr, &err)) {
		if (error_out != nullptr) *error_out = QString::fromStdString(err);
		return false;
	}
	return true;
}

void DevSaveManagerWidget::BrowseLibraryDir() {
	const QString start = EffectiveLibraryDir();
	const QString chosen =
	    QFileDialog::getExistingDirectory(this, tr("Select folder with existing saves"), start, QFileDialog::ShowDirsOnly);
	if (chosen.isEmpty()) {
		return;
	}
	m_library_dir = chosen;
	SaveLibraryDirSetting(chosen);
	Refresh();
}

void DevSaveManagerWidget::LoadSelectedSaveForContinue() {
	if (m_emulator_running || m_conflict_locked) {
		return;
	}
	auto* item = m_library_tree->currentItem();
	if (item == nullptr) {
		return;
	}
	const QString kind = item->data(0, ROLE_ITEM_KIND).toString();
	const QString path = item->data(0, ROLE_ITEM_PATH).toString();
	const QString name = item->data(0, ROLE_ITEM_NAME).toString();
	if (path.isEmpty() || !QFileInfo::exists(path)) {
		QMessageBox::warning(this, tr("Missing save"), tr("Selected save no longer exists on disk."));
		Refresh();
		return;
	}

	QString                         error;
	const QString                   profiles_root = ProfilesRootDir();
	QString                         staging_dir;
	QString                         source_payload_dir;
	DevSaveCore::TreeClassification src_tc;

	// Extract & classify source payload BEFORE acquiring swap lock / confirming SceneMemory replacement.
	if (kind == QLatin1String("zip")) {
		staging_dir = QDir(profiles_root).filePath(
		    QString::fromLatin1(STAGING_EXTRACT_NAME) + QStringLiteral(".__staging_") +
		    QString::fromStdString(DevSaveCore::UniqueTag()) + QStringLiteral("__"));
		if (!ExtractZipSafe(path, staging_dir, profiles_root, &error)) {
			QMessageBox::critical(this, tr("Extract failed"), error);
			(void)RemoveEntrySafe(staging_dir, profiles_root, nullptr);
			return;
		}
		source_payload_dir = ResolveSavePayloadRoot(staging_dir, &src_tc);
	} else {
		source_payload_dir = ResolveSavePayloadRoot(path, &src_tc);
	}
	if (source_payload_dir.isEmpty()) {
		QMessageBox::warning(
		    this, tr("Invalid save"),
		    tr("'%1' is not a recognized save (expected valid suckerpunchAuto*/suckerpunchUser* slots "
		       "or valid sce_sdmemory/1000/{memory.dat,param.bin}).")
		        .arg(name));
		if (!staging_dir.isEmpty()) (void)RemoveEntrySafe(staging_dir, profiles_root, nullptr);
		return;
	}

	if (src_tc.kind == DevSaveCore::SaveTreeKind::SceneMemory) {
		const auto answer = QMessageBox::question(
		    this, tr("Replace active save tree with SceneMemory?"),
		    tr("'%1' is a SceneMemory save (sce_sdmemory/1000 only, no slots).\n"
		       "Loading it will replace the ENTIRE active _SaveData/PPSA26344 directory after creating a verified backup.\n"
		       "Continue?")
		        .arg(name),
		    QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
		if (answer != QMessageBox::Yes) {
			if (!staging_dir.isEmpty()) (void)RemoveEntrySafe(staging_dir, profiles_root, nullptr);
			return;
		}
	}

	std::string               backup_created;
	DevSaveCore::SaveTreeKind loaded_kind = DevSaveCore::SaveTreeKind::Unknown;
	std::string               load_err;
	if (!DevSaveCore::LoadSavePayloadSafe(std::filesystem::path(SaveRootDir().toStdU16String()),
	                                      std::filesystem::path(SaveGameDir().toStdU16String()),
	                                      std::filesystem::path(profiles_root.toStdU16String()),
	                                      std::filesystem::path(source_payload_dir.toStdU16String()),
	                                      &backup_created, &loaded_kind, &load_err)) {
		QMessageBox::critical(this, tr("Load save failed"), QString::fromStdString(load_err));
		if (!staging_dir.isEmpty()) (void)RemoveEntrySafe(staging_dir, profiles_root, nullptr);
		Refresh();
		return;
	}

	if (!staging_dir.isEmpty()) (void)RemoveEntrySafe(staging_dir, profiles_root, nullptr);
	m_status_label->setText(
	    tr("Loaded '%1' (%2) into _SaveData/PPSA26344 \xE2\x80\x94 press Continue in-game to launch this save.%3")
	        .arg(name)
	        .arg(QString::fromLatin1(DevSaveCore::SaveTreeKindToString(loaded_kind)))
	        .arg(backup_created.empty()
	                 ? QString()
	                 : tr(" Previous active saves backed up at %1.")
	                       .arg(QDir::toNativeSeparators(QString::fromStdString(backup_created)))));
	Refresh();
}

void DevSaveManagerWidget::RestoreOriginalSaves() {
	if (m_emulator_running || m_conflict_locked) {
		return;
	}
	bool        used_orig = false;
	std::string pre_backup;
	std::string err;
	if (!DevSaveCore::RestoreFromBackupSafe(std::filesystem::path(SaveRootDir().toStdU16String()),
	                                        std::filesystem::path(SaveGameDir().toStdU16String()),
	                                        std::filesystem::path(ProfilesRootDir().toStdU16String()), &used_orig,
	                                        &pre_backup, &err)) {
		QMessageBox::critical(this, tr("Restore failed"), QString::fromStdString(err));
		Refresh();
		return;
	}
	m_status_label->setText(
	    (used_orig ? tr("Restored original saves into _SaveData/PPSA26344 (_backup_original kept intact).")
	               : tr("Restored last backup into _SaveData/PPSA26344.")) +
	    (pre_backup.empty() ? QString()
	                        : tr(" Previous active saves preserved in %1.")
	                              .arg(QDir::toNativeSeparators(QString::fromStdString(pre_backup)))));
	Refresh();
}

void DevSaveManagerWidget::SnapshotCurrentSaves() {
	if (m_emulator_running || m_conflict_locked) {
		return;
	}
	bool          ok   = false;
	const QString name = QInputDialog::getText(
	                         this, tr("Snapshot current saves"),
	                         tr("Profile name (stored in _SaveDataProfiles/<name>):"), QLineEdit::Normal, QString(), &ok)
	                         .trimmed();
	if (!ok || name.isEmpty()) {
		return;
	}
	if (!IsValidProfileName(name, false)) {
		QMessageBox::warning(
		    this, tr("Invalid profile name"),
		    tr("Profile name must not contain path separators, '..', or use reserved internal prefixes."));
		return;
	}
	const QString dest_dir = QDir(ProfilesRootDir()).filePath(name);
	if (!IsPathStrictlyInside(ProfilesRootDir(), dest_dir)) {
		QMessageBox::warning(this, tr("Invalid path"), tr("Target profile path escapes _SaveDataProfiles."));
		return;
	}
	std::string     expected_existing_sha;
	const QFileInfo dest_info(dest_dir);
	if (dest_info.exists() || dest_info.isSymLink()) {
		if (!dest_info.isDir() || IsReparseOrSymlink(dest_info)) {
			QMessageBox::warning(this, tr("Cannot overwrite"),
			                     tr("Target '%1' is a file or symlink, not a save profile directory.").arg(name));
			return;
		}
		DevSaveCore::TreeClassification dest_tc;
		if (!DevSaveCore::ClassifySaveTree(std::filesystem::path(dest_dir.toStdU16String()), dest_tc) ||
		    !DevSaveCore::IsRecognizedNonEmptyKind(dest_tc.kind)) {
			QMessageBox::warning(this, tr("Cannot overwrite"),
			                     tr("Target '%1' contains unrecognized files and will not be overwritten.").arg(name));
			return;
		}
		expected_existing_sha = dest_tc.tree_sha256;
		const auto answer     = QMessageBox::question(
            this, tr("Overwrite profile?"),
            tr("Profile '%1' already exists. Overwrite it with the current saves?").arg(name),
            QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
		if (answer != QMessageBox::Yes) {
			return;
		}
	}

	std::string err;
	const auto  snap_expect = expected_existing_sha.empty() ? DevSaveCore::TargetExpectation::MustBeMissing
	                                                        : DevSaveCore::TargetExpectation::MustMatchSha256;
	if (!DevSaveCore::SnapshotCurrentSavesSafe(std::filesystem::path(SaveRootDir().toStdU16String()),
	                                           std::filesystem::path(SaveGameDir().toStdU16String()),
	                                           std::filesystem::path(ProfilesRootDir().toStdU16String()),
	                                           name.toStdString(), expected_existing_sha, &err, nullptr, snap_expect)) {
		QMessageBox::critical(this, tr("Snapshot failed"), QString::fromStdString(err));
		Refresh();
		return;
	}

	m_status_label->setText(tr("Saved verified snapshot profile '%1'.").arg(name));
	Refresh();
}

void DevSaveManagerWidget::ImportZipProfile() {
	if (m_emulator_running || m_conflict_locked) {
		return;
	}
	const QString zip_path = QFileDialog::getOpenFileName(
	    this, tr("Import save archive (.zip)"), EffectiveLibraryDir(), tr("Zip archives (*.zip)"));
	if (zip_path.isEmpty()) {
		return;
	}
	const QString suggested = QFileInfo(zip_path).completeBaseName();
	bool          ok        = false;
	const QString name      = QInputDialog::getText(
	                         this, tr("Profile name"),
	                         tr("Import into _SaveDataProfiles/<name>:"), QLineEdit::Normal, suggested, &ok)
	                         .trimmed();
	if (!ok || name.isEmpty()) {
		return;
	}
	if (!IsValidProfileName(name, false)) {
		QMessageBox::warning(
		    this, tr("Invalid profile name"),
		    tr("Profile name must not contain path separators, '..', or start with '.' or '_backup_'."));
		return;
	}
	const QString dest_dir = QDir(ProfilesRootDir()).filePath(name);
	if (!IsPathStrictlyInside(ProfilesRootDir(), dest_dir)) {
		QMessageBox::warning(this, tr("Invalid path"), tr("Target profile path escapes _SaveDataProfiles."));
		return;
	}
	std::string     expected_existing_sha;
	const QFileInfo dest_info(dest_dir);
	if (dest_info.exists() || dest_info.isSymLink()) {
		if (!dest_info.isDir() || IsReparseOrSymlink(dest_info)) {
			QMessageBox::warning(this, tr("Cannot overwrite"),
			                     tr("Target '%1' is a file or symlink, not a save profile directory.").arg(name));
			return;
		}
		DevSaveCore::TreeClassification dest_tc;
		if (!DevSaveCore::ClassifySaveTree(std::filesystem::path(dest_dir.toStdU16String()), dest_tc) ||
		    !DevSaveCore::IsRecognizedNonEmptyKind(dest_tc.kind)) {
			QMessageBox::warning(this, tr("Cannot overwrite"),
			                     tr("Target '%1' contains unrecognized files and will not be overwritten.").arg(name));
			return;
		}
		expected_existing_sha = dest_tc.tree_sha256;
		const auto answer     = QMessageBox::question(
            this, tr("Overwrite profile?"),
            tr("Profile '%1' already exists. Replace it with the imported zip?").arg(name),
            QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
		if (answer != QMessageBox::Yes) {
			return;
		}
	}

	QString                        error;
	const QString                  profiles_root = ProfilesRootDir();
	const auto                     imp_expect    = expected_existing_sha.empty()
	                                                   ? DevSaveCore::TargetExpectation::MustBeMissing
	                                                   : DevSaveCore::TargetExpectation::MustMatchSha256;
	DevSaveCore::ScopedProcessLock proc_lock;
	std::string                    lock_err;
	if (!proc_lock.Acquire(std::filesystem::path(profiles_root.toStdU16String()) / std::string(DevSaveCore::LOCK_FILE_NAME),
	                       &lock_err)) {
		QMessageBox::critical(this, tr("Save manager busy"), QString::fromStdString(lock_err));
		return;
	}
	const QString staging_dir = QDir(profiles_root).filePath(
	    QString::fromLatin1(STAGING_EXTRACT_NAME) + QStringLiteral(".__staging_") +
	    QString::fromStdString(DevSaveCore::UniqueTag()) + QStringLiteral("__"));
	if (!ExtractZipSafe(zip_path, staging_dir, profiles_root, &error)) {
		(void)RemoveEntrySafe(staging_dir, profiles_root, nullptr);
		proc_lock.Unlock(); // M00-B: release lock BEFORE Refresh() / modal dialog to avoid self-deadlock!
		QMessageBox::critical(this, tr("Zip import failed"), error);
		Refresh();
		return;
	}

	const QString payload = ResolveSavePayloadRoot(staging_dir);
	if (payload.isEmpty()) {
		(void)RemoveEntrySafe(staging_dir, profiles_root, nullptr);
		proc_lock.Unlock();
		QMessageBox::warning(
		    this, tr("Invalid zip"),
		    tr("Zip archive does not contain a valid Slots, SceneMemory, or Mixed save tree; "
		       "existing profiles were not modified."));
		Refresh();
		return;
	}

	std::string txn_err;
	if (!DevSaveCore::ReplaceDirTransactionalLocked(proc_lock, std::filesystem::path(payload.toStdU16String()),
	                                                std::filesystem::path(dest_dir.toStdU16String()),
	                                                std::filesystem::path(profiles_root.toStdU16String()), true, false,
	                                                expected_existing_sha, &txn_err, nullptr, imp_expect)) {
		(void)RemoveEntrySafe(staging_dir, profiles_root, nullptr);
		proc_lock.Unlock();
		QMessageBox::critical(this, tr("Zip import failed"), QString::fromStdString(txn_err));
		Refresh();
		return;
	}
	(void)RemoveEntrySafe(staging_dir, profiles_root, nullptr);
	proc_lock.Unlock();

	m_status_label->setText(tr("Imported verified zip into profile '%1'.").arg(name));
	Refresh();
}

void DevSaveManagerWidget::LeaveOnlySelectedSlot() {
	if (m_emulator_running || m_conflict_locked) {
		return;
	}
	auto* item = m_slots_tree->currentItem();
	if (item == nullptr) {
		return;
	}
	const QString selected_slot = item->data(0, Qt::UserRole).toString();
	int           removed       = 0;
	std::string   backup_created;
	std::string   err;
	if (!DevSaveCore::LeaveOnlySelectedSlotSafe(std::filesystem::path(SaveRootDir().toStdU16String()),
	                                            std::filesystem::path(SaveGameDir().toStdU16String()),
	                                            std::filesystem::path(ProfilesRootDir().toStdU16String()),
	                                            selected_slot.toStdString(), &removed, &backup_created, &err)) {
		QMessageBox::critical(this, tr("Slot isolation failed"), QString::fromStdString(err));
		Refresh();
		return;
	}

	m_status_label->setText(
	    tr("Isolated slot %1 atomically (kept sce_sdmemory, removed %2 other slots%3).")
	        .arg(selected_slot)
	        .arg(removed)
	        .arg(backup_created.empty()
	                 ? QString()
	                 : tr(", backup at %1").arg(QDir::toNativeSeparators(QString::fromStdString(backup_created)))));
	Refresh();
}

#endif // KYTY_LAUNCHER_DEV_PAGE
