// signed — sign PDFs and fill them in with text and dates.

#include <QGuiApplication>
#include <QIcon>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QSettings>
#include <QDir>
#include <QUrl>
#include <cstdio>

#include "backend.h"
#include "cli.h"
#include "pageprovider.h"
#include "portalfilepicker.h"
#include "signatures.h"
#include "textitem.h"
#include "theme.h"
#include "translator.h"

int main(int argc, char *argv[]) {
    // Commands and help draw no window, so they must not need a display, even
    // where the desktop exports QT_QPA_PLATFORM=wayland. Bare signed prints
    // help, as a command line tool should; launchers say signed open.
    const QByteArray first = argc > 1 ? QByteArray(argv[1]) : QByteArray();
    const bool command = argc == 1 || isCliCommand(first) || first == "--help" || first == "-h" ||
                         first == "--version" || first == "-v";
    if (command) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
        // Qt's GTK platform theme opens a display of its own.
        qputenv("QT_QPA_PLATFORMTHEME", "generic");
    }

    // Matches the window to signed.desktop, so the compositor (Wayland
    // app_id) and the launcher pick up the installed icon. Set before
    // QGuiApplication is constructed: Qt's QDesktopUnixServices sends
    // org.freedesktop.host.portal.Registry.Register once when it is created if
    // the desktop file name is already known; setting it afterwards makes both
    // the queued retry and the portal service watcher fire Register on the same
    // connection, and the portal rejects the second call with "Connection
    // already associated with an application ID" on every launch.
    QGuiApplication::setDesktopFileName("signed");
    QGuiApplication app(argc, argv);
    app.setApplicationName("signed");
    app.setOrganizationName("signed");
    app.setApplicationVersion("0.3.2");
    app.setWindowIcon(QIcon::fromTheme("signed"));

    QStringList args = app.arguments();
    if (first == "--version" || first == "-v") {
        printf("signed %s\n", qPrintable(app.applicationVersion()));
        return 0;
    }
    if (command)
        return runCli(QStringList{"signed"} + (first == "--help" || first == "-h" ? QStringList{"help"} : args.mid(1)));
    if (first == "open")
        args.removeAt(1);

    QQuickStyle::setStyle("Material");
    qmlRegisterType<TextItem>("Signed", 1, 0, "TextItem");

    // Only the window is translated: the commands' output is read by scripts
    // and agents, so it stays English. Installed before anything is shown.
    Translator translator;
    app.installTranslator(&translator);

    Theme theme;
    QSettings settings;
    PortalFilePicker picker;
    SignatureLibrary signatures;
    auto *pages = new PageProvider();
    Backend backend(&picker, pages, &signatures, &settings);

    QQmlApplicationEngine engine;
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    // The engine takes ownership of the image providers.
    engine.addImageProvider("pages", pages);
    engine.addImageProvider("items", new FunctionImageProvider([&backend](const QString &id) {
        return backend.items()->image(id.toInt());
    }));
    engine.addImageProvider("preview", new FunctionImageProvider([&backend](const QString &id) {
        return backend.previewImage(id);
    }));
    engine.rootContext()->setContextProperty("translator", &translator);
    engine.rootContext()->setContextProperty("theme", &theme);
    engine.rootContext()->setContextProperty("backend", &backend);
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;

    if (args.size() > 1)
        backend.openUrl(QUrl::fromUserInput(args.at(1), QDir::currentPath(), QUrl::AssumeLocalFile));

    return app.exec();
}
