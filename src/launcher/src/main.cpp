#include "mainDialog.h"
#include "configurationListWidget.h"
#include "launcherTheme.h"

#include <QApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <cstring>

int main(int argc, char* argv[]) {
	if (argc == 3 && std::strcmp(argv[1], "--export-input-mapping") == 0) {
		QCoreApplication application(argc, argv);
		const auto args = application.arguments();
		if (args.size() != 3) return 2;
		const auto mapping = QJsonArray::fromStringList(ConfigurationListWidget::ReadInputMapping());
		const auto json = QJsonDocument(mapping).toJson(QJsonDocument::Compact);
		QSaveFile file(args.at(2));
		return file.open(QIODevice::WriteOnly) && file.write(json) == json.size() && file.commit() ? 0 : 1;
	}
	QApplication a(argc, argv);
	LauncherTheme::Initialize(a);

	MainDialog w;

	w.emit Start();

	w.show();

	return QApplication::exec();
}
