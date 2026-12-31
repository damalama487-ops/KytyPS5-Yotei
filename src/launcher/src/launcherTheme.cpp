#include "launcherTheme.h"

#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QComboBox>
#include <QCoreApplication>
#include <QDirIterator>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFile>
#include <QFontDatabase>
#include <QFrame>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QListView>
#include <QObject>
#include <QPalette>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSlider>
#include <QSpinBox>
#include <QStyleFactory>
#include <QTimer>
#include <QVariant>
#include <QWheelEvent>
#include <QWidget>

namespace {

class PaletteChangeFilter final: public QObject {
public:
	explicit PaletteChangeFilter(QApplication& application)
	    : QObject(&application), m_application(application) {}

protected:
	bool eventFilter(QObject* watched, QEvent* event) override {
		if (event->type() == QEvent::ApplicationPaletteChange && !m_refresh_pending) {
			m_refresh_pending = true;
			QTimer::singleShot(0, &m_application, [this] {
				m_application.setStyleSheet(m_application.styleSheet());
				m_refresh_pending = false;
			});
		}

		return QObject::eventFilter(watched, event);
	}

private:
	QApplication& m_application;
	bool          m_refresh_pending = false;
};

void ApplyTransparentComboPopup(QWidget* popup, bool update_window_flags) {
	if (popup == nullptr) {
		return;
	}
	if (popup->objectName() != QLatin1String("kyty_combo_popup")) {
		popup->setObjectName(QStringLiteral("kyty_combo_popup"));
	}
	if (update_window_flags) {
		constexpr Qt::WindowFlags required_flags = Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint;
		if ((popup->windowFlags() & required_flags) != required_flags) {
			popup->setWindowFlags(popup->windowFlags() | required_flags);
		}
	}
	if (!popup->testAttribute(Qt::WA_TranslucentBackground)) {
		popup->setAttribute(Qt::WA_TranslucentBackground, true);
	}
	if (auto* frame = qobject_cast<QFrame*>(popup); frame != nullptr) {
		frame->setFrameShape(QFrame::NoFrame);
	}
	// Never call popup->setStyleSheet("background: transparent; border: none;") without a selector:
	// in Qt an unscoped stylesheet cascades into QListView and wipes out its background and border.
	if (!popup->styleSheet().isEmpty()) {
		popup->setStyleSheet(QString());
	}
}

class ComboPopupStyleFilter final: public QObject {
public:
	explicit ComboPopupStyleFilter(QObject* parent = nullptr): QObject(parent) {}

protected:
	bool eventFilter(QObject* watched, QEvent* event) override {
		if (event->type() == QEvent::Polish || event->type() == QEvent::Show) {
			if (auto* popup = qobject_cast<QWidget*>(watched); popup != nullptr) {
				ApplyTransparentComboPopup(popup, false);
			}
		}
		return QObject::eventFilter(watched, event);
	}
};

class NoWheelGuardFilter final: public QObject {
public:
	explicit NoWheelGuardFilter(QObject* parent = nullptr): QObject(parent) {}

protected:
	bool eventFilter(QObject* watched, QEvent* event) override {
		if (event->type() != QEvent::Wheel) {
			return QObject::eventFilter(watched, event);
		}
		if (m_forwarding) {
			return false;
		}
		if (auto* widget = qobject_cast<QWidget*>(watched); widget != nullptr) {
			for (auto* parent = widget->parentWidget(); parent != nullptr; parent = parent->parentWidget()) {
				if (auto* scroll = qobject_cast<QScrollArea*>(parent);
				    scroll != nullptr && scroll->viewport() != nullptr) {
					m_forwarding = true;
					QCoreApplication::sendEvent(scroll->viewport(), event);
					m_forwarding = false;
					break;
				}
			}
		}
		return true;
	}

private:
	bool m_forwarding = false;
};

ComboPopupStyleFilter* SharedComboPopupFilter() {
	static ComboPopupStyleFilter* filter = new ComboPopupStyleFilter(qApp);
	return filter;
}

NoWheelGuardFilter* SharedNoWheelGuardFilter() {
	static NoWheelGuardFilter* filter = new NoWheelGuardFilter(qApp);
	return filter;
}

struct Tokens {
	QHash<QString, QColor>      colors;   // palette names and semantic names ("text/secondary" and "text-secondary")
	QHash<QString, QJsonObject> types;    // text styles
	QHash<QString, QStringList> fallback; // font family -> fallback families
};

const Tokens& GetTokens() {
	static const Tokens tokens = [] {
		Tokens t;
		QFile  file(QStringLiteral(":/styles/tokens.json"));
		if (!file.open(QIODevice::ReadOnly)) {
			return t;
		}
		const auto root    = QJsonDocument::fromJson(file.readAll()).object();
		const auto palette = root.value(QStringLiteral("palette")).toObject();
		for (auto it = palette.begin(); it != palette.end(); ++it) {
			t.colors.insert(it.key(), QColor(it.value().toString()));
		}
		const auto color = root.value(QStringLiteral("color")).toObject();
		for (auto it = color.begin(); it != color.end(); ++it) {
			const auto value = t.colors.value(it.value().toString());
			t.colors.insert(it.key(), value);
			t.colors.insert(QString(it.key()).replace(QLatin1Char('/'), QLatin1Char('-')), value);
		}
		const auto type = root.value(QStringLiteral("type")).toObject();
		for (auto it = type.begin(); it != type.end(); ++it) {
			t.types.insert(it.key(), it.value().toObject());
		}
		const auto fallback = root.value(QStringLiteral("fallback")).toObject();
		for (auto it = fallback.begin(); it != fallback.end(); ++it) {
			for (const auto& family: it.value().toArray()) {
				t.fallback[it.key()] << family.toString();
			}
		}
		return t;
	}();
	return tokens;
}

// "Family/weight" -> the family name a bundled static font got: Windows may list each weight of a family as its own
// family ("Cormorant Garamond SemiBold").
QHash<QString, QString>& LoadedFamilies() {
	static QHash<QString, QString> families;
	return families;
}

QString FamilyKey(const QString& family, int weight) {
	return family + QLatin1Char('/') + QString::number(weight);
}

// Bundled fonts (:/fonts/*.ttf, *.otf), when present; otherwise the fallbacks of tokens.json are used.
void LoadFonts() {
	const auto& tokens = GetTokens();
	QDirIterator it(QStringLiteral(":/fonts"), {QStringLiteral("*.ttf"), QStringLiteral("*.otf")}, QDir::Files);
	while (it.hasNext()) {
		const int id = QFontDatabase::addApplicationFont(it.next());
		for (const auto& loaded: QFontDatabase::applicationFontFamilies(id)) {
			for (auto design = tokens.fallback.begin(); design != tokens.fallback.end(); ++design) {
				if (!loaded.startsWith(design.key())) {
					continue;
				}
				for (const auto& style: QFontDatabase::styles(loaded)) {
					LoadedFamilies().insert(FamilyKey(design.key(), QFontDatabase::weight(loaded, style)), loaded);
				}
			}
		}
	}
	for (auto it = tokens.fallback.begin(); it != tokens.fallback.end(); ++it) {
		QFont::insertSubstitutions(it.key(), it.value());
	}
}

// @name in launcher.qss -> the token colour (#rrggbb).
QString ResolveStyleSheet(QString style_sheet) {
	static const QRegularExpression token(QStringLiteral("@([a-z][a-z0-9-]*)"));
	const auto&                     tokens = GetTokens();
	QString                         out;
	qsizetype                       last = 0;
	for (auto it = token.globalMatch(style_sheet); it.hasNext();) {
		const auto match = it.next();
		out += style_sheet.mid(last, match.capturedStart() - last);
		const auto name = match.captured(1);
		if (tokens.colors.contains(name)) {
			out += tokens.colors.value(name).name();
		} else {
			qWarning("launcher.qss: unknown token @%s", qPrintable(name));
			out += match.captured(0);
		}
		last = match.capturedEnd();
	}
	out += style_sheet.mid(last);
	return out;
}

QPalette CreatePalette() {
	using LauncherTheme::Color;
	QPalette p;
	p.setColor(QPalette::Window, Color(QStringLiteral("bg/page")));
	p.setColor(QPalette::WindowText, Color(QStringLiteral("text/primary")));
	p.setColor(QPalette::Base, Color(QStringLiteral("bg/field")));
	p.setColor(QPalette::AlternateBase, Color(QStringLiteral("bg/page")));
	p.setColor(QPalette::Text, Color(QStringLiteral("text/primary")));
	p.setColor(QPalette::PlaceholderText, Color(QStringLiteral("text/secondary")));
	p.setColor(QPalette::Button, Color(QStringLiteral("bg/card")));
	p.setColor(QPalette::ButtonText, Color(QStringLiteral("text/primary")));
	p.setColor(QPalette::BrightText, Color(QStringLiteral("text/on-dark-strong")));
	p.setColor(QPalette::Light, Color(QStringLiteral("paper-light")));
	p.setColor(QPalette::Midlight, Color(QStringLiteral("paper")));
	p.setColor(QPalette::Mid, Color(QStringLiteral("border/default")));
	p.setColor(QPalette::Dark, Color(QStringLiteral("stone")));
	p.setColor(QPalette::Shadow, Color(QStringLiteral("ink")));
	// No gold here: gold marks one thing per screen (the Play button or the active page).
	p.setColor(QPalette::Highlight, Color(QStringLiteral("mist")));
	p.setColor(QPalette::HighlightedText, Color(QStringLiteral("text/primary")));
	p.setColor(QPalette::Link, Color(QStringLiteral("text/primary")));
	p.setColor(QPalette::LinkVisited, Color(QStringLiteral("text/secondary")));
	p.setColor(QPalette::ToolTipBase, Color(QStringLiteral("ink")));
	p.setColor(QPalette::ToolTipText, Color(QStringLiteral("paper")));
	for (const auto role: {QPalette::WindowText, QPalette::Text, QPalette::ButtonText}) {
		p.setColor(QPalette::Disabled, role, Color(QStringLiteral("text/secondary")));
	}
	return p;
}

} // namespace

namespace LauncherTheme {

QColor Color(const QString& token) {
	return GetTokens().colors.value(token, QColor(Qt::magenta));
}

QFont TextStyle(const QString& name) {
	const auto  style  = GetTokens().types.value(name);
	const auto  family = style.value(QStringLiteral("family")).toString();
	const auto  size   = style.value(QStringLiteral("size")).toInt(14);
	const int   weight = style.value(QStringLiteral("weight")).toInt(400);
	QStringList families;
	if (const auto loaded = LoadedFamilies().value(FamilyKey(family, weight)); !loaded.isEmpty() && loaded != family) {
		families << loaded;
	}
	families << family << GetTokens().fallback.value(family);
	QFont font(families.first());
	font.setFamilies(families);
	font.setPixelSize(size);
	font.setWeight(static_cast<QFont::Weight>(weight));
	if (const auto tracking = style.value(QStringLiteral("tracking")).toDouble(); tracking != 0.0) {
		font.setLetterSpacing(QFont::AbsoluteSpacing, size * tracking / 100.0);
	}
	if (style.value(QStringLiteral("caps")).toBool()) {
		font.setCapitalization(QFont::AllUppercase);
	}
	return font;
}

void StyleComboBox(QComboBox* combo) {
	if (combo == nullptr) {
		return;
	}
	const auto body_font   = TextStyle(QStringLiteral("Body/Default"));
	auto*      popup_guard = SharedComboPopupFilter();
	auto*      list_view   = qobject_cast<QListView*>(combo->view());
	if (list_view == nullptr) {
		list_view = new QListView(combo);
		combo->setView(list_view);
	}
	if (list_view->objectName() != QLatin1String("kyty_combo_list")) {
		list_view->setObjectName(QStringLiteral("kyty_combo_list"));
	}
	list_view->setFont(body_font);
	list_view->setFrameShape(QFrame::NoFrame);
	list_view->setSpacing(2);
	list_view->setUniformItemSizes(true);
	list_view->setMouseTracking(true);
	list_view->setAutoFillBackground(false);
	if (auto* vp = list_view->viewport(); vp != nullptr) {
		vp->setAutoFillBackground(false);
		const auto vp_css = QStringLiteral("background: transparent;");
		if (vp->styleSheet() != vp_css) {
			vp->setStyleSheet(vp_css);
		}
	}
	if (auto* popup = combo->view() != nullptr ? combo->view()->window() : nullptr;
	    popup != nullptr && popup != combo->window()) {
		ApplyTransparentComboPopup(popup, !popup->isVisible());
		if (!popup->property("kytyComboPopupGuard").toBool()) {
			popup->setProperty("kytyComboPopupGuard", true);
			popup->installEventFilter(popup_guard);
		}
	}
}

void ApplyTextStyles(QWidget* root) {
	if (root == nullptr) {
		return;
	}
	auto* wheel_guard = SharedNoWheelGuardFilter();
	for (auto* widget: root->findChildren<QWidget*>()) {
		if (auto* spin = qobject_cast<QAbstractSpinBox*>(widget); spin != nullptr) {
			spin->setButtonSymbols(QAbstractSpinBox::NoButtons);
		}
		if (qobject_cast<QSlider*>(widget) != nullptr || qobject_cast<QComboBox*>(widget) != nullptr ||
		    qobject_cast<QSpinBox*>(widget) != nullptr || qobject_cast<QDoubleSpinBox*>(widget) != nullptr) {
			if (!widget->property("kytyNoWheelGuard").toBool()) {
				widget->setProperty("kytyNoWheelGuard", true);
				widget->installEventFilter(wheel_guard);
			}
		}
		if (auto* combo = qobject_cast<QComboBox*>(widget); combo != nullptr) {
			StyleComboBox(combo);
		}
		const auto name = widget->property("textStyle");
		if (name.isValid()) {
			// A style-sheet-polished widget without a font rule takes its parent's font, so the family, size and
			// weight go into a font rule too; tracking and capitals stay from setFont (the rule resolves over it).
			const auto font = TextStyle(name.toString());
			widget->setFont(font);
			widget->setStyleSheet(QStringLiteral("font-family: \"%1\"; font-size: %2px; font-weight: %3;")
			                          .arg(font.families().value(0, font.family()))
			                          .arg(font.pixelSize())
			                          .arg(static_cast<int>(font.weight())));
		}
	}
}

void Initialize(QApplication& application) {
	LoadFonts();
	// Fusion follows the palette and the style sheet on every platform.
	application.setStyle(QStyleFactory::create(QStringLiteral("Fusion")));
	application.setPalette(CreatePalette());
	application.setFont(TextStyle(QStringLiteral("Body/Default")));

	QFile style_sheet_file(QStringLiteral(":/styles/launcher.qss"));
	if (style_sheet_file.open(QIODevice::ReadOnly | QIODevice::Text)) {
		application.setStyleSheet(ResolveStyleSheet(QString::fromUtf8(style_sheet_file.readAll())));
		application.installEventFilter(new PaletteChangeFilter(application));
	}
}
} // namespace LauncherTheme
