#include "mainDialog.h"
#include "configurationListWidget.h"
#include "launcherTheme.h"

#include <QApplication>
#include <QIcon>
#include <QLocale>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <cstring>

int main(int argc, char* argv[]) {
	QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));
	if (argc == 3 && std::strcmp(argv[1], "--export-input-mapping") == 0) {
		QCoreApplication application(argc, argv);
		const auto args = application.arguments();
		if (args.size() != 3) return 2;
		const auto mapping = QJsonArray::fromStringList(ConfigurationListWidget::ReadInputMapping());
		const auto json = QJsonDocument(mapping).toJson(QJsonDocument::Compact);
		QSaveFile file(args.at(2));
		return file.open(QIODevice::WriteOnly) && file.write(json) == json.size() && file.commit() ? 0 : 1;
	}
	if (argc >= 3 && std::strcmp(argv[1], "--migrate-profile-only") == 0) {
		QCoreApplication application(argc, argv);
		const auto args = application.arguments();
		if (args.size() != 4) return 2;
		return MainDialog::MigrateProfileOnly(args.at(2), args.at(3));
	}
	if (argc >= 3 && std::strcmp(argv[1], "--verify-experimental-dry-run") == 0) {
		QApplication a(argc, argv);
		LauncherTheme::Initialize(a);
		const auto args = a.arguments();
		const QString report_path = args.size() >= 3 ? args.at(2) : QString();
		QString old_profile;
		for (int i = 3; i + 1 < args.size(); ++i) {
			if (args.at(i) == QLatin1String("--old-profile")) {
				old_profile = args.at(i + 1);
				break;
			}
		}
		if (report_path.isEmpty()) return 2;
		return MainDialog::VerifyExperimentalDryRun(report_path, old_profile);
	}
	QApplication a(argc, argv);
	LauncherTheme::Initialize(a);
	const QIcon app_icon(QStringLiteral(":/icons/launcher.png"));
	a.setWindowIcon(app_icon);

	MainDialog w;
	w.setWindowIcon(app_icon);

	w.emit Start();

	w.show();

	return QApplication::exec();
}
