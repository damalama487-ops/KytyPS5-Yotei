#include "inputMappingDialog.h"

#include "common/hostGamepadBindings.h"
#include "launcherTheme.h"
#include <SDL3/SDL.h>

#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QComboBox>
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHash>
#include <QHeaderView>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLabel>
#include <QMouseEvent>
#include <QPushButton>
#include <QSpinBox>
#include <QTimer>
#include <QStringList>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <algorithm>

namespace {

namespace Pad = Common::HostGamepad;
constexpr int  BINDING_COLUMN            = 1;
constexpr int  GAMEPAD_COLUMN            = 2;
constexpr char PAD_PREFIX[]             = "Pad:";
constexpr char PAD_AXIS_MODE[]          = "PadAxes=Mapped";
constexpr auto DEFAULT_MOUSE_SENSITIVITY = 1.0;
constexpr char MOUSE_SENSITIVITY[]       = "MouseSensitivity=";
constexpr char SWIPE_MODIFIER[]          = "TouchPadSwipeModifier";
constexpr char TOUCH_MODIFIER_SOURCE[]  = "TouchPadModifierSource=";

struct PadControl {
	const char* id;
	const char* label;
	const char* default_binding;
};

constexpr PadControl PAD_CONTROLS[] = {
    {"Up", "D-pad Up", "Up"},
    {"Down", "D-pad Down", "Down"},
    {"Left", "D-pad Left", "Left"},
    {"Right", "D-pad Right", "Right"},
    {"LeftStickUp", "Left stick Up", "W"},
    {"LeftStickDown", "Left stick Down", "S"},
    {"LeftStickLeft", "Left stick Left", "A"},
    {"LeftStickRight", "Left stick Right", "D"},
    {"RightStickUp", "Right stick Up", "T"},
    {"RightStickDown", "Right stick Down", "G"},
    {"RightStickLeft", "Right stick Left", "F"},
    {"RightStickRight", "Right stick Right", "H"},
    {"Triangle", "Triangle", "I"},
    {"Circle", "Circle", "L"},
    {"Cross", "Cross", "J"},
    {"Square", "Square", "K"},
    {"L1", "L1", "Q"},
    {"R1", "R1", "E"},
    {"L2", "L2", "Z"},
    {"R2", "R2", "C"},
    {"L3", "L3", "Left Shift"},
    {"R3", "R3", "Left Ctrl"},
    {"Options", "Options", "Return"},
    {"TouchPad", "Touch pad left (SELECT)", "Backspace"},
    {"TouchPadRight", "Touch pad right (START)", "Tab"},
    {"SpeakerVolume", "Speaker volume (cycle)", "1"},
    {"VibrationIntensity", "Vibration intensity (cycle)", "2"},
    {"TriggerEffectIntensity", "Trigger effect intensity (cycle)", "3"},
    {"GyroToggle", "Emulated gyro (toggle)", ""},
    {"GyroHoldModifier", "Emulated gyro (hold)", ""},
    {"TouchPadMode", "Touchpad mode (toggle)", "F6"},
    {SWIPE_MODIFIER, "Touchpad modifier (hold)", ""},
};

QString KeypadName(int key) {
	if (key >= Qt::Key_0 && key <= Qt::Key_9) {
		return QStringLiteral("Keypad %1").arg(key - Qt::Key_0);
	}

	switch (key) {
		case Qt::Key_Return:
		case Qt::Key_Enter: return QStringLiteral("Keypad Enter");
		case Qt::Key_Slash: return QStringLiteral("Keypad /");
		case Qt::Key_Asterisk: return QStringLiteral("Keypad *");
		case Qt::Key_Minus: return QStringLiteral("Keypad -");
		case Qt::Key_Plus: return QStringLiteral("Keypad +");
		case Qt::Key_Period: return QStringLiteral("Keypad .");
		case Qt::Key_Equal: return QStringLiteral("Keypad =");
		case Qt::Key_Comma: return QStringLiteral("Keypad ,");
		default: return {};
	}
}

QString KeyName(const QKeyEvent& event) {
	const int key = event.key();
	if (event.modifiers().testFlag(Qt::KeypadModifier)) {
		return KeypadName(key);
	}
	if (key >= Qt::Key_A && key <= Qt::Key_Z) {
		return QChar(key);
	}
	if (key >= Qt::Key_0 && key <= Qt::Key_9) {
		return QChar(key);
	}
	if (key >= Qt::Key_F1 && key <= Qt::Key_F24) {
		return QStringLiteral("F%1").arg(key - Qt::Key_F1 + 1);
	}

	switch (key) {
		case Qt::Key_Space: return QStringLiteral("Space");
		case Qt::Key_Return:
		case Qt::Key_Enter: return QStringLiteral("Return");
		case Qt::Key_Backspace: return QStringLiteral("Backspace");
		case Qt::Key_Tab: return QStringLiteral("Tab");
		case Qt::Key_Shift: return QStringLiteral("Left Shift");
		case Qt::Key_Control: return QStringLiteral("Left Ctrl");
		case Qt::Key_Alt: return QStringLiteral("Left Alt");
		case Qt::Key_Meta: return QStringLiteral("Left GUI");
		case Qt::Key_Insert: return QStringLiteral("Insert");
		case Qt::Key_Delete: return QStringLiteral("Delete");
		case Qt::Key_Home: return QStringLiteral("Home");
		case Qt::Key_End: return QStringLiteral("End");
		case Qt::Key_PageUp: return QStringLiteral("PageUp");
		case Qt::Key_PageDown: return QStringLiteral("PageDown");
		case Qt::Key_Left: return QStringLiteral("Left");
		case Qt::Key_Right: return QStringLiteral("Right");
		case Qt::Key_Up: return QStringLiteral("Up");
		case Qt::Key_Down: return QStringLiteral("Down");
		case Qt::Key_CapsLock: return QStringLiteral("CapsLock");
		case Qt::Key_NumLock: return QStringLiteral("Numlock");
		case Qt::Key_ScrollLock: return QStringLiteral("ScrollLock");
		case Qt::Key_Pause: return QStringLiteral("Pause");
		case Qt::Key_Print: return QStringLiteral("PrintScreen");
		default: break;
	}

	if (event.modifiers() != Qt::NoModifier) {
		return {};
	}
	const auto name = QKeySequence(key).toString(QKeySequence::PortableText);
	return name.size() == 1 ? name : QString();
}

class InputCaptureDialog final: public QDialog {
public:
	explicit InputCaptureDialog(QWidget* parent, bool keyboard_only): QDialog(parent), m_keyboard_only(keyboard_only) {
		setWindowTitle(tr("Set Binding"));
		setModal(true);
		setMinimumWidth(360);
		setStyleSheet(QStringLiteral("QDialog { background: #F4F1EB; color: #171513; } QLabel { color: #171513; }"));

		auto* layout = new QVBoxLayout(this);
		m_label      = new QLabel(
		    m_keyboard_only ? tr("Press the key to hold while moving the touchpad contact.\nEsc cancels.")
	                    : tr("Press a key or mouse button. Esc cancels."),
	    this);
		m_label->setAlignment(Qt::AlignCenter);
		layout->addWidget(m_label);
	}

	[[nodiscard]] const QString& Binding() const { return m_binding; }

protected:
	void keyPressEvent(QKeyEvent* event) override {
		if (event->isAutoRepeat()) {
			return;
		}
		if (event->key() == Qt::Key_Escape) {
			reject();
			return;
		}
		if (event->key() == Qt::Key_F1 || event->key() == Qt::Key_F2 ||
		    event->key() == Qt::Key_F7 || event->key() == Qt::Key_F8 || event->key() == Qt::Key_F11) {
			m_label->setText(tr("That key is reserved by the emulator."));
			return;
		}

		m_binding = KeyName(*event);
		if (!m_binding.isEmpty()) {
			accept();
		} else {
			m_label->setText(tr("That key is not supported."));
		}
	}

	void mousePressEvent(QMouseEvent* event) override {
		if (m_keyboard_only) {
			m_label->setText(tr("Choose a keyboard key for the modifier."));
			return;
		}
		switch (event->button()) {
			case Qt::LeftButton: m_binding = QStringLiteral("Mouse:Left"); break;
			case Qt::RightButton: m_binding = QStringLiteral("Mouse:Right"); break;
			case Qt::MiddleButton: m_binding = QStringLiteral("Mouse:Middle"); break;
			case Qt::BackButton: m_binding = QStringLiteral("Mouse:X1"); break;
			case Qt::ForwardButton: m_binding = QStringLiteral("Mouse:X2"); break;
			default: return;
		}
		accept();
	}

private:
	QLabel* m_label = nullptr;
	QString m_binding;
	bool m_keyboard_only = false;
};

QString NormalizePadBinding(const QString& binding) {
	const auto names = binding.split(QLatin1Char('+'));
	QStringList ordered;
	for (const auto& source: Pad::Sources) {
		if (names.contains(QLatin1String(source.name))) ordered.append(QLatin1String(source.name));
	}
	return ordered.size() == names.size() ? ordered.join(QLatin1Char('+')) : binding;
}

QString PadLabel(const QString& id) {
	QStringList labels;
	for (const auto& name: id.split(QLatin1Char('+'))) {
		const auto found = std::find_if(Pad::Sources.begin(), Pad::Sources.end(),
		                                [&name](const auto& source) { return name == QLatin1String(source.name); });
		labels.append(found == Pad::Sources.end() ? name : QObject::tr(found->label));
	}
	return labels.join(QStringLiteral(" + "));
}

class GamepadCaptureDialog final: public QDialog {
public:
	explicit GamepadCaptureDialog(QWidget* parent, const QString& binding): QDialog(parent) {
		setWindowTitle(tr("Set Gamepad Binding"));
		setStyleSheet(QStringLiteral("QDialog { background: #F4F1EB; color: #171513; } QLabel { color: #171513; } QCheckBox { color: #171513; } QPushButton { background: #ECE8E0; color: #171513; border: 1px solid #171513; border-radius: 6px; padding: 4px 12px; }"));
		auto* layout = new QVBoxLayout(this);
		m_status = new QLabel(this);
		layout->addWidget(m_status);
		m_sources = new QComboBox(this);
		m_sources->setProperty("select", true);
		for (const auto& source: Pad::Sources) m_sources->addItem(tr(source.label), QString::fromLatin1(source.name));
		m_sources->setCurrentIndex(std::max(0, m_sources->findData(binding)));
		layout->addWidget(m_sources);
		LauncherTheme::ApplyTextStyles(this);
		m_use_combination = new QCheckBox(tr("Button combination"), this);
		layout->addWidget(m_use_combination);
		m_combination_label = new QLabel(this);
		layout->addWidget(m_combination_label);
		m_buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
		connect(m_buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
		connect(m_buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
		layout->addWidget(m_buttons);
		if (binding.contains(QLatin1Char('+'))) {
			m_combination = binding;
			m_use_combination->setChecked(true);
		}
		connect(m_use_combination, &QCheckBox::toggled, this, [this] { UpdateCombination(); });
		UpdateCombination();
		m_sdl = SDL_InitSubSystem(SDL_INIT_GAMEPAD);
		m_status->setText(tr("Choose an input from the list."));
		if (m_sdl) {
			connect(&m_timer, &QTimer::timeout, this, [this] { PollGamepads(); });
			m_timer.start(25);
		}
	}

	~GamepadCaptureDialog() override {
		m_timer.stop();
		for (const auto& pad: m_pads) SDL_CloseGamepad(pad.handle);
		if (m_sdl) SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
	}
	QString Binding() const {
		return m_use_combination->isChecked() ? m_combination : m_sources->currentData().toString();
	}

private:
	struct Device {
		SDL_Gamepad* handle = nullptr;
		std::array<bool, Pad::Sources.size()> down {};
	};

	void UpdateCombination() {
		const bool enabled = m_use_combination->isChecked();
		m_sources->setVisible(!enabled);
		m_combination_label->setVisible(enabled);
		m_combination_label->setText(m_combination.isEmpty() ? tr("Hold two or more inputs together, then click OK.")
		                                                    : PadLabel(m_combination));
		m_buttons->button(QDialogButtonBox::Ok)->setEnabled(!enabled || !m_combination.isEmpty());
	}

	void PollGamepads() {
		SDL_PumpEvents();
		SDL_UpdateGamepads();
		int count = 0;
		auto* ids = SDL_GetGamepads(&count);
		QStringList names;
		for (int index = 0; ids != nullptr && index < count; ++index) {
			const auto id = ids[index];
			auto& device = m_pads[id];
			const bool opened = device.handle != nullptr;
			if (!opened) device.handle = SDL_OpenGamepad(id);
			if (device.handle == nullptr) continue;
			names.append(QString::fromUtf8(SDL_GetGamepadName(device.handle)));
			QStringList held;
			int first_pressed = -1;
			for (std::size_t i = 0; i < Pad::Sources.size(); ++i) {
				const auto& src = Pad::Sources[i];
				const auto axis = src.direction == 0 ? 1 : src.direction;
				const bool down = src.button != SDL_GAMEPAD_BUTTON_INVALID ?
				                  SDL_GetGamepadButton(device.handle, src.button) :
				                  SDL_GetGamepadAxis(device.handle, src.axis) * axis > 23000;
				if (down) held.append(QLatin1String(src.name));
				if (down && !device.down[i] && opened && first_pressed < 0) first_pressed = static_cast<int>(i);
				device.down[i] = down;
			}
			if (first_pressed < 0) continue;
			if (!m_use_combination->isChecked()) {
				m_sources->setCurrentIndex(first_pressed);
				SDL_free(ids);
				accept();
				return;
			}
			if (held.size() >= 2) {
				m_combination = held.join(QLatin1Char('+'));
				UpdateCombination();
			}
		}
		SDL_free(ids);
		for (auto iter = m_pads.begin(); iter != m_pads.end();) {
			if (iter->handle == nullptr || !SDL_GamepadConnected(iter->handle)) {
				if (iter->handle != nullptr) SDL_CloseGamepad(iter->handle);
				iter = m_pads.erase(iter);
			} else {
				++iter;
			}
		}
		m_status->setText(names.isEmpty() ? tr("Connect a gamepad or choose an input from the list.")
		                  : m_use_combination->isChecked() ? names.join(", ")
		                  : tr("Press a button or move a stick or trigger.\n%1").arg(names.join(", ")));
	}

	QLabel* m_status = nullptr;
	QComboBox* m_sources = nullptr;
	QCheckBox* m_use_combination = nullptr;
	QLabel* m_combination_label = nullptr;
	QDialogButtonBox* m_buttons = nullptr;
	QString m_combination;
	QHash<SDL_JoystickID, Device> m_pads;
	QTimer m_timer;
	bool m_sdl = false;
};

bool IsPadMapping(const QString& entry) {
	return entry.startsWith(QLatin1String(PAD_PREFIX)) || entry == QLatin1String("Pad=Disabled") ||
	       entry == QLatin1String(PAD_AXIS_MODE);
}

bool IsOtherMapping(const QString& entry) {
	return entry.startsWith(QLatin1String("TouchParticleSkin=")) ||
	       entry.startsWith(QLatin1String("TouchCursorImage="));
}

QLatin1String RumblePrefix() {
	return QLatin1String(Pad::XboxRumblePrefix.data(), Pad::XboxRumblePrefix.size());
}

QHash<QString, QString> ParsePadMapping(const QStringList& mapping) {
	QHash<QString, QString> result;
	if (mapping.isEmpty()) {
		for (const auto& binding: Pad::DefaultButtons) result.insert(QLatin1String(binding.control), QLatin1String(binding.source));
		result.insert(QStringLiteral("TouchPad"), QStringLiteral("Back"));
	}
	if (!mapping.contains(QLatin1String(PAD_AXIS_MODE))) {
		for (std::size_t i = Pad::FirstStickSource; i < Pad::Sources.size(); ++i) {
			const auto name = QLatin1String(Pad::Sources[i].name);
			result.insert(name, name);
		}
	}
	for (const auto& entry: mapping) {
		const auto equal = entry.indexOf(QLatin1Char('='));
		if (!entry.startsWith(QLatin1String(PAD_PREFIX)) || equal < 0) continue;
		const auto binding = NormalizePadBinding(entry.mid(equal + 1));
		for (auto iter = result.begin(); iter != result.end();) {
			if (*iter == binding) iter = result.erase(iter);
			else ++iter;
		}
		result.insert(entry.mid(sizeof(PAD_PREFIX) - 1, equal - (sizeof(PAD_PREFIX) - 1)), binding);
	}
	return result;
}

QString ParseSwipeModifier(const QStringList& mapping) {
	const auto prefix = QString::fromLatin1(SWIPE_MODIFIER) + QLatin1Char('=');
	QString modifier;
	for (const auto& entry: mapping) {
		if (entry.startsWith(prefix)) modifier = entry.mid(prefix.size());
	}
	return modifier;
}

QHash<QString, QString> ParseMapping(const QStringList& mapping) {
	QHash<QString, QString> result;
	for (const auto& entry: mapping) {
		if (entry.startsWith(QLatin1String(MOUSE_SENSITIVITY)) || IsOtherMapping(entry) || IsPadMapping(entry) ||
		    entry.startsWith(RumblePrefix()) ||
		    entry.startsWith(QLatin1String(TOUCH_MODIFIER_SOURCE)) ||
		    entry.startsWith(QString::fromLatin1(SWIPE_MODIFIER) + QLatin1Char('='))) {
			continue;
		}
		const auto separator = entry.indexOf(QLatin1Char('='));
		if (separator > 0 && separator + 1 < entry.size()) {
			const auto binding = entry.mid(separator + 1);
			for (auto item = result.begin(); item != result.end();) {
				if (item.value().compare(binding, Qt::CaseInsensitive) == 0) {
					item = result.erase(item);
				} else {
					++item;
				}
			}
			result.insert(entry.left(separator), binding);
		}
	}
	return result;
}

double ParseMouseSensitivity(const QStringList& mapping) {
	for (const auto& entry: mapping) {
		if (entry.startsWith(QLatin1String(MOUSE_SENSITIVITY))) {
			return entry.mid(sizeof(MOUSE_SENSITIVITY) - 1).toDouble();
		}
	}
	return DEFAULT_MOUSE_SENSITIVITY;
}

} // namespace

InputMappingWidget::InputMappingWidget(const QStringList& mapping, QWidget* parent)
    : QWidget(parent) {
	auto* layout = new QVBoxLayout(this);
	layout->setContentsMargins(0, 0, 0, 0);
	layout->setSpacing(12);

	auto* intro = new QLabel(
	    tr("Set independent keyboard and gamepad bindings for each DualSense control (including GyroHoldModifier and TouchPadSwipeModifier). "
	       "Press F7 in-game to toggle mouse movement on the right stick."),
	    this);
	intro->setWordWrap(true);
	intro->setProperty("textStyle", QStringLiteral("Body/Description"));
	intro->setProperty("tone", QStringLiteral("secondary"));
	layout->addWidget(intro);

	auto* settings = new QGridLayout;
	settings->setHorizontalSpacing(16);
	settings->setVerticalSpacing(6);

	auto* mouse_label = new QLabel(tr("Mouse sensitivity"), this);
	mouse_label->setProperty("textStyle", QStringLiteral("Body/Strong"));
	m_sensitivity = new QDoubleSpinBox(this);
	m_sensitivity->setObjectName(QStringLiteral("controls_mouse_sensitivity"));
	m_sensitivity->setButtonSymbols(QAbstractSpinBox::NoButtons);
	m_sensitivity->setRange(0.1, 5.0);
	m_sensitivity->setSingleStep(0.1);
	m_sensitivity->setDecimals(1);
	m_sensitivity->setSuffix(QStringLiteral("x"));
	m_sensitivity->setMinimumHeight(36);
	mouse_label->setBuddy(m_sensitivity);
	settings->addWidget(mouse_label, 0, 0);
	settings->addWidget(m_sensitivity, 1, 0);

	auto* vibration_label = new QLabel(tr("Xbox vibration threshold"), this);
	vibration_label->setProperty("textStyle", QStringLiteral("Body/Strong"));
	m_rumble_floor = new QSpinBox(this);
	m_rumble_floor->setObjectName(QStringLiteral("controls_rumble_floor"));
	m_rumble_floor->setButtonSymbols(QAbstractSpinBox::NoButtons);
	m_rumble_floor->setRange(0, 100);
	m_rumble_floor->setSuffix(QStringLiteral("%"));
	m_rumble_floor->setToolTip(tr("Ignore Xbox rumble when both motors are at or below this level. 0% disables filtering."));
	m_rumble_floor->setMinimumHeight(36);
	vibration_label->setBuddy(m_rumble_floor);
	settings->addWidget(vibration_label, 0, 1);
	settings->addWidget(m_rumble_floor, 1, 1);

	m_touchpad_source = new QComboBox(this);
	m_touchpad_source->setObjectName(QStringLiteral("controls_touchpad_source"));
	m_touchpad_source->setProperty("select", true);
	m_touchpad_source->setAccessibleName(tr("Touchpad movement source"));
	m_touchpad_source->setToolTip(tr("Control used to move the touchpad contact while holding the modifier"));
	m_touchpad_source->addItem(tr("Left stick"), QStringLiteral("LeftStick"));
	m_touchpad_source->addItem(tr("Right stick"), QStringLiteral("RightStick"));
	m_touchpad_source->addItem(tr("D-pad"), QStringLiteral("Dpad"));
	m_touchpad_source->setMinimumHeight(36);
	auto* touchpad_label = new QLabel(tr("Touchpad movement source"), this);
	touchpad_label->setProperty("textStyle", QStringLiteral("Body/Strong"));
	touchpad_label->setBuddy(m_touchpad_source);
	settings->addWidget(touchpad_label, 0, 2);
	settings->addWidget(m_touchpad_source, 1, 2);
	settings->setColumnStretch(3, 1);
	layout->addLayout(settings);

	m_bindings = new QTreeWidget(this);
	m_bindings->setObjectName(QStringLiteral("controls_bindings_tree"));
	m_bindings->setColumnCount(3);
	m_bindings->setHeaderLabels({tr("DualSense control"), tr("Keyboard / mouse"), tr("Gamepad (Xbox / SDL)")});
	m_bindings->setRootIsDecorated(false);
	m_bindings->setAlternatingRowColors(true);
	m_bindings->setSelectionMode(QAbstractItemView::SingleSelection);
	m_bindings->setMinimumHeight(360);
	m_bindings->header()->setSectionResizeMode(0, QHeaderView::Stretch);
	m_bindings->header()->setSectionResizeMode(1, QHeaderView::Stretch);
	m_bindings->header()->setSectionResizeMode(2, QHeaderView::Stretch);
	layout->addWidget(m_bindings, 1);

	auto* controls  = new QHBoxLayout;
	controls->setSpacing(8);
	m_change_button = new QPushButton(tr("Custom keyboard…"), this);
	m_change_button->setProperty("kind", QStringLiteral("secondary"));
	m_pad_button = new QPushButton(tr("Custom gamepad…"), this);
	m_pad_button->setProperty("kind", QStringLiteral("secondary"));
	m_clear_button = new QPushButton(tr("Clear"), this);
	m_clear_button->setProperty("kind", QStringLiteral("secondary"));
	auto* defaults = new QPushButton(tr("Reset defaults"), this);
	defaults->setProperty("kind", QStringLiteral("secondary"));
	controls->addWidget(m_change_button);
	controls->addWidget(m_pad_button);
	controls->addWidget(m_clear_button);
	controls->addWidget(defaults);
	controls->addStretch();
	layout->addLayout(controls);

	LoadMapping(mapping);

	connect(m_bindings, &QTreeWidget::itemDoubleClicked, this,
	        [this](QTreeWidgetItem*, int column) { ChangeBinding(column == GAMEPAD_COLUMN); });
	connect(m_bindings, &QTreeWidget::currentItemChanged, this, [this]() { UpdateButtons(); });
	connect(m_bindings, &QTreeWidget::itemClicked, this, [this]() { UpdateButtons(); });
	connect(m_change_button, &QPushButton::clicked, this, [this]() { ChangeBinding(false); });
	connect(m_pad_button, &QPushButton::clicked, this, [this]() { ChangeBinding(true); });
	connect(m_clear_button, &QPushButton::clicked, this, [this]() { ClearBinding(); });
	connect(defaults, &QPushButton::clicked, this, [this]() { RestoreDefaults(); });
	connect(m_sensitivity, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [this](double) { EmitChanged(); });
	connect(m_rumble_floor, qOverload<int>(&QSpinBox::valueChanged), this, [this](int) { EmitChanged(); });
	connect(m_touchpad_source, &QComboBox::activated, this, [this](int) { EmitChanged(); });
	LauncherTheme::ApplyTextStyles(this);
	UpdateButtons();
}

void InputMappingWidget::SetMapping(const QStringList& mapping) {
	LoadMapping(mapping);
}

void InputMappingWidget::LoadMapping(const QStringList& mapping) {
	m_loading = true;
	const auto parsed = ParseMapping(mapping);
	const auto swipe_modifier = ParseSwipeModifier(mapping);
	m_custom_bindings = !parsed.isEmpty();
	m_pad_changed = false;
	m_other_mapping.clear();
	m_pad_mapping.clear();
	for (const auto& entry: mapping) {
		if (IsOtherMapping(entry)) m_other_mapping.append(entry);
		if (IsPadMapping(entry)) m_pad_mapping.append(entry);
	}
	const auto pad_mapping = ParsePadMapping(m_pad_mapping);

	m_sensitivity->setValue(ParseMouseSensitivity(mapping));
	m_rumble_floor->setValue(Pad::DefaultXboxRumbleFloor);
	for (const auto& entry: mapping) {
		if (entry.startsWith(RumblePrefix())) {
			bool valid = false;
			const auto value = entry.mid(RumblePrefix().size()).toInt(&valid);
			if (valid) m_rumble_floor->setValue(value);
		}
	}
	m_touchpad_source->setCurrentIndex(0);
	const auto source_prefix = QLatin1String(TOUCH_MODIFIER_SOURCE);
	for (const auto& entry: mapping) {
		if (entry.startsWith(source_prefix)) {
			const auto index = m_touchpad_source->findData(entry.mid(source_prefix.size()));
			if (index >= 0) m_touchpad_source->setCurrentIndex(index);
		}
	}

	m_bindings->clear();
	for (const auto& control: PAD_CONTROLS) {
		auto* item = new QTreeWidgetItem(m_bindings);
		item->setText(0, tr(control.label));
		item->setData(0, Qt::UserRole, QString::fromLatin1(control.id));
		const auto id = QString::fromLatin1(control.id);
		SetBinding(item, GAMEPAD_COLUMN, pad_mapping.value(id));
		SetBinding(item, BINDING_COLUMN, id == QLatin1String(SWIPE_MODIFIER) ? swipe_modifier :
		                 m_custom_bindings ? parsed.value(id) : QString::fromLatin1(control.default_binding));
	}
	if (m_bindings->topLevelItemCount() > 0) {
		m_bindings->setCurrentItem(m_bindings->topLevelItem(0));
	}
	m_loading = false;
	LauncherTheme::ApplyTextStyles(this);
	UpdateButtons();
}

void InputMappingWidget::EmitChanged() {
	if (!m_loading) {
		emit MappingChanged(Mapping());
	}
}

QStringList InputMappingWidget::Mapping() const {
	QStringList result = m_other_mapping;
	if (!m_pad_changed) result.append(m_pad_mapping);
	bool has_keyboard = false;
	bool has_gamepad = false;
	for (int index = 0; index < m_bindings->topLevelItemCount(); index++) {
		const auto* item = m_bindings->topLevelItem(index);
		const auto id = item->data(0, Qt::UserRole).toString();
		const auto binding = item->data(BINDING_COLUMN, Qt::UserRole).toString();
		const bool is_modifier = id == QLatin1String(SWIPE_MODIFIER);
		if (!binding.isEmpty() && (is_modifier || m_custom_bindings)) {
			result.append(id + QLatin1Char('=') + binding);
			has_keyboard = has_keyboard || !is_modifier;
		}
		const auto pad = item->data(GAMEPAD_COLUMN, Qt::UserRole).toString();
		if (m_pad_changed && !pad.isEmpty()) {
			result.append(QLatin1String(PAD_PREFIX) + id + QLatin1Char('=') + pad);
			has_gamepad = true;
		}
	}
	if (m_pad_changed) {
		result.append(QLatin1String(PAD_AXIS_MODE));
		if (!has_gamepad) result.append(QStringLiteral("Pad=Disabled"));
	}
	if (m_rumble_floor->value() != Pad::DefaultXboxRumbleFloor) {
		result.append(RumblePrefix() + QString::number(m_rumble_floor->value()));
	}
	if (m_custom_bindings && !has_keyboard) result.append(QStringLiteral("Keyboard=Disabled"));
	if (m_touchpad_source->currentIndex() != 0) {
		result.append(QLatin1String(TOUCH_MODIFIER_SOURCE) + m_touchpad_source->currentData().toString());
	}
	if (m_sensitivity->value() != DEFAULT_MOUSE_SENSITIVITY) {
		result.append(QLatin1String(MOUSE_SENSITIVITY) +
		              QString::number(m_sensitivity->value(), 'f', 1));
	}
	return result;
}

void InputMappingWidget::ChangeBinding(bool gamepad) {
	auto* item = m_bindings->currentItem();
	if (item == nullptr) {
		return;
	}

	const bool is_modifier = item->data(0, Qt::UserRole).toString() == QLatin1String(SWIPE_MODIFIER);
	const int column = gamepad ? GAMEPAD_COLUMN : BINDING_COLUMN;
	QString binding;
	if (gamepad) {
		GamepadCaptureDialog dialog(this, item->data(column, Qt::UserRole).toString());
		if (dialog.exec() != QDialog::Accepted) return;
		binding = dialog.Binding();
		m_pad_changed = true;
	} else {
		InputCaptureDialog dialog(this, is_modifier);
		if (dialog.exec() != QDialog::Accepted) return;
		binding = dialog.Binding();
	}

	for (int index = 0; index < m_bindings->topLevelItemCount(); index++) {
		auto* other = m_bindings->topLevelItem(index);
		if (other != item && other->data(column, Qt::UserRole).toString().compare(binding, Qt::CaseInsensitive) == 0) {
			SetBinding(other, column, {});
			if (!gamepad && other->data(0, Qt::UserRole).toString() != QLatin1String(SWIPE_MODIFIER)) {
				m_custom_bindings = true;
			}
		}
	}
	SetBinding(item, column, binding);
	if (!gamepad && !is_modifier) m_custom_bindings = true;
	EmitChanged();
}

void InputMappingWidget::ClearBinding() {
	auto* item = m_bindings->currentItem();
	if (item == nullptr) return;
	const bool gamepad = m_bindings->currentColumn() == GAMEPAD_COLUMN;
	SetBinding(item, gamepad ? GAMEPAD_COLUMN : BINDING_COLUMN, {});
	if (gamepad) m_pad_changed = true;
	else if (item->data(0, Qt::UserRole).toString() != QLatin1String(SWIPE_MODIFIER)) m_custom_bindings = true;
	EmitChanged();
}

void InputMappingWidget::RestoreDefaults() {
	m_loading = true;
	const auto defaults = ParsePadMapping({});
	for (int index = 0; index < m_bindings->topLevelItemCount(); index++) {
		auto* item = m_bindings->topLevelItem(index);
		SetBinding(item, BINDING_COLUMN, QString::fromLatin1(PAD_CONTROLS[index].default_binding));
		SetBinding(item, GAMEPAD_COLUMN, defaults.value(item->data(0, Qt::UserRole).toString()));
	}
	m_pad_mapping.clear();
	m_pad_changed = false;
	m_rumble_floor->setValue(Pad::DefaultXboxRumbleFloor);
	m_sensitivity->setValue(DEFAULT_MOUSE_SENSITIVITY);
	m_touchpad_source->setCurrentIndex(0);
	m_custom_bindings = false;
	m_loading = false;
	EmitChanged();
}

void InputMappingWidget::SetBinding(QTreeWidgetItem* item, int column, const QString& binding) {
	if (item == nullptr) {
		return;
	}
	item->setData(column, Qt::UserRole, binding);
	item->setText(column, binding.isEmpty() ? tr("None") : column == GAMEPAD_COLUMN ? PadLabel(binding) : binding);
	LauncherTheme::ApplyTextStyles(this);
	UpdateButtons();
}

void InputMappingWidget::UpdateButtons() {
	if (m_change_button == nullptr) {
		return;
	}
	const auto* item = m_bindings->currentItem();
	m_change_button->setEnabled(item != nullptr);
	m_pad_button->setEnabled(item != nullptr);
	const auto column = m_bindings->currentColumn() == GAMEPAD_COLUMN ? GAMEPAD_COLUMN : BINDING_COLUMN;
	m_clear_button->setEnabled(item != nullptr && !item->data(column, Qt::UserRole).toString().isEmpty());
}

InputMappingDialog::InputMappingDialog(const QStringList& mapping, QWidget* parent)
    : QDialog(parent) {
	setWindowTitle(tr("Input Mapping"));
	setStyleSheet(QStringLiteral("QDialog { background: #ECE8E0; color: #171513; } QLabel { color: #171513; }"));
	resize(710, 650);

	auto* layout = new QVBoxLayout(this);
	m_widget = new InputMappingWidget(mapping, this);
	layout->addWidget(m_widget);

	auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
	connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
	layout->addWidget(buttons);
	LauncherTheme::ApplyTextStyles(this);
}

QStringList InputMappingDialog::Mapping() const {
	return m_widget->Mapping();
}
