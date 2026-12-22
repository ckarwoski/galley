#include "filter.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <signal.h>
#include <unistd.h>

Filter::Filter(const QString &historyFile, QObject *parent) : QObject(parent), m_historyFile(historyFile) {
    QFile file(historyFile);
    if (file.open(QIODevice::ReadOnly))
        m_history = QString::fromUtf8(file.readAll()).split('\n', Qt::SkipEmptyParts);
}

Filter::~Filter() { kill(); }

void Filter::run(EditorView *view, const QString &command, bool toNew) {
    if (running() || !view || !view->document() || command.trimmed().isEmpty() || (!toNew && !view->document()->editable()))
        return;
    m_history.removeAll(command);
    m_history.prepend(command);
    m_history = m_history.mid(0, 200);
    QSaveFile file(m_historyFile);
    if (file.open(QIODevice::WriteOnly)) { // losing the history is no reason to stop
        file.write(m_history.join('\n').toUtf8());
        file.commit();
    }

    m_view = view;
    m_document = view->document();
    m_toNew = toNew;
    m_failed = false;
    m_error.clear();
    m_output.clear();
    m_errors.clear();
    const Selection s = m_document->selection;
    m_selection = s;
    m_before = m_document->text();
    if (view->multiple() || (view->hasSelection() && s.column)) {
        m_input = Text::fromBytes(view->selectedText());
        m_fed = 0;
        m_end = m_input.size();
    } else {
        m_input = m_document->text();
        m_fed = view->hasSelection() ? s.from() : 0;
        m_end = view->hasSelection() ? s.to() : m_input.size();
    }

    auto *process = new QProcess(this);
    m_process = process;
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    // The names TextMate's commands expect.
    environment.insert("TM_LINE_NUMBER", QString::number(view->caretLine()));
    environment.insert("TM_TAB_SIZE", QString::number(m_document->tabSize));
    environment.insert("TM_SOFT_TABS", m_document->softTabs ? "YES" : "NO");
    QString folder = QDir::homePath();
    if (!m_document->path().isEmpty()) {
        const QFileInfo info(m_document->path());
        environment.insert("TM_FILEPATH", info.absoluteFilePath());
        environment.insert("TM_FILENAME", info.fileName());
        environment.insert("TM_DIRECTORY", info.absolutePath());
        if (info.dir().exists())
            folder = info.absolutePath();
    }
    process->setProcessEnvironment(environment);
    process->setWorkingDirectory(folder);
    // Its own group, so that cancelling reaches everything in the pipeline.
    process->setChildProcessModifier([] { ::setpgid(0, 0); });
    connect(process, &QProcess::started, this, &Filter::feed);
    connect(process, &QProcess::bytesWritten, this, [this, process] {
        if (process == m_process && process->bytesToWrite() < 256 * 1024)
            feed();
    });
    connect(process, &QProcess::readyReadStandardOutput, this, [this, process] {
        m_output += process->readAllStandardOutput();
        if (process == m_process && m_output.size() > MostOutput) {
            kill();
            finish(tr("Stopped: the command printed more than 512 MB."));
        }
    });
    connect(process, &QProcess::readyReadStandardError, this, [this, process] {
        const QByteArray bytes = process->readAllStandardError();
        if (m_errors.size() < 64 * 1024)
            m_errors += bytes;
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        // A command that doesn't read its input is fine: that isn't an error.
        if (process == m_process && error == QProcess::FailedToStart)
            finish(tr("Could not run the command: %1").arg(process->errorString()));
    });
    connect(process, &QProcess::finished, this, [this, process](int code, QProcess::ExitStatus status) {
        if (process != m_process)
            return;
        m_output += process->readAllStandardOutput();
        m_errors += process->readAllStandardError();
        // 141 is a command that stopped early because the next one had seen
        // enough, as in `sort | head`: that is how pipes work.
        if (status == QProcess::NormalExit && (code == 0 || code == 128 + SIGPIPE))
            return finish({});
        m_failed = status == QProcess::NormalExit;
        const QString said = QString::fromUtf8(m_errors).trimmed();
        const QString ended = tr("The command exited with status %1.").arg(code);
        finish(said.isEmpty() ? ended : ended + "\n" + said);
    });
    if (!toNew) // something else may be holding it still
        m_document->setLocked(true);
    emit changed();
    process->start("bash", {"-o", "pipefail", "-c", command});
}

void Filter::feed() {
    if (!m_process)
        return;
    while (m_fed < m_end && m_process->bytesToWrite() < 1024 * 1024) {
        const QByteArray bytes = m_input.read(m_fed, std::min<qint64>(256 * 1024, m_end - m_fed));
        if (m_process->write(bytes) < 0)
            break;
        m_fed += bytes.size();
    }
    if (m_fed >= m_end)
        m_process->closeWriteChannel();
}

void Filter::finish(const QString &error) {
    if (m_process) {
        m_process->deleteLater();
        m_process.clear();
    }
    m_input = Text();
    if (m_document && !m_toNew)
        m_document->setLocked(false);
    m_error = error;
    if (error.isEmpty())
        deliver();
    if (!m_failed)
        m_output.clear();
    emit changed();
    if (error.isEmpty())
        emit done();
}

void Filter::deliver() {
    if (m_toNew) {
        emit newDocument(m_output);
    } else if (m_view && m_document) {
        // The reader may be looking at another tab by now. The view does the
        // replacing, so show it the right document for the moment it takes.
        Document *shown = m_view->document();
        m_view->setDocument(m_document);
        m_document->selection = m_selection; // it may have moved meanwhile
        m_view->replaceSelectionOrAll(m_output);
        m_view->setDocument(shown);
    }
}

void Filter::kill() {
    if (!m_process)
        return;
    QProcess *process = m_process;
    m_process.clear();
    process->disconnect(this);
    if (process->processId() > 0)
        ::kill(-pid_t(process->processId()), SIGKILL);
    process->setParent(nullptr);
    QObject::connect(process, &QProcess::finished, process, &QObject::deleteLater);
}

void Filter::cancel() {
    if (!running())
        return;
    kill();
    finish(tr("Cancelled."));
}

void Filter::useAnyway() {
    if (!m_failed)
        return;
    if (!m_toNew && (!m_document || !m_document->text().sameVersion(m_before))) {
        clearError();
        m_error = tr("The text has changed since the command ran. Run it again.");
        emit changed();
        return;
    }
    m_failed = false;
    m_error.clear();
    deliver();
    m_output.clear();
    emit changed();
    emit done();
}

void Filter::clearError() {
    m_error.clear();
    m_failed = false;
    m_output.clear();
    emit changed();
}

void Filter::documentClosed(Document *document) {
    if (document != m_document)
        return;
    kill();
    m_document.clear();
    clearError();
}
