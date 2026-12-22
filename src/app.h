#pragma once

#include "filter.h"
#include "finder.h"
#include "fonts.h"
#include "settings.h"
#include "workspace.h"

class QQmlApplicationEngine;

// The objects behind the window, put together the same way for the app and
// for the tests that drive the real window.
class App {
public:
    App(const QString &stateFolder, const QString &settingsFile, FilePicker *picker);
    void install(QQmlApplicationEngine &engine);

    Settings settings;
    Workspace workspace;
    Finder finder;
    Filter filter;
    Fonts fonts;
};
