#pragma once

#include <QStringList>
#include <memory>

#include "grammar.h"

struct Language {
    QString id;   // also what a document remembers
    QString name; // as people write it: not translated
    QString scope;
    QStringList inject;
    QStringList fileTypes; // extensions, or whole names
    QStringList ownTypes;  // those of them a grammar of the user's asked for
};

// How a language writes a comment: from a mark to the end of the line, or
// between two marks.
struct CommentMarks {
    QByteArray open, close;
};
CommentMarks commentMarks(const QString &scope);

// The languages there are: the ones Galley comes with, and any grammar in
// ~/.config/galley/grammars.
class Languages {
public:
    // Read once, at the first use. Tests pass a folder of their own.
    static Languages &instance();
    explicit Languages(const QString &folder);

    const QList<Language> &all() const { return m_languages; }
    const Language *find(const QString &id) const;
    // From the name of the file and how it begins; empty when neither tells.
    QString detect(const QString &path, const QByteArray &head) const;
    // Shared by the documents that need it, and made when the first one does.
    std::shared_ptr<Tokenizer> tokenizer(const QString &id);

private:
    QList<Language> m_languages;
    Tokenizer::Sources m_sources;
    QHash<QString, std::weak_ptr<Tokenizer>> m_tokenizers;
};
