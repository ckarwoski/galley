#include "app.h"

#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QStyleHints>

App::App(const QString &stateFolder, const QString &settingsFile, FilePicker *picker)
    : settings(settingsFile), workspace(stateFolder, picker), filter(stateFolder + "/commands") {
    workspace.keepClosed(settings.historyDays());
    QObject::connect(&filter, &Filter::newDocument, &workspace, &Workspace::newWith);
    QObject::connect(&workspace, &Workspace::documentClosed, &filter, &Filter::documentClosed);
}

void App::install(QQmlApplicationEngine &engine) {
    // Desktop themes can leave this off, and then no button knows the mouse is
    // over it: no highlight and no tooltip.
    QGuiApplication::styleHints()->setUseHoverEffects(true);
    qmlRegisterType<EditorView>("Galley", 1, 0, "EditorView");
    qmlRegisterUncreatableType<Document>("Galley", 1, 0, "Document", "Documents come from the workspace");
    engine.rootContext()->setContextProperty("settings", &settings);
    engine.rootContext()->setContextProperty("workspace", &workspace);
    engine.rootContext()->setContextProperty("finder", &finder);
    engine.rootContext()->setContextProperty("commandFilter", &filter);
    engine.rootContext()->setContextProperty("fonts", &fonts);
}
