#pragma once

#include <QByteArray>
#include <QString>
#include <algorithm>
#include <functional>
#include <memory>
#include <vector>

// One replacement. A list of them is in order, doesn't overlap, and counts
// every position in the text as it was before the first.
struct Edit {
    qint64 pos = 0;
    qint64 removed = 0;
    QByteArray inserted;
};

// What an edit does to positions: this many bytes at pos became that many.
struct Change {
    qint64 pos = 0, removed = 0, added = 0;
};

// What two lists of changes do together, the second counting from the text the
// first leads to. Changes that touch become one.
std::vector<Change> followedBy(const std::vector<Change> &first, const std::vector<Change> &second);
// The changes that take them back.
std::vector<Change> reversed(const std::vector<Change> &changes);

// Two ends of a stretch of text, the caret at one of them.
struct Range {
    qint64 anchor = 0, caret = 0;

    qint64 from() const { return std::min(anchor, caret); }
    qint64 to() const { return std::max(anchor, caret); }
    bool empty() const { return anchor == caret; }
    bool operator==(const Range &) const = default;
};

// Finds where positions went in a list of changes, which is in order and
// counts from the text before the first, as a list of edits does.
class Shifts {
public:
    explicit Shifts(std::vector<Change> changes);
    explicit Shifts(const std::vector<Edit> &edits);
    // Text put in exactly at pos goes before it when after is set.
    qint64 moved(qint64 pos, bool after) const;
    // Text put in at either end of a range becomes part of it; a caret
    // stays after it.
    Range moved(const Range &range) const;

private:
    std::vector<Change> m_changes;
    std::vector<qint64> m_before; // how far everything after the first n moved
};

// Bytes that never move once written: a file (mapped or read), or text that
// was typed or pasted. Newlines are counted per block, so an index of a
// gigabyte is a couple of megabytes whatever its lines look like.
class Storage {
public:
    static constexpr qint64 Block = 4096;

    static std::shared_ptr<Storage> fromBytes(QByteArray bytes);
    // Maps the file. The caller guarantees nobody else writes to it: a mapped
    // file that is truncated by another program would crash the editor.
    static std::shared_ptr<Storage> fromPrivateFile(const QString &path, QString *error);
    static std::shared_ptr<Storage> writable(qint64 capacity);
    ~Storage();

    const char *data() const { return m_data; }
    qint64 size() const { return m_size; }
    qint64 newlines(qint64 from, qint64 to) const;
    // Offset of the nth (from 0) newline at or after from.
    qint64 nthNewline(qint64 from, qint64 n) const;

private:
    friend class Text;
    Storage() = default;
    void index();

    const char *m_data = nullptr;
    qint64 m_size = 0;
    QByteArray m_bytes;
    void *m_map = nullptr;
    std::vector<qint64> m_counts; // newlines before each block; empty when not indexed
};

// A document's text as an immutable balanced tree of pieces. Copying a Text
// is copying a pointer, so undo keeps whole versions and a background save
// reads a snapshot while typing goes on. Only one thread may edit; any may
// read its own copy.
class Text {
public:
    Text() = default;
    static Text fromStorage(std::shared_ptr<Storage> storage);
    static Text fromBytes(const QByteArray &bytes) { return fromStorage(Storage::fromBytes(bytes)); }

    qint64 size() const;
    qint64 lineCount() const;
    qint64 lineStart(qint64 line) const;
    // The end of the line's text, before its \n or \r\n.
    qint64 lineEnd(qint64 line) const;
    qint64 lineOf(qint64 pos) const;
    char at(qint64 pos) const;
    // Where the character that pos is inside of begins.
    qint64 characterStart(qint64 pos) const;
    QByteArray read(qint64 pos, qint64 length) const;
    QByteArray bytes() const { return read(0, size()); }
    // Hands over each contiguous run; stop by returning false.
    bool forEachRun(qint64 pos, qint64 length, const std::function<bool(const char *, qint64)> &visit) const;

    void replace(qint64 pos, qint64 length, const QByteArray &with);
    void replace(const std::vector<Edit> &edits);

    bool sameVersion(const Text &other) const { return m_root == other.m_root; }

    // How many pieces are above the deepest one, itself included.
    int depth() const;

    struct Node;
    using NodePtr = std::shared_ptr<const Node>;

private:
    // Typed text is appended to a shared block, so it is one piece per run.
    struct Appender {
        std::shared_ptr<Storage> block;
        qint64 used = 0;
    };
    NodePtr m_root;
    std::shared_ptr<Appender> m_appender;
};
