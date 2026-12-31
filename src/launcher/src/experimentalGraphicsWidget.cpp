#include "experimentalGraphicsWidget.h"

#include "cheatFile.h"
#include "configuration.h"
#include "configurationItem.h"
#include "launcherTheme.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QIcon>
#include <QJsonDocument>
#include <QLabel>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QTabWidget>
#include <QToolButton>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace {

constexpr const char* kExpCatalogPath   = ":/mods/experimental-catalog-PPSA26344_02.002.000.json";
constexpr const char* kModsCatalogPath  = ":/mods/PPSA26344_02.002.000.json";
constexpr const char* kSupportedTitle   = "PPSA26344";
constexpr const char* kSupportedVersion = "02.002.000";

QJsonObject LoadJsonResource(const char* path) {
	QFile f(QString::fromLatin1(path));
	if (!f.open(QIODevice::ReadOnly)) return {};
	return QJsonDocument::fromJson(f.readAll()).object();
}

QJsonObject MakePlanEntryFromCatalog(const QJsonObject& mod, bool enabled) {
	QJsonObject entry {
	    {QStringLiteral("name"), mod.value(QStringLiteral("name"))},
	    {QStringLiteral("enabled"), enabled},
	};
	const auto key = mod.value(QStringLiteral("key")).toString();
	if (!key.isEmpty()) entry.insert(QStringLiteral("key"), key);
	if (mod.contains(QStringLiteral("memory"))) entry.insert(QStringLiteral("memory"), mod.value(QStringLiteral("memory")));
	if (mod.contains(QStringLiteral("env"))) entry.insert(QStringLiteral("env"), mod.value(QStringLiteral("env")));
	return entry;
}

bool EntryMatchesMod(const QJsonObject& entry, const QJsonObject& mod) {
	const auto entry_key = entry.value(QStringLiteral("key")).toString();
	const auto mod_key   = mod.value(QStringLiteral("key")).toString();
	if (!entry_key.isEmpty() && !mod_key.isEmpty() && entry_key == mod_key) return true;
	const auto entry_name = entry.value(QStringLiteral("name")).toString();
	const auto mod_name   = mod.value(QStringLiteral("name")).toString();
	if (!entry_name.isEmpty() && entry_name == mod_name) return true;
	for (const auto& alias: mod.value(QStringLiteral("replaces")).toArray()) {
		if (!alias.toString().isEmpty() && entry_name == alias.toString()) return true;
	}
	return false;
}

QStringList ExtractModKeys(const QJsonObject& ctrl) {
	QStringList keys;
	if (ctrl.contains(QStringLiteral("mod_keys"))) {
		for (const auto& v: ctrl.value(QStringLiteral("mod_keys")).toArray()) {
			const auto s = v.toString();
			if (!s.isEmpty()) keys << s;
		}
	}
	const auto single = ctrl.value(QStringLiteral("mod_key")).toString();
	if (!single.isEmpty() && !keys.contains(single)) keys << single;
	return keys;
}

QFrame* MakeDivider() {
	auto* line = new QFrame;
	line->setFrameShape(QFrame::HLine);
	line->setProperty("divider", true);
	return line;
}

QFrame* MakeBanner(const QString& severity, const QString& text, QLabel** out_label = nullptr) {
	auto* frame  = new QFrame;
	frame->setProperty("banner", severity);
	auto* layout = new QHBoxLayout(frame);
	layout->setContentsMargins(14, 10, 14, 10);
	auto* label = new QLabel(text);
	label->setWordWrap(true);
	label->setProperty("textStyle", QStringLiteral("Body/Description"));
	layout->addWidget(label, 1);
	if (out_label != nullptr) *out_label = label;
	return frame;
}

QLabel* MakeSectionHeading(const QString& text) {
	auto* label = new QLabel(text);
	label->setProperty("textStyle", QStringLiteral("Heading/Section"));
	label->setProperty("spaced", true);
	return label;
}

bool IsCollisionDependentControl(const QString& id) {
	return id == QLatin1String("cloth_contacts") ||
	       id == QLatin1String("cloth_no_edge_collisions") ||
	       id == QLatin1String("cloth_no_maintain_side") ||
	       id == QLatin1String("cloth_no_cross_object") ||
	       id == QLatin1String("cloth_no_ground_plane") ||
	       id == QLatin1String("cloth_no_static_plane") ||
	       id == QLatin1String("fabric_inflate_collisions") ||
	       id == QLatin1String("fabric_plane_offset") ||
	       id == QLatin1String("fabric_plane_sticky");
}

QString DepStateKey(const QString& id) {
	return QStringLiteral("dep_") + id;
}

} // namespace

bool ExperimentalGraphicsWidget::IsDirect1440Eligible(const QSize& effective_output) {
	return effective_output.isValid() && effective_output.width() > 0 && effective_output.height() > 0 &&
	       effective_output.width() <= 2560 && effective_output.height() <= 1440;
}

QJsonObject ExperimentalGraphicsWidget::ApplyDirect1440State(const QJsonObject& root,
                                                             const QJsonObject& mods_catalog,
                                                             const QSize&       effective_output) {
	QJsonObject direct_mod;
	for (const auto& v: mods_catalog.value(QStringLiteral("mods")).toArray()) {
		const auto o = v.toObject();
		if (o.value(QStringLiteral("key")).toString() == QLatin1String("scaling_direct1440v2")) {
			direct_mod = o;
			break;
		}
	}
	if (direct_mod.isEmpty()) return root;

	const auto ui_state = root.value(QStringLiteral("ui_state")).toObject();
	const bool wanted   = ui_state.value(QStringLiteral("scaling_direct1440v2_wanted")).toBool(false);
	const bool active   = wanted && IsDirect1440Eligible(effective_output);

	QJsonArray out_mods;
	bool       found = false;
	for (const auto& v: root.value(QStringLiteral("mods")).toArray()) {
		const auto entry = v.toObject();
		if (EntryMatchesMod(entry, direct_mod)) {
			if (active && !found) {
				out_mods.append(MakePlanEntryFromCatalog(direct_mod, true));
				found = true;
			}
			continue;
		}
		out_mods.append(v);
	}
	if (active && !found) {
		out_mods.append(MakePlanEntryFromCatalog(direct_mod, true));
	}
	QJsonObject out_root = root;
	out_root.insert(QStringLiteral("mods"), out_mods);
	return out_root;
}

ExperimentalGraphicsWidget::ExperimentalGraphicsWidget(QWidget* parent): QWidget(parent) {
	setObjectName(QStringLiteral("page_experimental"));
	LoadCatalogs();
	BuildUi();
	LauncherTheme::ApplyTextStyles(this);
}

void ExperimentalGraphicsWidget::LoadCatalogs() {
	m_exp_catalog  = LoadJsonResource(kExpCatalogPath);
	m_mods_catalog = LoadJsonResource(kModsCatalogPath);
	m_mods_by_key.clear();
	m_managed_keys.clear();
	for (const auto& v: m_mods_catalog.value(QStringLiteral("mods")).toArray()) {
		const auto mod = v.toObject();
		const auto key = mod.value(QStringLiteral("key")).toString();
		if (key.isEmpty()) continue;
		m_mods_by_key.insert(key, mod);
		if (mod.value(QStringLiteral("surface")).toString() == QLatin1String("experimental") ||
		    key == QLatin1String("render1080")) {
			m_managed_keys.insert(key);
		}
	}
}

QJsonObject ExperimentalGraphicsWidget::FindModByKey(const QString& key) const {
	return m_mods_by_key.value(key);
}

void ExperimentalGraphicsWidget::BuildUi() {
	auto* root = new QVBoxLayout(this);
	root->setContentsMargins(48, 36, 48, 28);
	root->setSpacing(12);

	m_eyebrow = new QLabel(QString::fromUtf8("GHOST OF YOTEI"));
	m_eyebrow->setProperty("textStyle", QStringLiteral("Label/Eyebrow"));
	m_eyebrow->setProperty("tone", QStringLiteral("secondary"));
	root->addWidget(m_eyebrow);

	auto* title = new QLabel(tr("Experimental"));
	title->setProperty("textStyle", QStringLiteral("Heading/Title"));
	root->addWidget(title);

	auto* lead = new QLabel(tr("Adjust graphics, clothing and particles. Changes take effect the next time you start the game."));
	lead->setWordWrap(true);
	lead->setProperty("textStyle", QStringLiteral("Body/Lead"));
	lead->setProperty("tone", QStringLiteral("secondary"));
	root->addWidget(lead);

	m_compat_banner = MakeBanner(QStringLiteral("warning"), QString(), &m_compat_label);
	m_compat_banner->setVisible(false);
	root->addWidget(m_compat_banner);

	// 6 Subtabs: Graphics & Profiles, Cutscenes, Diagnostics, Cloth and hair, Fabric properties, Particles
	m_tabs = new QTabWidget(this);
	m_tabs->setObjectName(QStringLiteral("experimental_tabs"));
	m_tabs->addTab(BuildGraphicsTab(), tr("Graphics && Profiles"));
	m_tabs->addTab(BuildCutscenesTab(), tr("Cutscenes"));
	m_tabs->addTab(BuildCatalogSubtab(QStringLiteral("cloth"), true), tr("Cloth and hair"));
	m_tabs->addTab(BuildCatalogSubtab(QStringLiteral("fabric"), false), tr("Fabric properties"));
	m_tabs->addTab(BuildCatalogSubtab(QStringLiteral("particles"), false), tr("Particles"));
	m_tabs->addTab(BuildDiagnosticsTab(), tr("Debug"));
	connect(m_tabs, &QTabWidget::currentChanged, this, [this](int) { UpdateDiagnostics(); });
	root->addWidget(m_tabs, 1);

	m_status_label = new QLabel;
	m_status_label->setWordWrap(true);
	m_status_label->setProperty("textStyle", QStringLiteral("Body/Description"));
	m_status_label->setProperty("tone", QStringLiteral("secondary"));
	root->addWidget(m_status_label);
}

QWidget* ExperimentalGraphicsWidget::BuildSpoiler(const QString& title, const QString& warning_text,
                                                  QWidget* content, bool start_expanded,
                                                  QToolButton** out_button) {
	auto* box    = new QWidget;
	auto* layout = new QVBoxLayout(box);
	layout->setContentsMargins(0, 18, 0, 0);
	layout->setSpacing(8);

	auto* btn = new QToolButton(box);
	btn->setProperty("spoilerToggle", true);
	btn->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
	btn->setIcon(QIcon(start_expanded ? QStringLiteral(":/icons/chevron-up.svg")
	                                  : QStringLiteral(":/icons/chevron-down.svg")));
	btn->setText(title);
	btn->setCheckable(true);
	btn->setChecked(start_expanded);
	btn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	layout->addWidget(btn);

	auto* container = new QWidget(box);
	auto* inner     = new QVBoxLayout(container);
	inner->setContentsMargins(8, 8, 8, 8);
	inner->setSpacing(4);
	if (!warning_text.isEmpty()) {
		inner->addWidget(MakeBanner(QStringLiteral("warning"), warning_text));
	}
	inner->addWidget(content);
	container->setVisible(start_expanded);
	layout->addWidget(container);

	connect(btn, &QToolButton::toggled, container, [btn, container](bool checked) {
		container->setVisible(checked);
		btn->setIcon(QIcon(checked ? QStringLiteral(":/icons/chevron-up.svg")
		                           : QStringLiteral(":/icons/chevron-down.svg")));
	});
	if (out_button != nullptr) *out_button = btn;
	return box;
}

bool ExperimentalGraphicsWidget::ConfirmGlobalPhysicsOff(const QString& source_label) {
	if (m_suppress_confirm) return true;
	const auto ans = QMessageBox::warning(
	    this,
	    tr("Stop clothing and hair motion?"),
	    tr("%1 stops clothing and hair motion during gameplay and cutscenes. Continue?").arg(source_label),
	    QMessageBox::Yes | QMessageBox::Cancel,
	    QMessageBox::Cancel);
	return ans == QMessageBox::Yes;
}

QWidget* ExperimentalGraphicsWidget::BuildControlRow(ControlBinding& binding) {
	auto* row   = new QWidget;
	auto* outer = new QVBoxLayout(row);
	outer->setContentsMargins(0, 10, 0, 0);
	outer->setSpacing(10);

	auto* line = new QHBoxLayout;
	line->setSpacing(24);
	auto* name = new QLabel(binding.label);
	name->setMinimumWidth(280);
	name->setMaximumWidth(280);
	name->setWordWrap(true);
	name->setProperty("textStyle", QStringLiteral("Body/Strong"));
	line->addWidget(name, 0, Qt::AlignTop);

	auto* col = new QVBoxLayout;
	col->setSpacing(6);

	if (binding.type == QLatin1String("dropdown")) {
		auto* combo = new QComboBox;
		combo->setProperty("select", true);
		combo->setProperty("textStyle", QStringLiteral("Body/Default"));
		combo->setMinimumSize(420, 40);
		combo->setMaximumSize(420, 40);
		for (const auto& ov: binding.options) {
			const auto opt = ov.toObject();
			combo->addItem(opt.value(QStringLiteral("label_en")).toString(),
			               opt.value(QStringLiteral("id")).toString());
		}
		connect(combo, &QComboBox::activated, this, [this, id = binding.id](int) {
			if (m_loading_ui || !m_compatible) return;
			if (!m_control_index.contains(id)) return;
			auto* cb       = m_controls[m_control_index.value(id)].combo;
			const auto val = cb->currentData().toString();
			if (id == QLatin1String("cloth_simulation") && val == QLatin1String("zero")) {
				if (!ConfirmGlobalPhysicsOff(tr("Off everywhere"))) {
					const QSignalBlocker blocker(cb);
					const int prev = cb->findData(m_prev_dropdown_values.value(id, QStringLiteral("stock")));
					cb->setCurrentIndex(prev >= 0 ? prev : 0);
					return;
				}
			}
			m_prev_dropdown_values.insert(id, val);
			WriteUiToPlan(id);
		});
		combo->setAccessibleName(binding.label);
		binding.combo = combo;
		col->addWidget(combo, 0, Qt::AlignLeft);
	} else {
		auto* toggle = new QCheckBox;
		toggle->setProperty("toggle", true);
		connect(toggle, &QCheckBox::toggled, this, [this, id = binding.id](bool) {
			if (m_loading_ui || !m_compatible) return;
			WriteUiToPlan(id);
		});
		toggle->setAccessibleName(binding.label);
		binding.toggle = toggle;
		col->addWidget(toggle, 0, Qt::AlignLeft);
	}

	auto* desc = new QLabel(binding.description);
	desc->setWordWrap(true);
	desc->setProperty("textStyle", QStringLiteral("Body/Description"));
	desc->setProperty("tone", QStringLiteral("secondary"));
	col->addWidget(desc);

	if (binding.id == QLatin1String("scaling_direct1440v2")) {
		auto* note = new QLabel;
		note->setWordWrap(true);
		note->setProperty("textStyle", QStringLiteral("Label/Caption"));
		note->setProperty("tone", QStringLiteral("secondary"));
		binding.status_note = note;
		col->addWidget(note);
	}

	line->addLayout(col, 1);
	outer->addLayout(line);
	outer->addWidget(MakeDivider());
	binding.row_widget = row;
	return row;
}

QWidget* ExperimentalGraphicsWidget::BuildGraphicsTab() {
	auto* scroll = new QScrollArea;
	scroll->setObjectName(QStringLiteral("experimental_scroll_graphics"));
	scroll->setWidgetResizable(true);
	scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

	auto* body = new QWidget;
	body->setObjectName(QStringLiteral("experimental_subtab_graphics"));
	auto* layout = new QVBoxLayout(body);
	layout->setContentsMargins(0, 16, 16, 24);
	layout->setSpacing(6);

	// Profile bar
	auto* profile_row = new QHBoxLayout;
	profile_row->setSpacing(12);
	auto* prof_label = new QLabel(tr("Profile:"));
	prof_label->setProperty("textStyle", QStringLiteral("Body/Strong"));
	profile_row->addWidget(prof_label);

	m_profile_combo = new QComboBox;
	m_profile_combo->setProperty("select", true);
	m_profile_combo->setProperty("textStyle", QStringLiteral("Body/Default"));
	m_profile_combo->setMinimumSize(360, 40);
	m_profile_combo->setMaximumSize(360, 40);
	for (const auto& pv: m_exp_catalog.value(QStringLiteral("profiles")).toArray()) {
		const auto po = pv.toObject();
		m_profile_combo->addItem(po.value(QStringLiteral("label_en")).toString(),
		                         po.value(QStringLiteral("id")).toString());
	}
	m_profile_combo->addItem(tr("Custom"), QStringLiteral("custom"));
	connect(m_profile_combo, &QComboBox::activated, this, [this](int) {
		if (m_loading_ui || !m_compatible) return;
		const auto id = m_profile_combo->currentData().toString();
		if (id != QLatin1String("custom")) ApplyProfile(id);
	});
	profile_row->addWidget(m_profile_combo);

	m_reset_button = new QPushButton(tr("Reset to Stock"));
	m_reset_button->setProperty("kind", QStringLiteral("secondary"));
	m_reset_button->setProperty("textStyle", QStringLiteral("Label/Button"));
	connect(m_reset_button, &QPushButton::clicked, this, [this]() {
		if (!m_compatible) return;
		ResetToStock();
	});
	profile_row->addWidget(m_reset_button);
	profile_row->addStretch(1);
	layout->addLayout(profile_row);

	auto* prof_hint = new QLabel(tr("Reset to Stock restores Graphics and Cutscenes and removes the frame preparation limit. Other tabs keep their settings."));
	prof_hint->setWordWrap(true);
	prof_hint->setProperty("textStyle", QStringLiteral("Label/Caption"));
	prof_hint->setProperty("tone", QStringLiteral("secondary"));
	layout->addWidget(prof_hint);
	layout->addWidget(MakeDivider());

	for (const auto& tv: m_exp_catalog.value(QStringLiteral("subtabs")).toArray()) {
		const auto tab = tv.toObject();
		if (tab.value(QStringLiteral("id")).toString() != QLatin1String("graphics")) continue;
		for (const auto& sv: tab.value(QStringLiteral("sections")).toArray()) {
			const auto sec     = sv.toObject();
			const bool spoiler = sec.value(QStringLiteral("in_spoiler")).toBool(false);
			const auto heading = sec.value(QStringLiteral("title_en")).toString();

			auto* target_widget = spoiler ? new QWidget : nullptr;
			auto* target_layout = spoiler ? new QVBoxLayout(target_widget) : layout;
			if (spoiler) {
				target_layout->setContentsMargins(0, 0, 0, 0);
				target_layout->setSpacing(4);
			} else {
				layout->addWidget(MakeSectionHeading(heading));
			}

			for (const auto& cv: sec.value(QStringLiteral("controls")).toArray()) {
				const auto ctrl = cv.toObject();
				ControlBinding b;
				b.id              = ctrl.value(QStringLiteral("id")).toString();
				b.type            = ctrl.value(QStringLiteral("type")).toString();
				b.subtab          = QStringLiteral("graphics");
				b.section         = sec.value(QStringLiteral("id")).toString();
				b.mutex_group     = ctrl.value(QStringLiteral("mutex_group")).toString();
				b.label           = ctrl.value(QStringLiteral("label_en")).toString();
				b.description     = ctrl.value(QStringLiteral("description_en")).toString();
				b.toggle_mod_keys = ExtractModKeys(ctrl);
				b.options         = ctrl.value(QStringLiteral("options")).toArray();

				const int idx = m_controls.size();
				m_controls.append(b);
				m_control_index.insert(b.id, idx);
				target_layout->addWidget(BuildControlRow(m_controls[idx]));
			}

			for (const auto& iv: sec.value(QStringLiteral("items")).toArray()) {
				const auto item = iv.toObject();
				auto* lbl = new QLabel(QStringLiteral("\u2022 %1 — %2")
				                           .arg(item.value(QStringLiteral("label_en")).toString(),
				                                item.value(QStringLiteral("description_en")).toString()));
				lbl->setWordWrap(true);
				lbl->setProperty("textStyle", QStringLiteral("Body/Description"));
				lbl->setProperty("tone", QStringLiteral("secondary"));
				target_layout->addWidget(lbl);
			}

			if (spoiler) {
				layout->addWidget(BuildSpoiler(heading,
				                               sec.value(QStringLiteral("warning_en")).toString(
				                                   tr("For cost-per-feature benchmarks and aggressive low-end presets.")),
				                               target_widget, false, &m_graphics_spoiler));
			}
		}
	}

	layout->addStretch(1);
	scroll->setWidget(body);
	return scroll;
}

QWidget* ExperimentalGraphicsWidget::BuildCutscenesTab() {
	auto* scroll = new QScrollArea;
	scroll->setObjectName(QStringLiteral("experimental_scroll_cutscenes"));
	scroll->setWidgetResizable(true);
	scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

	auto* body = new QWidget;
	body->setObjectName(QStringLiteral("experimental_subtab_cutscenes"));
	auto* layout = new QVBoxLayout(body);
	layout->setContentsMargins(0, 16, 16, 24);
	layout->setSpacing(6);

	for (const auto& tv: m_exp_catalog.value(QStringLiteral("subtabs")).toArray()) {
		const auto tab = tv.toObject();
		if (tab.value(QStringLiteral("id")).toString() != QLatin1String("cutscenes")) continue;
		for (const auto& sv: tab.value(QStringLiteral("sections")).toArray()) {
			const auto sec     = sv.toObject();
			const bool spoiler = sec.value(QStringLiteral("in_spoiler")).toBool(false);
			const auto heading = sec.value(QStringLiteral("title_en")).toString();

			auto* target_widget = spoiler ? new QWidget : nullptr;
			auto* target_layout = spoiler ? new QVBoxLayout(target_widget) : layout;
			if (spoiler) {
				target_layout->setContentsMargins(0, 0, 0, 0);
				target_layout->setSpacing(4);
			} else {
				layout->addWidget(MakeSectionHeading(heading));
			}

			for (const auto& cv: sec.value(QStringLiteral("controls")).toArray()) {
				const auto ctrl = cv.toObject();
				ControlBinding b;
				b.id              = ctrl.value(QStringLiteral("id")).toString();
				b.type            = ctrl.value(QStringLiteral("type")).toString();
				b.subtab          = QStringLiteral("cutscenes");
				b.section         = sec.value(QStringLiteral("id")).toString();
				b.mutex_group     = ctrl.value(QStringLiteral("mutex_group")).toString();
				b.label           = ctrl.value(QStringLiteral("label_en")).toString();
				b.description     = ctrl.value(QStringLiteral("description_en")).toString();
				b.toggle_mod_keys = ExtractModKeys(ctrl);
				b.options         = ctrl.value(QStringLiteral("options")).toArray();

				const int idx = m_controls.size();
				m_controls.append(b);
				m_control_index.insert(b.id, idx);
				target_layout->addWidget(BuildControlRow(m_controls[idx]));
			}

			for (const auto& iv: sec.value(QStringLiteral("items")).toArray()) {
				const auto item = iv.toObject();
				auto* lbl = new QLabel(QStringLiteral("\u2022 %1 — %2")
				                           .arg(item.value(QStringLiteral("label_en")).toString(),
				                                item.value(QStringLiteral("description_en")).toString()));
				lbl->setWordWrap(true);
				lbl->setProperty("textStyle", QStringLiteral("Body/Description"));
				lbl->setProperty("tone", QStringLiteral("secondary"));
				target_layout->addWidget(lbl);
			}

			if (spoiler) {
				layout->addWidget(BuildSpoiler(heading, sec.value(QStringLiteral("warning_en")).toString(),
				                               target_widget, false, nullptr));
			}
		}
	}

	layout->addStretch(1);
	scroll->setWidget(body);
	return scroll;
}

QWidget* ExperimentalGraphicsWidget::BuildCatalogSubtab(const QString& subtab_id, bool with_cloth_presets) {
	auto* scroll = new QScrollArea;
	scroll->setObjectName(QStringLiteral("experimental_scroll_") + subtab_id);
	scroll->setWidgetResizable(true);
	scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

	auto* body = new QWidget;
	body->setObjectName(QStringLiteral("experimental_subtab_") + subtab_id);
	auto* layout = new QVBoxLayout(body);
	layout->setContentsMargins(0, 16, 16, 24);
	layout->setSpacing(6);

	QJsonObject tab;
	for (const auto& tv: m_exp_catalog.value(QStringLiteral("subtabs")).toArray()) {
		const auto t = tv.toObject();
		if (t.value(QStringLiteral("id")).toString() == subtab_id) {
			tab = t;
			break;
		}
	}

	const auto notice = tab.value(QStringLiteral("banner_notice_en")).toString();
	if (!notice.isEmpty()) {
		layout->addWidget(MakeBanner(tab.value(QStringLiteral("banner_status")).toString(QStringLiteral("info")), notice));
	}

	auto* bar = new QHBoxLayout;
	bar->setSpacing(12);
	if (with_cloth_presets) {
		auto* lbl = new QLabel(tr("Cloth preset:"));
		lbl->setProperty("textStyle", QStringLiteral("Body/Strong"));
		bar->addWidget(lbl);

		m_cloth_preset_combo = new QComboBox;
		m_cloth_preset_combo->setProperty("select", true);
		m_cloth_preset_combo->setProperty("textStyle", QStringLiteral("Body/Default"));
		m_cloth_preset_combo->setMinimumSize(280, 40);
		m_cloth_preset_combo->setMaximumSize(280, 40);
		for (const auto& pv: tab.value(QStringLiteral("presets")).toArray()) {
			const auto po = pv.toObject();
			m_cloth_preset_combo->addItem(po.value(QStringLiteral("label_en")).toString(),
			                              po.value(QStringLiteral("id")).toString());
		}
		m_cloth_preset_combo->addItem(tr("Custom"), QStringLiteral("custom"));
		connect(m_cloth_preset_combo, &QComboBox::activated, this, [this](int) {
			if (m_loading_ui || !m_compatible) return;
			const auto id = m_cloth_preset_combo->currentData().toString();
			if (id == QLatin1String("custom")) return;
			if (id == QLatin1String("physics_off")) {
				if (!ConfirmGlobalPhysicsOff(tr("The Physics Off preset"))) {
					UpdateClothPresetCombo();
					return;
				}
			}
			ApplyClothPreset(id);
		});
		bar->addWidget(m_cloth_preset_combo);
	}

	auto* reset_btn = new QPushButton(tr("Reset tab to Original"));
	reset_btn->setProperty("kind", QStringLiteral("secondary"));
	reset_btn->setProperty("textStyle", QStringLiteral("Label/Button"));
	connect(reset_btn, &QPushButton::clicked, this, [this, subtab_id]() {
		if (!m_compatible) return;
		ResetSubtabToOriginal(subtab_id);
	});
	bar->addWidget(reset_btn);
	bar->addStretch(1);
	layout->addLayout(bar);
	layout->addWidget(MakeDivider());

	if (subtab_id == QLatin1String("cloth")) m_cloth_reset_button = reset_btn;
	if (subtab_id == QLatin1String("fabric")) m_fabric_reset_button = reset_btn;
	if (subtab_id == QLatin1String("particles")) m_particles_reset_button = reset_btn;

	if (with_cloth_presets) {
		m_cloth_zero_banner = MakeBanner(
		    QStringLiteral("warning"),
		    tr("Clothing and hair motion is off throughout the game."));
		m_cloth_zero_banner->setVisible(false);
		layout->addWidget(m_cloth_zero_banner);
	}

	for (const auto& sv: tab.value(QStringLiteral("sections")).toArray()) {
		const auto sec     = sv.toObject();
		const auto heading = sec.value(QStringLiteral("title_en")).toString();
		if (!heading.isEmpty()) layout->addWidget(MakeSectionHeading(heading));

		for (const auto& cv: sec.value(QStringLiteral("controls")).toArray()) {
			const auto ctrl = cv.toObject();
			ControlBinding b;
			b.id              = ctrl.value(QStringLiteral("id")).toString();
			b.type            = ctrl.value(QStringLiteral("type")).toString();
			b.subtab          = subtab_id;
			b.section         = sec.value(QStringLiteral("id")).toString();
			b.mutex_group     = ctrl.value(QStringLiteral("mutex_group")).toString();
			b.label           = ctrl.value(QStringLiteral("label_en")).toString();
			b.description     = ctrl.value(QStringLiteral("description_en")).toString();
			b.toggle_mod_keys = ExtractModKeys(ctrl);
			b.options         = ctrl.value(QStringLiteral("options")).toArray();

			const int idx = m_controls.size();
			m_controls.append(b);
			m_control_index.insert(b.id, idx);
			layout->addWidget(BuildControlRow(m_controls[idx]));
		}

		for (const auto& iv: sec.value(QStringLiteral("items")).toArray()) {
			const auto item = iv.toObject();
			auto* lbl = new QLabel(QStringLiteral("\u2022 %1 — %2")
			                           .arg(item.value(QStringLiteral("label_en")).toString(),
			                                item.value(QStringLiteral("description_en")).toString()));
			lbl->setWordWrap(true);
			lbl->setProperty("textStyle", QStringLiteral("Body/Description"));
			lbl->setProperty("tone", QStringLiteral("secondary"));
			layout->addWidget(lbl);
		}
	}

	layout->addStretch(1);
	scroll->setWidget(body);
	return scroll;
}

QWidget* ExperimentalGraphicsWidget::BuildDiagnosticsTab() {
	auto* scroll = new QScrollArea;
	scroll->setObjectName(QStringLiteral("experimental_scroll_diagnostics"));
	scroll->setWidgetResizable(true);
	scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

	auto* body = new QWidget;
	body->setObjectName(QStringLiteral("experimental_subtab_diagnostics"));
	auto* layout = new QVBoxLayout(body);
	layout->setContentsMargins(0, 16, 16, 24);
	layout->setSpacing(10);

	// Diagnostics toggles (VRAM anomaly, Shadow Watch, runtime rollback switches)
	for (const auto& tv: m_exp_catalog.value(QStringLiteral("subtabs")).toArray()) {
		const auto tab = tv.toObject();
		if (tab.value(QStringLiteral("id")).toString() != QLatin1String("diagnostics")) continue;
		const auto ctrls = tab.value(QStringLiteral("controls")).toArray();
		if (!ctrls.isEmpty()) {
			layout->addWidget(MakeSectionHeading(tr("Performance and troubleshooting")));
			layout->addWidget(MakeBanner(QStringLiteral("info"), tr("The game log includes frame rate, average and longest frame time, and pauses of 100 ms or more every five seconds. Press F2 in the game to see performance. Video memory alerts stay on.")));
			layout->addWidget(MakeSectionHeading(tr("Detailed recording")));
			layout->addWidget(MakeBanner(QStringLiteral("warning"), tr("Leave these off for normal play. Detailed logs can slow down the game and use extra disk space. Restart the game after changing a setting.")));
			for (const auto& cv: ctrls) {
				const auto ctrl = cv.toObject();
				ControlBinding b;
				b.id              = ctrl.value(QStringLiteral("id")).toString();
				b.type            = ctrl.value(QStringLiteral("type")).toString();
				b.subtab          = QStringLiteral("diagnostics");
				if (b.id == QLatin1String("disable_pf28")) layout->addWidget(MakeSectionHeading(tr("Troubleshoot visual issues")));
				b.section         = QStringLiteral("diagnostics_logging");
				b.mutex_group     = ctrl.value(QStringLiteral("mutex_group")).toString();
				b.label           = ctrl.value(QStringLiteral("label_en")).toString();
				b.description     = ctrl.value(QStringLiteral("description_en")).toString();
				b.toggle_mod_keys = ExtractModKeys(ctrl);
				b.options         = ctrl.value(QStringLiteral("options")).toArray();

				const int idx = m_controls.size();
				m_controls.append(b);
				m_control_index.insert(b.id, idx);
				layout->addWidget(BuildControlRow(m_controls[idx]));
			}
		}
	}

	layout->addWidget(MakeSectionHeading(tr("How these settings interact")));
	m_warnings_host = new QWidget;
	auto* wlayout   = new QVBoxLayout(m_warnings_host);
	wlayout->setContentsMargins(0, 0, 0, 0);
	wlayout->setSpacing(6);
	layout->addWidget(m_warnings_host);

	layout->addWidget(MakeSectionHeading(tr("Selected effects")));
	auto* actions = new QHBoxLayout;
	m_copy_summary_button = new QPushButton(tr("Copy settings summary"));
	m_copy_summary_button->setProperty("kind", QStringLiteral("secondary"));
	connect(m_copy_summary_button, &QPushButton::clicked, this, [this]() {
		if (m_effect_summary) QApplication::clipboard()->setText(m_effect_summary->toPlainText());
		m_status_label->setText(tr("Settings copied."));
	});
	actions->addWidget(m_copy_summary_button);
	m_diag_reset_btn = new QPushButton(tr("Reset Experimental to Stock"));
	m_diag_reset_btn->setProperty("kind", QStringLiteral("secondary"));
	m_diag_reset_btn->setProperty("textStyle", QStringLiteral("Label/Button"));
	connect(m_diag_reset_btn, &QPushButton::clicked, this, [this]() {
		if (m_compatible) ResetAllExperimentalToStock();
	});
	actions->addWidget(m_diag_reset_btn);
	actions->addStretch(1);
	layout->addLayout(actions);

	m_effect_summary = new QPlainTextEdit;
	m_effect_summary->setObjectName(QStringLiteral("effect_summary"));
	m_effect_summary->setReadOnly(true);
	m_effect_summary->setMinimumHeight(220);
	layout->addWidget(m_effect_summary);

	layout->addStretch(1);
	scroll->setWidget(body);
	return scroll;
}

void ExperimentalGraphicsWidget::SetCurrentSubtab(int index) {
	if (m_tabs != nullptr && index >= 0 && index < m_tabs->count()) {
		m_tabs->setCurrentIndex(index);
		UpdateDiagnostics();
	}
}

void ExperimentalGraphicsWidget::SetFirstSpoilerExpanded(bool expanded) {
	if (m_graphics_spoiler != nullptr) {
		m_graphics_spoiler->setChecked(expanded);
	}
}

bool ExperimentalGraphicsWidget::IsControlEffectivelyDisabled(const QString& control_id) const {
	if (control_id == QLatin1String("cloth_ignore_actor_overrides")) {
		return CurrentControlValueString(QStringLiteral("cloth_solver_iterations")) != QLatin1String("stock");
	}
	if (IsCollisionDependentControl(control_id)) {
		return CurrentControlValueString(QStringLiteral("cloth_disable_all_collisions")) == QLatin1String("true");
	}
	if (control_id == QLatin1String("particle_density_cut")) {
		return CurrentControlValueString(QStringLiteral("particle_density")) == QLatin1String("stock");
	}
	if (control_id == QLatin1String("particle_limit_cut")) {
		return CurrentControlValueString(QStringLiteral("particle_limit")) == QLatin1String("stock");
	}
	return false;
}

void ExperimentalGraphicsWidget::UpdateDependentEnabledStates() {
	if (m_cloth_zero_banner != nullptr) {
		m_cloth_zero_banner->setVisible(
		    CurrentControlValueString(QStringLiteral("cloth_simulation")) == QLatin1String("zero"));
	}
	for (auto& b: m_controls) {
		const bool enable = m_compatible && !IsControlEffectivelyDisabled(b.id);
		if (b.combo != nullptr) b.combo->setEnabled(enable);
		if (b.toggle != nullptr) b.toggle->setEnabled(enable);
	}
}

void ExperimentalGraphicsWidget::SetControlsEnabled(bool enabled) {
	if (m_profile_combo != nullptr) m_profile_combo->setEnabled(enabled);
	if (m_cloth_preset_combo != nullptr) m_cloth_preset_combo->setEnabled(enabled);
	if (m_reset_button != nullptr) m_reset_button->setEnabled(enabled);
	if (m_cloth_reset_button != nullptr) m_cloth_reset_button->setEnabled(enabled);
	if (m_fabric_reset_button != nullptr) m_fabric_reset_button->setEnabled(enabled);
	if (m_particles_reset_button != nullptr) m_particles_reset_button->setEnabled(enabled);
	if (m_diag_reset_btn != nullptr) m_diag_reset_btn->setEnabled(enabled);
	for (auto& b: m_controls) {
		if (b.combo != nullptr) b.combo->setEnabled(enabled);
		if (b.toggle != nullptr) b.toggle->setEnabled(enabled);
	}
}

void ExperimentalGraphicsWidget::Refresh(const ConfigurationItem* item, const QSize& effective_display_output) {
	m_title_id         = item != nullptr ? item->GetInfo().title_id.trimmed().toUpper() : QString();
	m_game_version     = item != nullptr ? item->GetInfo().gameVersion.trimmed() : QString();
	m_effective_output = effective_display_output;

	m_compatible = (item != nullptr && m_title_id == QLatin1String(kSupportedTitle) &&
	                m_game_version == QLatin1String(kSupportedVersion));
	if (m_compatible) {
		m_compat_banner->setVisible(false);
		m_eyebrow->setText(tr("GHOST OF YOTEI"));
	} else {
		const auto installed = item == nullptr ? tr("none selected")
		                                       : m_game_version;
		m_compat_label->setText(
		    tr("Select Ghost of Yotei version 02.002.000 to use these settings. Current version: %1.")
		        .arg(installed));
		m_compat_banner->setVisible(true);
	}

	SetControlsEnabled(m_compatible);
	ReadPlanFromDisk();
	ApplyPlanToUi();
	UpdateDependentEnabledStates();
	UpdateDirect1440Status();
	UpdateProfileCombo();
	UpdateClothPresetCombo();
	UpdateDiagnostics();
}

void ExperimentalGraphicsWidget::ReadPlanFromDisk() {
	m_plan_data.clear();
	m_plan_root = QJsonObject {};
	if (m_title_id.isEmpty()) return;
	if (QFile f(Cheats::PlanPath(m_title_id)); f.open(QIODevice::ReadOnly)) {
		m_plan_data = f.readAll();
		m_plan_root = QJsonDocument::fromJson(m_plan_data).object();
	}
}

QString ExperimentalGraphicsWidget::ActiveOptionId(const ControlBinding& binding,
                                                   const QSet<QString>&  enabled_keys,
                                                   const QJsonObject&    /*ui_state*/) const {
	if (binding.id == QLatin1String("gfx_lead_queue")) {
		if (enabled_keys.contains(QStringLiteral("gfx_lead_d"))) return QStringLiteral("d");
		if (enabled_keys.contains(QStringLiteral("gfx_lead_b"))) return QStringLiteral("b");
		if (enabled_keys.contains(QStringLiteral("gfx_lead_a"))) return QStringLiteral("a");
		return QStringLiteral("0");
	}
	QString empty_option;
	for (const auto& ov: binding.options) {
		const auto opt = ov.toObject();
		const auto id  = opt.value(QStringLiteral("id")).toString();
		const auto mks = opt.value(QStringLiteral("mod_keys")).toArray();
		if (mks.isEmpty()) {
			empty_option = id;
			continue;
		}
		bool all_on = true;
		for (const auto& mk: mks) {
			if (!enabled_keys.contains(mk.toString())) {
				all_on = false;
				break;
			}
		}
		if (all_on) return id;
	}
	return empty_option;
}

bool ExperimentalGraphicsWidget::IsToggleChecked(const ControlBinding& binding,
                                                 const QSet<QString>&  enabled_keys,
                                                 const QJsonObject&    ui_state) const {
	if (binding.id == QLatin1String("scaling_direct1440v2")) {
		return ui_state.value(QStringLiteral("scaling_direct1440v2_wanted")).toBool(false);
	}
	if (binding.id == QLatin1String("cutscene_csm_cache_keep")) {
		if (ui_state.contains(QStringLiteral("cutscene_csm_cache_source_graphics"))) {
			return ui_state.value(QStringLiteral("cutscene_csm_cache_source_graphics")).toBool(false);
		}
		return enabled_keys.contains(QStringLiteral("cutscene_csm_cache_keep")) &&
		       !enabled_keys.contains(QStringLiteral("cutscene_shadows_lighting_extra"));
	}
	if (binding.id == QLatin1String("cutscene_shadows_lighting")) {
		if (ui_state.contains(QStringLiteral("cutscene_csm_cache_source_cutscenes"))) {
			return ui_state.value(QStringLiteral("cutscene_csm_cache_source_cutscenes")).toBool(false);
		}
		return enabled_keys.contains(QStringLiteral("cutscene_shadows_lighting_extra"));
	}
	if (binding.id == QLatin1String("cloth_no_edge_collisions")) {
		if (enabled_keys.contains(QStringLiteral("cloth_disable_all_collisions")) &&
		    ui_state.contains(DepStateKey(binding.id))) {
			return ui_state.value(DepStateKey(binding.id)).toBool(false);
		}
		return enabled_keys.contains(QStringLiteral("cloth_no_edge_cpu")) ||
		       enabled_keys.contains(QStringLiteral("cloth_mask_no_edge")) ||
		       enabled_keys.contains(QStringLiteral("cloth_mask_no_edge_cross"));
	}
	if (binding.id == QLatin1String("cloth_no_cross_object")) {
		if (enabled_keys.contains(QStringLiteral("cloth_disable_all_collisions")) &&
		    ui_state.contains(DepStateKey(binding.id))) {
			return ui_state.value(DepStateKey(binding.id)).toBool(false);
		}
		return enabled_keys.contains(QStringLiteral("cloth_mask_no_cross")) ||
		       enabled_keys.contains(QStringLiteral("cloth_mask_no_edge_cross"));
	}
	if (ui_state.contains(DepStateKey(binding.id))) {
		const bool dep_disabled = (binding.id == QLatin1String("cloth_ignore_actor_overrides") &&
		                           (enabled_keys.contains(QStringLiteral("cloth_solver_iter_cap_8")) ||
		                            enabled_keys.contains(QStringLiteral("cloth_solver_iter_cap_4")) ||
		                            enabled_keys.contains(QStringLiteral("cloth_solver_iter_cap_2")) ||
		                            enabled_keys.contains(QStringLiteral("cloth_solver_iter_cap_1")))) ||
		                          (IsCollisionDependentControl(binding.id) &&
		                           enabled_keys.contains(QStringLiteral("cloth_disable_all_collisions"))) ||
		                          (binding.id == QLatin1String("particle_density_cut") &&
		                           !enabled_keys.contains(QStringLiteral("particle_density_75")) &&
		                           !enabled_keys.contains(QStringLiteral("particle_density_50")) &&
		                           !enabled_keys.contains(QStringLiteral("particle_density_25")) &&
		                           !enabled_keys.contains(QStringLiteral("particle_density_10")) &&
		                           !enabled_keys.contains(QStringLiteral("particle_density_0"))) ||
		                          (binding.id == QLatin1String("particle_limit_cut") &&
		                           !enabled_keys.contains(QStringLiteral("particle_limit_2")) &&
		                           !enabled_keys.contains(QStringLiteral("particle_limit_4")) &&
		                           !enabled_keys.contains(QStringLiteral("particle_limit_8")));
		if (dep_disabled) {
			return ui_state.value(DepStateKey(binding.id)).toBool(false);
		}
	}
	if (binding.toggle_mod_keys.isEmpty()) return false;
	for (const auto& mk: binding.toggle_mod_keys) {
		if (!enabled_keys.contains(mk)) return false;
	}
	return true;
}

void ExperimentalGraphicsWidget::ApplyPlanToUi() {
	m_loading_ui = true;
	QSet<QString> enabled_keys;
	for (const auto& v: m_plan_root.value(QStringLiteral("mods")).toArray()) {
		const auto o = v.toObject();
		if (!o.value(QStringLiteral("enabled")).toBool(true)) continue;
		const auto key = o.value(QStringLiteral("key")).toString();
		if (!key.isEmpty()) {
			enabled_keys.insert(key);
		} else {
			const auto name = o.value(QStringLiteral("name")).toString();
			for (auto it = m_mods_by_key.begin(); it != m_mods_by_key.end(); ++it) {
				if (it.value().value(QStringLiteral("name")).toString() == name) {
					enabled_keys.insert(it.key());
				}
			}
		}
	}
	const auto ui_state = m_plan_root.value(QStringLiteral("ui_state")).toObject();

	for (auto& b: m_controls) {
		if (b.combo != nullptr) {
			const QSignalBlocker blocker(b.combo);
			QString active = ActiveOptionId(b, enabled_keys, ui_state);
			if (IsCollisionDependentControl(b.id) &&
			    enabled_keys.contains(QStringLiteral("cloth_disable_all_collisions")) &&
			    ui_state.contains(DepStateKey(b.id))) {
				active = ui_state.value(DepStateKey(b.id)).toString(active);
			}
			const int idx = b.combo->findData(active);
			b.combo->setCurrentIndex(idx >= 0 ? idx : 0);
			m_prev_dropdown_values.insert(b.id, b.combo->currentData().toString());
		} else if (b.toggle != nullptr) {
			const QSignalBlocker blocker(b.toggle);
			b.toggle->setChecked(IsToggleChecked(b, enabled_keys, ui_state));
		}
	}
	m_loading_ui = false;
}

void ExperimentalGraphicsWidget::WriteUiToPlan(const QString& changed_control_id) {
	if (!m_compatible || m_title_id.isEmpty()) return;

	// Resolve mutex conflicts when a control changed.
	if (!changed_control_id.isEmpty() && m_control_index.contains(changed_control_id)) {
		const auto& changed     = m_controls[m_control_index.value(changed_control_id)];
		const bool  force_clear = (changed.id == QLatin1String("internal_resolution"));
		const bool  active      = force_clear ||
		                          (changed.combo != nullptr && changed.combo->currentIndex() > 0) ||
		                          (changed.toggle != nullptr && changed.toggle->isChecked());
		if (active && !changed.mutex_group.isEmpty()) {
			m_loading_ui = true;
			for (auto& other: m_controls) {
				if (other.id == changed.id || other.mutex_group != changed.mutex_group) continue;
				if (other.combo != nullptr) {
					const QSignalBlocker blocker(other.combo);
					other.combo->setCurrentIndex(0);
					m_prev_dropdown_values.insert(other.id, other.combo->currentData().toString());
				} else if (other.toggle != nullptr) {
					const QSignalBlocker blocker(other.toggle);
					other.toggle->setChecked(false);
				}
			}
			m_loading_ui = false;
		}
	}

	QSet<QString> selected_keys;
	QJsonObject   ui_state = m_plan_root.value(QStringLiteral("ui_state")).toObject();
	bool          csm_gfx  = false;
	bool          csm_cut  = false;

	const bool iter_capped       = CurrentControlValueString(QStringLiteral("cloth_solver_iterations")) != QLatin1String("stock");
	const bool all_coll_off      = CurrentControlValueString(QStringLiteral("cloth_disable_all_collisions")) == QLatin1String("true");
	const bool no_edge_wanted    = CurrentControlValueString(QStringLiteral("cloth_no_edge_collisions")) == QLatin1String("true");
	const bool no_cross_wanted   = CurrentControlValueString(QStringLiteral("cloth_no_cross_object")) == QLatin1String("true");
	const bool pdens_active      = CurrentControlValueString(QStringLiteral("particle_density")) != QLatin1String("stock");
	const bool plimit_active     = CurrentControlValueString(QStringLiteral("particle_limit")) != QLatin1String("stock");

	// Persist dependent control preferences in ui_state so disabling/re-enabling preserves user choices.
	for (const auto& b: m_controls) {
		if (b.id == QLatin1String("cloth_ignore_actor_overrides") ||
		    IsCollisionDependentControl(b.id) ||
		    b.id == QLatin1String("particle_density_cut") ||
		    b.id == QLatin1String("particle_limit_cut")) {
			if (b.toggle != nullptr) ui_state.insert(DepStateKey(b.id), b.toggle->isChecked());
			if (b.combo != nullptr) ui_state.insert(DepStateKey(b.id), b.combo->currentData().toString());
		}
	}

	for (const auto& b: m_controls) {
		if (b.id == QLatin1String("scaling_direct1440v2")) {
			const bool wanted = b.toggle != nullptr && b.toggle->isChecked();
			ui_state.insert(QStringLiteral("scaling_direct1440v2_wanted"), wanted);
			if (wanted && IsDirect1440Eligible(m_effective_output)) {
				selected_keys.insert(QStringLiteral("scaling_direct1440v2"));
			}
			continue;
		}
		if (b.id == QLatin1String("cutscene_csm_cache_keep")) {
			csm_gfx = b.toggle != nullptr && b.toggle->isChecked();
			continue;
		}
		if (b.id == QLatin1String("cutscene_shadows_lighting")) {
			csm_cut = b.toggle != nullptr && b.toggle->isChecked();
			if (csm_cut) selected_keys.insert(QStringLiteral("cutscene_shadows_lighting_extra"));
			continue;
		}
		// Skip dependent mods when their master control disables or subsumes them
		if (b.id == QLatin1String("cloth_ignore_actor_overrides") && iter_capped) continue;
		if (IsCollisionDependentControl(b.id) && all_coll_off) continue;
		if (b.id == QLatin1String("cloth_no_edge_collisions") || b.id == QLatin1String("cloth_no_cross_object")) {
			continue; // handled atomically below
		}
		if (b.id == QLatin1String("particle_density_cut") && !pdens_active) continue;
		if (b.id == QLatin1String("particle_limit_cut") && !plimit_active) continue;

		if (b.combo != nullptr) {
			const auto opt_id = b.combo->currentData().toString();
			for (const auto& ov: b.options) {
				const auto opt = ov.toObject();
				if (opt.value(QStringLiteral("id")).toString() != opt_id) continue;
				for (const auto& mk: opt.value(QStringLiteral("mod_keys")).toArray()) {
					selected_keys.insert(mk.toString());
				}
				break;
			}
		} else if (b.toggle != nullptr && b.toggle->isChecked()) {
			for (const auto& mk: b.toggle_mod_keys) selected_keys.insert(mk);
		}
	}

	// Atomic S+0x108 mask selection when master collision disable is off
	if (!all_coll_off) {
		if (no_edge_wanted && no_cross_wanted) {
			selected_keys.insert(QStringLiteral("cloth_no_edge_cpu"));
			selected_keys.insert(QStringLiteral("cloth_mask_no_edge_cross"));
		} else if (no_edge_wanted) {
			selected_keys.insert(QStringLiteral("cloth_no_edge_cpu"));
			selected_keys.insert(QStringLiteral("cloth_mask_no_edge"));
		} else if (no_cross_wanted) {
			selected_keys.insert(QStringLiteral("cloth_mask_no_cross"));
		}
	}

	ui_state.insert(QStringLiteral("cutscene_csm_cache_source_graphics"), csm_gfx);
	ui_state.insert(QStringLiteral("cutscene_csm_cache_source_cutscenes"), csm_cut);
	if (csm_gfx || csm_cut) {
		selected_keys.insert(QStringLiteral("cutscene_csm_cache_keep"));
	}

	// Build mods in exact catalog order to match WriteDefaultMods() canonically (avoids spurious rewrite on Play).
	const auto    existing_mods = m_plan_root.value(QStringLiteral("mods")).toArray();
	QList<bool> consumed(existing_mods.size(), false);
	QJsonArray    out_mods;
	const auto    catalog_mods = m_mods_catalog.value(QStringLiteral("mods")).toArray();
	for (const auto& v: catalog_mods) {
		const auto cat_mod = v.toObject();
		const auto key     = cat_mod.value(QStringLiteral("key")).toString();

		int         match_count = 0;
		QJsonObject last_matched;
		for (qsizetype i = 0; i < existing_mods.size(); ++i) {
			if (consumed[i]) continue;
			const auto entry = existing_mods[i].toObject();
			if (!EntryMatchesMod(entry, cat_mod)) continue;
			consumed[i] = true;
			++match_count;
			last_matched = entry;
		}

		if (m_managed_keys.contains(key)) {
			if (selected_keys.contains(key)) {
				out_mods.append(MakePlanEntryFromCatalog(cat_mod, true));
			}
		} else if (match_count > 0) {
			out_mods.append(last_matched);
		}
	}
	// Preserve non-catalog user cheats/entries untouched.
	for (qsizetype i = 0; i < existing_mods.size(); ++i) {
		if (!consumed[i]) {
			out_mods.append(existing_mods[i]);
		}
	}

	// Preserve existing seeded_defaults and mark all catalog defaults (including gfx_lead_a) as seeded
	// so choosing Standard (0) is never overwritten on next launch and WriteDefaultMods() stays a no-op.
	auto          seeded = m_plan_root.value(QStringLiteral("seeded_defaults")).toArray();
	QSet<QString> seeded_set;
	for (const auto& sv: seeded) seeded_set.insert(sv.toString());
	for (const auto& v: catalog_mods) {
		const auto cat_mod = v.toObject();
		if (!cat_mod.value(QStringLiteral("default")).toBool(false)) continue;
		const auto raw_key = cat_mod.value(QStringLiteral("key")).toString();
		const auto key     = raw_key.isEmpty() ? cat_mod.value(QStringLiteral("name")).toString() : raw_key;
		if (!key.isEmpty() && !seeded_set.contains(key)) {
			seeded.append(key);
			seeded_set.insert(key);
		}
	}
	if (!seeded_set.contains(QStringLiteral("gfx_lead_a"))) {
		seeded.append(QStringLiteral("gfx_lead_a"));
	}

	QJsonObject out_root = m_plan_root;
	out_root.insert(QStringLiteral("id"), m_title_id);
	out_root.insert(QStringLiteral("version"), QString::fromLatin1(kSupportedVersion));
	out_root.insert(QStringLiteral("process"), QStringLiteral("eboot.bin"));
	out_root.insert(QStringLiteral("seeded_defaults"), seeded);
	out_root.insert(QStringLiteral("ui_state"), ui_state);
	out_root.insert(QStringLiteral("mods"), out_mods);

	const QJsonDocument doc(out_root);
	if (const auto err = Cheats::SaveDocument(Cheats::PlanPath(m_title_id), doc, m_plan_data); !err.isEmpty()) {
		m_status_label->setText(tr("Failed to save experimental settings: %1").arg(err));
		return;
	}
	m_plan_root = out_root;
	m_plan_data = doc.toJson();
	m_status_label->setText(tr("Saved. Changes apply on the next Play."));
	UpdateDependentEnabledStates();
	UpdateDirect1440Status();
	UpdateProfileCombo();
	UpdateClothPresetCombo();
	UpdateDiagnostics();
	emit PlanChanged();
}

void ExperimentalGraphicsWidget::ApplyProfile(const QString& profile_id) {
	QJsonObject values;
	for (const auto& pv: m_exp_catalog.value(QStringLiteral("profiles")).toArray()) {
		const auto po = pv.toObject();
		if (po.value(QStringLiteral("id")).toString() == profile_id) {
			values = po.value(QStringLiteral("values")).toObject();
			break;
		}
	}
	if (values.isEmpty()) return;

	m_loading_ui = true;
	for (auto& b: m_controls) {
		if (!values.contains(b.id)) continue; // preserves cloth/fabric/particles/diagnostics tabs
		if (b.combo != nullptr) {
			const QSignalBlocker blocker(b.combo);
			const int            idx = b.combo->findData(values.value(b.id).toString());
			b.combo->setCurrentIndex(idx >= 0 ? idx : 0);
			m_prev_dropdown_values.insert(b.id, b.combo->currentData().toString());
		} else if (b.toggle != nullptr) {
			const QSignalBlocker blocker(b.toggle);
			b.toggle->setChecked(values.value(b.id).toBool(false));
		}
	}
	m_loading_ui = false;
	WriteUiToPlan(QString());
}

void ExperimentalGraphicsWidget::ApplyClothPreset(const QString& preset_id) {
	QJsonObject values;
	for (const auto& tv: m_exp_catalog.value(QStringLiteral("subtabs")).toArray()) {
		const auto tab = tv.toObject();
		if (tab.value(QStringLiteral("id")).toString() != QLatin1String("cloth")) continue;
		for (const auto& pv: tab.value(QStringLiteral("presets")).toArray()) {
			const auto po = pv.toObject();
			if (po.value(QStringLiteral("id")).toString() == preset_id) {
				values = po.value(QStringLiteral("values")).toObject();
				break;
			}
		}
		break;
	}
	if (values.isEmpty()) return;

	m_loading_ui = true;
	for (auto& b: m_controls) {
		if (!values.contains(b.id)) continue;
		if (b.combo != nullptr) {
			const QSignalBlocker blocker(b.combo);
			const int            idx = b.combo->findData(values.value(b.id).toString());
			b.combo->setCurrentIndex(idx >= 0 ? idx : 0);
			m_prev_dropdown_values.insert(b.id, b.combo->currentData().toString());
		} else if (b.toggle != nullptr) {
			const QSignalBlocker blocker(b.toggle);
			b.toggle->setChecked(values.value(b.id).toBool(false));
		}
	}
	m_loading_ui = false;
	WriteUiToPlan(QString());
}

void ExperimentalGraphicsWidget::ResetToStock() {
	ApplyProfile(QStringLiteral("stock"));
}

void ExperimentalGraphicsWidget::ResetSubtabToOriginal(const QString& subtab_id) {
	m_loading_ui = true;
	for (auto& b: m_controls) {
		if (b.subtab != subtab_id) continue;
		if (b.combo != nullptr) {
			const QSignalBlocker blocker(b.combo);
			const int            idx = b.combo->findData(QStringLiteral("stock"));
			b.combo->setCurrentIndex(idx >= 0 ? idx : 0);
			m_prev_dropdown_values.insert(b.id, b.combo->currentData().toString());
		} else if (b.toggle != nullptr) {
			const QSignalBlocker blocker(b.toggle);
			b.toggle->setChecked(false);
		}
	}
	m_loading_ui = false;
	WriteUiToPlan(QString());
}

void ExperimentalGraphicsWidget::ResetAllExperimentalToStock() {
	ApplyProfile(QStringLiteral("stock"));
	m_loading_ui = true;
	for (auto& b: m_controls) {
		if (b.subtab == QLatin1String("cloth") || b.subtab == QLatin1String("fabric") ||
		    b.subtab == QLatin1String("particles")) {
			if (b.combo != nullptr) {
				const QSignalBlocker blocker(b.combo);
				const int            idx = b.combo->findData(QStringLiteral("stock"));
				b.combo->setCurrentIndex(idx >= 0 ? idx : 0);
				m_prev_dropdown_values.insert(b.id, b.combo->currentData().toString());
			} else if (b.toggle != nullptr) {
				const QSignalBlocker blocker(b.toggle);
				b.toggle->setChecked(false);
			}
		} else if (b.subtab == QLatin1String("diagnostics") && b.id != QLatin1String("vram_anomaly_log")) {
			if (b.toggle != nullptr) {
				const QSignalBlocker blocker(b.toggle);
				b.toggle->setChecked(false);
			}
		}
	}
	m_loading_ui = false;
	WriteUiToPlan(QString());
}

QString ExperimentalGraphicsWidget::CurrentControlValueString(const QString& control_id) const {
	if (!m_control_index.contains(control_id)) return {};
	const auto& b = m_controls[m_control_index.value(control_id)];
	if (b.combo != nullptr) return b.combo->currentData().toString();
	if (b.toggle != nullptr) return b.toggle->isChecked() ? QStringLiteral("true") : QStringLiteral("false");
	return {};
}

bool ExperimentalGraphicsWidget::MatchesProfile(const QJsonObject& profile,
                                                const QSet<QString>& /*enabled_keys*/,
                                                const QJsonObject& /*ui_state*/) const {
	const auto values = profile.value(QStringLiteral("values")).toObject();
	for (auto it = values.begin(); it != values.end(); ++it) {
		if (!m_control_index.contains(it.key())) continue;
		const auto& b = m_controls[m_control_index.value(it.key())];
		if (b.combo != nullptr) {
			if (b.combo->currentData().toString() != it.value().toString()) return false;
		} else if (b.toggle != nullptr) {
			if (b.toggle->isChecked() != it.value().toBool(false)) return false;
		}
	}
	return true;
}

bool ExperimentalGraphicsWidget::MatchesClothPreset(const QJsonObject& preset) const {
	const auto values = preset.value(QStringLiteral("values")).toObject();
	for (auto it = values.begin(); it != values.end(); ++it) {
		if (!m_control_index.contains(it.key())) continue;
		const auto& b = m_controls[m_control_index.value(it.key())];
		if (b.combo != nullptr) {
			if (b.combo->currentData().toString() != it.value().toString()) return false;
		} else if (b.toggle != nullptr) {
			if (b.toggle->isChecked() != it.value().toBool(false)) return false;
		}
	}
	return true;
}

void ExperimentalGraphicsWidget::UpdateProfileCombo() {
	if (m_profile_combo == nullptr) return;
	const QSignalBlocker blocker(m_profile_combo);
	QSet<QString>        dummy;
	QJsonObject          dummy_state;
	QString              matched = QStringLiteral("custom");
	for (const auto& pv: m_exp_catalog.value(QStringLiteral("profiles")).toArray()) {
		const auto po = pv.toObject();
		if (MatchesProfile(po, dummy, dummy_state)) {
			matched = po.value(QStringLiteral("id")).toString();
			break;
		}
	}
	const int idx = m_profile_combo->findData(matched);
	if (idx >= 0) m_profile_combo->setCurrentIndex(idx);
}

void ExperimentalGraphicsWidget::UpdateClothPresetCombo() {
	if (m_cloth_preset_combo == nullptr) return;
	const QSignalBlocker blocker(m_cloth_preset_combo);
	QString              matched = QStringLiteral("custom");
	for (const auto& tv: m_exp_catalog.value(QStringLiteral("subtabs")).toArray()) {
		const auto tab = tv.toObject();
		if (tab.value(QStringLiteral("id")).toString() != QLatin1String("cloth")) continue;
		for (const auto& pv: tab.value(QStringLiteral("presets")).toArray()) {
			const auto po = pv.toObject();
			if (MatchesClothPreset(po)) {
				matched = po.value(QStringLiteral("id")).toString();
				break;
			}
		}
		break;
	}
	const int idx = m_cloth_preset_combo->findData(matched);
	if (idx >= 0) m_cloth_preset_combo->setCurrentIndex(idx);
}

void ExperimentalGraphicsWidget::UpdateDirect1440Status() {
	if (!m_control_index.contains(QStringLiteral("scaling_direct1440v2"))) return;
	auto& b = m_controls[m_control_index.value(QStringLiteral("scaling_direct1440v2"))];
	if (b.status_note == nullptr) return;

	const bool wanted   = b.toggle != nullptr && b.toggle->isChecked();
	const bool eligible = IsDirect1440Eligible(m_effective_output);
	const auto res_str  = m_effective_output.isValid()
	                          ? QStringLiteral("%1\u00D7%2").arg(m_effective_output.width()).arg(m_effective_output.height())
	                          : tr("unknown");
	if (wanted && eligible) {
		b.status_note->setText(tr("Active at %1.").arg(res_str));
	} else if (wanted && !eligible) {
		b.status_note->setText(tr("Paused at %1. Returns automatically at 1440p or below.").arg(res_str));
	} else if (eligible) {
		b.status_note->setText(tr("Available at %1. Currently off.").arg(res_str));
	} else {
		b.status_note->setText(tr("Unavailable at %1. Select an output size of 1440p or below.").arg(res_str));
	}
}

void ExperimentalGraphicsWidget::UpdateDiagnostics() {
	if (m_effect_summary == nullptr || m_warnings_host == nullptr) return;

	// Clear old warning banners
	if (auto* wl = m_warnings_host->layout(); wl != nullptr) {
		while (auto* item = wl->takeAt(0)) {
			delete item->widget();
			delete item;
		}
		auto add_warn = [wl](const QString& sev, const QString& msg) { wl->addWidget(MakeBanner(sev, msg)); };

		const auto q_mode = CurrentControlValueString(QStringLiteral("gfx_lead_queue"));
		if (!q_mode.isEmpty()) {
			add_warn(QStringLiteral("info"),
			         tr("Frame preparation uses the setting on Graphics and Profiles."));
		}
		if (CurrentControlValueString(QStringLiteral("cloth_simulation")) == QLatin1String("zero")) {
			add_warn(QStringLiteral("warning"),
			         tr("Global zero cloth weight is active: hair and cloth movement is stopped."));
		}
		if (CurrentControlValueString(QStringLiteral("cloth_disable_all_collisions")) == QLatin1String("true")) {
			add_warn(QStringLiteral("warning"),
			         tr("Contact settings are paused while collisions are off. Your choices are saved."));
		}
		const bool lod04      = CurrentControlValueString(QStringLiteral("global_lod_04")) == QLatin1String("true");
		const auto actors_lod = CurrentControlValueString(QStringLiteral("actors_lod"));
		if (lod04 && actors_lod != QLatin1String("stock")) {
			add_warn(QStringLiteral("warning"),
			         tr("Shortening both detail distances may cause a sudden change in character detail."));
		}
		const bool ladder_on = CurrentControlValueString(QStringLiteral("scalability_ladder")) != QLatin1String("auto") ||
		                       CurrentControlValueString(QStringLiteral("aggressive_ladder")) != QLatin1String("none");
		const bool any_lod = CurrentControlValueString(QStringLiteral("world_lod")) != QLatin1String("stock") ||
		                     actors_lod != QLatin1String("stock") ||
		                     CurrentControlValueString(QStringLiteral("lights_lod")) != QLatin1String("stock");
		if (ladder_on && any_lod) {
			add_warn(QStringLiteral("warning"),
			         tr("Reduced scene detail also shortens the individual detail distances you selected."));
		}
		const bool csm_gfx = CurrentControlValueString(QStringLiteral("cutscene_csm_cache_keep")) == QLatin1String("true");
		const bool csm_cut = CurrentControlValueString(QStringLiteral("cutscene_shadows_lighting")) == QLatin1String("true");
		if (csm_gfx && csm_cut) {
			add_warn(QStringLiteral("info"),
			         tr("Both pages request the same distant shadows. Turning either setting on enables reuse."));
		}
		const bool skip2 = CurrentControlValueString(QStringLiteral("skip_2_cutscene_surface_emitters")) == QLatin1String("true");
		const bool erlou = CurrentControlValueString(QStringLiteral("noparticles_diag_mode")) == QLatin1String("erlou_8");
		if (skip2 && erlou) {
			add_warn(QStringLiteral("info"),
			         tr("Both particle reductions apply. Fewer surface effects may appear."));
		}
		const bool d1440_wanted = CurrentControlValueString(QStringLiteral("scaling_direct1440v2")) == QLatin1String("true");
		if (d1440_wanted && IsDirect1440Eligible(m_effective_output)) {
			add_warn(QStringLiteral("info"),
			         tr("The game uses 1440p output on this display."));
		}
		if (CurrentControlValueString(QStringLiteral("cutscene_display_mode")) == QLatin1String("keep_mode2")) {
			add_warn(QStringLiteral("warning"),
			         tr("Cutscenes will keep the Performance preset. The game may still change its frame rate."));
		}
		const auto cloth_iters = CurrentControlValueString(QStringLiteral("cloth_solver_iterations"));
		if (!cloth_iters.isEmpty() && cloth_iters != QLatin1String("stock")) {
			add_warn(QStringLiteral("info"),
			         tr("The accuracy limit applies to all characters and overrides individual settings."));
		}
		add_warn(QStringLiteral("info"),
		         tr("Render resolution also updates the 1080p option on the Mods page."));
	}

	QStringList lines;
	if (m_compatible) {
		for (const auto& b: m_controls) {
			if (IsControlEffectivelyDisabled(b.id)) continue;
			if (b.combo) lines << b.label + QStringLiteral(" - ") + b.combo->currentText();
			else if (b.toggle && b.toggle->isChecked()) lines << b.label;
		}
	}
	m_effect_summary->setPlainText(lines.join(QLatin1Char('\n')));
}

QStringList ExperimentalGraphicsWidget::SubtabIds() const {
	QStringList out;
	for (const auto& tv: m_exp_catalog.value(QStringLiteral("subtabs")).toArray()) {
		out << tv.toObject().value(QStringLiteral("id")).toString();
	}
	return out;
}

bool ExperimentalGraphicsWidget::ControlEnabledForTest(const QString& control_id) const {
	if (!m_control_index.contains(control_id)) return false;
	const auto& b = m_controls[m_control_index.value(control_id)];
	if (b.combo != nullptr) return b.combo->isEnabled();
	if (b.toggle != nullptr) return b.toggle->isEnabled();
	return false;
}

bool ExperimentalGraphicsWidget::SelectControlOptionForTest(const QString& control_id, const QString& option_id) {
	if (!m_compatible || !m_control_index.contains(control_id)) return false;
	auto& b = m_controls[m_control_index.value(control_id)];
	if (b.combo == nullptr || !b.combo->isEnabled()) return false;
	const int idx = b.combo->findData(option_id);
	if (idx < 0) return false;
	b.combo->setCurrentIndex(idx);
	m_prev_dropdown_values.insert(control_id, option_id);
	WriteUiToPlan(control_id);
	return true;
}

bool ExperimentalGraphicsWidget::SetToggleForTest(const QString& control_id, bool checked) {
	if (!m_compatible || !m_control_index.contains(control_id)) return false;
	auto& b = m_controls[m_control_index.value(control_id)];
	if (b.toggle == nullptr || !b.toggle->isEnabled()) return false;
	b.toggle->setChecked(checked);
	WriteUiToPlan(control_id);
	return true;
}

void ExperimentalGraphicsWidget::ApplyClothPresetForTest(const QString& preset_id) {
	if (!m_compatible) return;
	ApplyClothPreset(preset_id);
}
