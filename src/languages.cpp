#include "languages.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QStandardPaths>

CommentMarks commentMarks(const QString &scope) {
    // Grammars don't say, so for the ones people add, what is known of the
    // usual languages; # serves the rest.
    static const QList<std::pair<QStringList, CommentMarks>> known{
        {{"source.lua", "source.sql", "source.haskell", "source.ada", "source.elm"}, {"--", {}}},
        {{"source.css"}, {"/*", "*/"}},
        {{"text.html", "text.xml", "text.plist"}, {"<!--", "-->"}},
        {{"source.json", "source.js", "source.ts", "source.tsx", "source.c", "source.cpp", "source.objc", "source.cs", "source.java",
          "source.go", "source.rust", "source.swift", "source.kotlin", "source.scala", "source.dart", "source.zig", "source.qml",
          "source.groovy", "source.php", "source.scss", "source.sass", "source.less"}, {"//", {}}},
        {{"source.clojure", "source.lisp", "source.scheme", "source.asm"}, {";", {}}},
        {{"text.tex", "source.erlang", "source.matlab"}, {"%", {}}},
        {{"source.viml"}, {"\"", {}}},
    };
    for (const auto &[scopes, marks] : known)
        for (const QString &name : scopes)
            if (scope == name || scope.startsWith(name + '.'))
                return marks;
    return {"#", {}};
}

Languages &Languages::instance() {
    static Languages languages(QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + "/galley/grammars");
    return languages;
}

Languages::Languages(const QString &folder) {
    const QStringList injections{"injection.ansible.keywords", "injection.ansible.jinja-braces",
                                 "injection.ansible.jinja-single-quote-escape", "injection.ansible.jinja-double-quote-escape"};
    m_languages = {
        {"ansible", "Ansible", "source.ansible", injections, {}, {}},
        {"css", "CSS", "source.css", {}, {"css"}, {}},
        {"diff", "Diff", "source.diff", {}, {"diff", "patch", "rej"}, {}},
        {"git-commit", "Git commit message", "text.git-commit", {}, {"COMMIT_EDITMSG", "MERGE_MSG", "SQUASH_MSG", "TAG_EDITMSG"}, {}},
        {"ini", "INI", "source.ini", {},
         {"ini", "conf", "cfg", "desktop", "service", "socket", "timer", "target", "mount", "path", "network", "netdev", "link",
          "properties", ".editorconfig", ".gitconfig", ".gitmodules"}, {}},
        {"json", "JSON", "source.json", {}, {"json", "jsonc", "webmanifest"}, {}},
        {"lua", "Lua", "source.lua", {}, {"lua", "rockspec"}, {}},
        {"markdown", "Markdown", "text.html.markdown", {}, {"md", "markdown", "mdown", "mkd"}, {}},
        {"python", "Python", "source.python", {}, {"py", "pyi", "pyw"}, {}},
        {"shell", "Shell", "source.shell", {}, {"sh", "bash", "zsh", "ksh"}, {}},
        {"toml", "TOML", "source.toml", {}, {"toml", "Cargo.lock", "poetry.lock", "uv.lock"}, {}},
        {"yaml", "YAML", "source.yaml", {}, {"yml", "yaml"}, {}},
    };
    for (const char *scope : {"injection.ansible.keywords", "injection.ansible.jinja-braces", "injection.ansible.jinja-conditionals",
                              "injection.ansible.jinja-single-quote-escape", "injection.ansible.jinja-double-quote-escape"})
        m_sources[scope] = QString(scope).replace("injection.ansible.", ":/grammars/ansible-") + ".json";
    m_sources["source.ansible-jinja"] = ":/grammars/jinja.json";
    for (const Language &language : std::as_const(m_languages))
        m_sources[language.scope] = ":/grammars/" + language.id + ".json";

    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QJsonObject json = QJsonDocument::fromJson(file.readAll()).object();
        const QString scope = json.value("scopeName").toString();
        // Without rules it would only take the colors away.
        if (scope.isEmpty() || (m_sources.contains(scope) && !json.value("patterns").isArray()))
            continue;
        m_sources[scope] = info.filePath();
        QStringList fileTypes;
        for (const QJsonValue &type : json.value("fileTypes").toArray())
            fileTypes << type.toString();
        // One for a language there is already takes its place.
        const auto known = std::find_if(m_languages.begin(), m_languages.end(), [&](const Language &l) { return l.scope == scope; });
        if (known == m_languages.end())
            m_languages << Language{scope, json.value("name").toString(scope), scope, {}, fileTypes, fileTypes};
        else {
            known->name = json.value("name").toString(known->name);
            known->fileTypes += fileTypes;
            known->ownTypes += fileTypes;
        }
    }
    std::sort(m_languages.begin(), m_languages.end(),
              [](const Language &a, const Language &b) { return a.name.compare(b.name, Qt::CaseInsensitive) < 0; });
}

const Language *Languages::find(const QString &id) const {
    for (const Language &language : m_languages)
        if (language.id == id)
            return &language;
    return nullptr;
}

QString Languages::detect(const QString &path, const QByteArray &head) const {
    const QFileInfo info(path);
    const QString name = info.fileName(), extension = info.suffix().toLower();
    const QByteArray firstLine = head.left(head.indexOf('\n') < 0 ? head.size() : head.indexOf('\n')).left(200);
    if (firstLine.startsWith("#!")) {
        if (firstLine.contains("ansible"))
            return "ansible";
        if (firstLine.contains("python"))
            return "python";
        if (firstLine.contains("lua"))
            return "lua";
        static const QRegularExpression shell("\\b(ba|z|k|da)?sh\\b");
        if (shell.match(QString::fromUtf8(firstLine)).hasMatch())
            return "shell";
    }
    // A type is an extension or a whole name, like Dockerfile. The longest one
    // that fits decides, and of C and c the one written like the file's.
    const auto byType = [&](QStringList Language::*types) {
        QString best;
        qsizetype most = 0;
        for (const Language &language : m_languages)
            for (const QString &type : language.*types) {
                if (type.isEmpty() || (name != type && !name.endsWith('.' + type, Qt::CaseInsensitive)))
                    continue;
                const qsizetype fit = 2 * type.size() + (name.endsWith(type) ? 1 : 0);
                if (fit > most) {
                    most = fit;
                    best = language.id;
                }
            }
        return best;
    };
    // What the user's own grammars ask for goes first. Another grammar for
    // YAML still leaves Ansible to be told from it.
    if (const QString own = byType(&Language::ownTypes); !own.isEmpty() && own != "yaml")
        return own;
    if (extension == "yml" || extension == "yaml") {
        // Ansible is YAML by its place in a project, or by what it says.
        static const QRegularExpression place(
            "(^|/)(playbooks|tasks|handlers|defaults|vars|meta|host_vars|group_vars|molecule)/|playbook[^/]*$"
            "|(^|/)(site|galaxy|execution-environment|requirements)\\.ya?ml$|\\.ansible\\.ya?ml$");
        static const QRegularExpression play(
            "^#.*code: language=ansible|^- *(hosts|import_playbook|ansible\\.builtin\\.\\w+) *:|^- [^\\n]*\\n(  [^\\n]*\\n)*?  hosts *:",
            QRegularExpression::MultilineOption);
        if (place.match(path).hasMatch() || play.match(QString::fromUtf8(head.left(16 * 1024))).hasMatch())
            return "ansible";
        return "yaml";
    }
    // What `git diff | galley -` brings has no name to go by.
    static const QRegularExpression diff("^diff --git |^--- .+\\n\\+\\+\\+ .+\\n@@ ", QRegularExpression::MultilineOption);
    if (path.isEmpty() && diff.match(QString::fromUtf8(head)).hasMatch())
        return "diff";
    static const QStringList shellFiles{".bashrc", ".bash_profile", ".bash_aliases", ".profile", ".zshrc", ".zshenv", "PKGBUILD"};
    if (shellFiles.contains(name))
        return "shell";
    return byType(&Language::fileTypes);
}

std::shared_ptr<Tokenizer> Languages::tokenizer(const QString &id) {
    const Language *language = find(id);
    if (!language)
        return nullptr;
    std::shared_ptr<Tokenizer> shared = m_tokenizers.value(id).lock();
    if (!shared) {
        shared = std::make_shared<Tokenizer>(m_sources, language->scope, language->inject);
        if (!shared->valid())
            return nullptr;
        m_tokenizers[id] = shared;
    }
    return shared;
}
