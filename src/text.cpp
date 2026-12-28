#include "text.h"

#include <QFile>
#include <algorithm>
#include <cstring>
#include <fcntl.h>
#include <random>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

qint64 countIn(const char *from, const char *to) {
    return std::count(from, to, '\n');
}

constexpr qint64 AppendBlock = 64 * 1024;

} // namespace

std::vector<Change> followedBy(const std::vector<Change> &first, const std::vector<Change> &second) {
    std::vector<Change> result;
    auto a = first.begin();
    auto b = second.begin();
    qint64 shift = 0; // how far the first list moved everything before a
    while (a != first.end() || b != second.end()) {
        // What touches, as a stretch of the text between the two lists.
        const qint64 from = std::min(a != first.end() ? a->pos + shift : b->pos, b != second.end() ? b->pos : a->pos + shift);
        const qint64 before = shift;
        qint64 to = from, grown = 0;
        for (;;) {
            if (a != first.end() && a->pos + shift <= to) {
                to = std::max(to, a->pos + shift + a->added);
                shift += a->added - a->removed;
                ++a;
            } else if (b != second.end() && b->pos <= to) {
                to = std::max(to, b->pos + b->removed);
                grown += b->added - b->removed;
                ++b;
            } else {
                break;
            }
        }
        result.push_back({from - before, (to - shift) - (from - before), to - from + grown});
    }
    return result;
}

std::vector<Change> reversed(const std::vector<Change> &changes) {
    std::vector<Change> result;
    result.reserve(changes.size());
    qint64 shift = 0;
    for (const Change &change : changes) {
        result.push_back({change.pos + shift, change.added, change.removed});
        shift += change.added - change.removed;
    }
    return result;
}

Shifts::Shifts(std::vector<Change> changes) : m_changes(std::move(changes)), m_before{0} {
    m_before.reserve(m_changes.size() + 1);
    for (const Change &change : m_changes)
        m_before.push_back(m_before.back() + change.added - change.removed);
}

Shifts::Shifts(const std::vector<Edit> &edits) : Shifts([&] {
    std::vector<Change> changes;
    changes.reserve(edits.size());
    for (const Edit &edit : edits)
        changes.push_back({edit.pos, edit.removed, edit.inserted.size()});
    return changes;
}()) {}

qint64 Shifts::moved(qint64 pos, bool after) const {
    auto change = std::partition_point(m_changes.begin(), m_changes.end(),
                                       [&](const Change &c) { return c.pos + c.removed < pos; });
    for (; change != m_changes.end() && (change->pos < pos || (change->pos == pos && after && change->removed == 0)); ++change)
        if (change->pos + change->removed > pos) // it was inside what is gone
            return change->pos + m_before[size_t(change - m_changes.begin())] + change->added;
    return pos + m_before[size_t(change - m_changes.begin())];
}

Range Shifts::moved(const Range &range) const {
    if (range.empty()) {
        const qint64 pos = moved(range.caret, true);
        return {pos, pos};
    }
    const qint64 from = moved(range.from(), false), to = std::max(from, moved(range.to(), true));
    return range.caret < range.anchor ? Range{to, from} : Range{from, to};
}

std::shared_ptr<Storage> Storage::fromBytes(QByteArray bytes) {
    std::shared_ptr<Storage> storage(new Storage);
    storage->m_bytes = std::move(bytes);
    storage->m_data = storage->m_bytes.constData();
    storage->m_size = storage->m_bytes.size();
    storage->index();
    return storage;
}

std::shared_ptr<Storage> Storage::fromPrivateFile(const QString &path, QString *error) {
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC);
    struct stat info;
    if (fd < 0 || ::fstat(fd, &info) != 0) {
        *error = QString::fromLocal8Bit(strerror(errno));
        if (fd >= 0)
            ::close(fd);
        return nullptr;
    }
    std::shared_ptr<Storage> storage(new Storage);
    storage->m_size = info.st_size;
    if (info.st_size > 0) {
        void *map = ::mmap(nullptr, size_t(info.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
        if (map == MAP_FAILED) {
            *error = QString::fromLocal8Bit(strerror(errno));
            ::close(fd);
            return nullptr;
        }
        storage->m_map = map;
        storage->m_data = static_cast<const char *>(map);
        ::madvise(map, size_t(info.st_size), MADV_WILLNEED);
    }
    ::close(fd);
    storage->index();
    return storage;
}

std::shared_ptr<Storage> Storage::writable(qint64 capacity) {
    std::shared_ptr<Storage> storage(new Storage);
    storage->m_bytes = QByteArray(capacity, Qt::Uninitialized);
    storage->m_data = storage->m_bytes.data();
    storage->m_size = capacity;
    return storage;
}

Storage::~Storage() {
    if (m_map)
        ::munmap(m_map, size_t(m_size));
}

void Storage::index() {
    m_counts.reserve(size_t(m_size / Block + 2));
    qint64 total = 0;
    for (qint64 at = 0; at < m_size; at += Block) {
        m_counts.push_back(total);
        total += countIn(m_data + at, m_data + std::min(at + Block, m_size));
    }
    m_counts.push_back(total);
}

qint64 Storage::newlines(qint64 from, qint64 to) const {
    if (m_counts.empty() || to - from <= Block)
        return countIn(m_data + from, m_data + to);
    const qint64 first = from / Block, last = to / Block;
    return m_counts[size_t(last)] + countIn(m_data + last * Block, m_data + to)
           - m_counts[size_t(first)] - countIn(m_data + first * Block, m_data + from);
}

qint64 Storage::nthNewline(qint64 from, qint64 n) const {
    qint64 at = from;
    if (!m_counts.empty()) {
        const qint64 target = m_counts[size_t(from / Block)] + countIn(m_data + from / Block * Block, m_data + from) + n;
        // The last block with no more than target newlines before it.
        const auto it = std::upper_bound(m_counts.begin(), m_counts.end(), target);
        const qint64 block = qint64(it - m_counts.begin()) - 1;
        if (block > from / Block) {
            at = block * Block;
            n = target - m_counts[size_t(block)];
        }
    }
    for (;;) {
        const void *found = memchr(m_data + at, '\n', size_t(m_size - at));
        if (!found)
            return m_size;
        at = static_cast<const char *>(found) - m_data;
        if (n-- == 0)
            return at;
        ++at;
    }
}

struct Text::Node {
    std::shared_ptr<Storage> storage;
    qint64 start, length, newlines;
    quint32 priority;
    NodePtr left, right;
    qint64 totalLength, totalNewlines;
};

namespace {

using Node = Text::Node;
using NodePtr = Text::NodePtr;

qint64 lengthOf(const NodePtr &node) { return node ? node->totalLength : 0; }
qint64 newlinesOf(const NodePtr &node) { return node ? node->totalNewlines : 0; }

quint32 randomPriority() {
    static thread_local std::minstd_rand generator{std::random_device{}()};
    return quint32(generator());
}

NodePtr make(const std::shared_ptr<Storage> &storage, qint64 start, qint64 length, qint64 newlines, quint32 priority,
             NodePtr left, NodePtr right) {
    auto node = std::make_shared<Node>();
    node->storage = storage;
    node->start = start;
    node->length = length;
    node->newlines = newlines;
    node->priority = priority;
    node->totalLength = lengthOf(left) + length + lengthOf(right);
    node->totalNewlines = newlinesOf(left) + newlines + newlinesOf(right);
    node->left = std::move(left);
    node->right = std::move(right);
    return node;
}

NodePtr with(const NodePtr &node, NodePtr left, NodePtr right) {
    return make(node->storage, node->start, node->length, node->newlines, node->priority, std::move(left), std::move(right));
}

NodePtr merge(const NodePtr &a, const NodePtr &b) {
    if (!a)
        return b;
    if (!b)
        return a;
    if (a->priority >= b->priority)
        return with(a, a->left, merge(a->right, b));
    return with(b, merge(a, b->left), b->right);
}

std::pair<NodePtr, NodePtr> split(const NodePtr &node, qint64 pos) {
    if (!node)
        return {};
    const qint64 before = lengthOf(node->left);
    if (pos <= before) {
        auto [a, b] = split(node->left, pos);
        return {a, with(node, b, node->right)};
    }
    if (pos >= before + node->length) {
        auto [a, b] = split(node->right, pos - before - node->length);
        return {with(node, node->left, a), b};
    }
    const qint64 head = pos - before;
    // Count the shorter side; the other is what remains.
    qint64 headLines;
    if (head <= node->length / 2)
        headLines = node->storage->newlines(node->start, node->start + head);
    else
        headLines = node->newlines - node->storage->newlines(node->start + head, node->start + node->length);
    // Each half draws a priority of its own: halves that share one would line
    // up into a list, as deep as there are pieces.
    return {merge(node->left, make(node->storage, node->start, head, headLines, randomPriority(), nullptr, nullptr)),
            merge(make(node->storage, node->start + head, node->length - head, node->newlines - headLines,
                       randomPriority(), nullptr, nullptr),
                  node->right)};
}

// The tree with its last piece grown by bytes just written after it.
NodePtr growLast(const NodePtr &node, qint64 length, qint64 newlines) {
    if (node->right)
        return with(node, node->left, growLast(node->right, length, newlines));
    return make(node->storage, node->start, node->length + length, node->newlines + newlines, node->priority, node->left,
                nullptr);
}

struct Piece {
    std::shared_ptr<Storage> storage;
    qint64 start, length, newlines;
};

// The pieces in order. False when there are more than limit.
bool collect(const NodePtr &node, size_t limit, std::vector<Piece> &into) {
    if (!node)
        return true;
    if (!collect(node->left, limit, into) || into.size() >= limit)
        return false;
    into.push_back({node->storage, node->start, node->length, node->newlines});
    return collect(node->right, limit, into);
}

// A tree of these pieces, in one pass: each is the parent of the ones beside
// it with lower priorities.
NodePtr build(const std::vector<Piece> &pieces) {
    struct Place {
        quint32 priority;
        int left = -1, right = -1;
    };
    std::vector<Place> places;
    places.reserve(pieces.size());
    std::vector<int> edge; // down the right side
    for (int i = 0; i < int(pieces.size()); ++i) {
        places.push_back({randomPriority()});
        while (!edge.empty() && places[size_t(edge.back())].priority < places.back().priority) {
            places.back().left = edge.back();
            edge.pop_back();
        }
        if (!edge.empty())
            places[size_t(edge.back())].right = i;
        edge.push_back(i);
    }
    const auto grow = [&](const auto &self, int at) -> NodePtr {
        if (at < 0)
            return nullptr;
        const Piece &piece = pieces[size_t(at)];
        const Place &place = places[size_t(at)];
        return make(piece.storage, piece.start, piece.length, piece.newlines, place.priority, self(self, place.left),
                    self(self, place.right));
    };
    return grow(grow, edge.empty() ? -1 : edge.front());
}

int depthOf(const NodePtr &node) { return node ? 1 + std::max(depthOf(node->left), depthOf(node->right)) : 0; }

bool visitRuns(const NodePtr &node, qint64 from, qint64 to, const std::function<bool(const char *, qint64)> &visit) {
    if (!node || from >= to)
        return true;
    const qint64 before = lengthOf(node->left), after = before + node->length;
    if (from < before && !visitRuns(node->left, from, std::min(to, before), visit))
        return false;
    const qint64 a = std::max(from, before), b = std::min(to, after);
    if (a < b && !visit(node->storage->data() + node->start + a - before, b - a))
        return false;
    return to <= after || visitRuns(node->right, std::max<qint64>(0, from - after), to - after, visit);
}

} // namespace

Text Text::fromStorage(std::shared_ptr<Storage> storage) {
    Text text;
    if (storage && storage->size() > 0)
        text.m_root = make(storage, 0, storage->size(), storage->newlines(0, storage->size()), randomPriority(), nullptr,
                           nullptr);
    return text;
}

qint64 Text::size() const { return lengthOf(m_root); }
qint64 Text::lineCount() const { return newlinesOf(m_root) + 1; }
int Text::depth() const { return depthOf(m_root); }

qint64 Text::lineStart(qint64 line) const {
    if (line <= 0)
        return 0;
    if (line >= lineCount())
        return size();
    qint64 wanted = line - 1, base = 0; // the newline that ends the line before
    const Node *node = m_root.get();
    for (;;) {
        const qint64 left = newlinesOf(node->left);
        if (wanted < left) {
            node = node->left.get();
        } else if (wanted < left + node->newlines) {
            return base + lengthOf(node->left) + node->storage->nthNewline(node->start, wanted - left) - node->start + 1;
        } else {
            wanted -= left + node->newlines;
            base += lengthOf(node->left) + node->length;
            node = node->right.get();
        }
    }
}

qint64 Text::lineEnd(qint64 line) const {
    if (line >= lineCount() - 1)
        return size();
    const qint64 end = lineStart(line + 1) - 1;
    return end > lineStart(line) && at(end - 1) == '\r' ? end - 1 : end;
}

qint64 Text::lineOf(qint64 pos) const {
    pos = std::clamp<qint64>(pos, 0, size());
    qint64 lines = 0;
    const Node *node = m_root.get();
    while (node) {
        const qint64 before = lengthOf(node->left);
        if (pos <= before) {
            node = node->left.get();
        } else if (pos <= before + node->length) {
            return lines + newlinesOf(node->left) + node->storage->newlines(node->start, node->start + pos - before);
        } else {
            lines += newlinesOf(node->left) + node->newlines;
            pos -= before + node->length;
            node = node->right.get();
        }
    }
    return lines;
}

char Text::at(qint64 pos) const {
    const Node *node = pos >= 0 && pos < size() ? m_root.get() : nullptr;
    while (node) {
        const qint64 before = lengthOf(node->left);
        if (pos < before) {
            node = node->left.get();
        } else if (pos < before + node->length) {
            return node->storage->data()[node->start + pos - before];
        } else {
            pos -= before + node->length;
            node = node->right.get();
        }
    }
    return '\0';
}

qint64 Text::characterStart(qint64 pos) const {
    qint64 at = pos;
    while (at > 0 && pos - at < 3 && (this->at(at) & 0xC0) == 0x80)
        --at;
    // Without a lead byte the bytes stand alone.
    return (this->at(at) & 0xC0) == 0xC0 ? at : pos;
}

QByteArray Text::read(qint64 pos, qint64 length) const {
    pos = std::clamp<qint64>(pos, 0, size());
    length = std::clamp<qint64>(length, 0, size() - pos);
    QByteArray bytes;
    bytes.reserve(length);
    forEachRun(pos, length, [&](const char *data, qint64 n) {
        bytes.append(data, n);
        return true;
    });
    return bytes;
}

bool Text::forEachRun(qint64 pos, qint64 length, const std::function<bool(const char *, qint64)> &visit) const {
    return visitRuns(m_root, pos, pos + length, visit);
}

void Text::replace(qint64 pos, qint64 length, const QByteArray &with) {
    auto [head, rest] = split(m_root, pos);
    NodePtr tail = length > 0 ? split(rest, length).second : rest;
    if (!with.isEmpty()) {
        const qint64 newlines = countIn(with.constData(), with.constData() + with.size());
        if (with.size() > AppendBlock / 4) {
            auto storage = Storage::fromBytes(with);
            head = merge(head, make(storage, 0, with.size(), newlines, randomPriority(), nullptr, nullptr));
        } else {
            if (!m_appender)
                m_appender = std::make_shared<Appender>();
            if (!m_appender->block || m_appender->used + with.size() > AppendBlock)
                *m_appender = {Storage::writable(AppendBlock), 0};
            // Older versions never look past what they were given, so writing
            // after it is safe while other threads read them.
            const auto &block = m_appender->block;
            const qint64 start = m_appender->used;
            memcpy(const_cast<char *>(block->m_data) + start, with.constData(), size_t(with.size()));
            m_appender->used += with.size();
            const Node *last = head.get();
            while (last && last->right)
                last = last->right.get();
            if (last && last->storage == block && last->start + last->length == start)
                head = growLast(head, with.size(), newlines);
            else
                head = merge(head, make(block, start, with.size(), newlines, randomPriority(), nullptr, nullptr));
        }
    }
    m_root = merge(head, tail);
}

void Text::replace(const std::vector<Edit> &edits) {
    // Many edits at once go into a new tree of the pieces that are left, unless
    // the text has so many more pieces that looking at them all takes longer.
    std::vector<Piece> old;
    if (edits.size() < 64 || !collect(m_root, edits.size() * 32, old)) {
        for (auto it = edits.rbegin(); it != edits.rend(); ++it)
            replace(it->pos, it->removed, it->inserted);
        return;
    }
    QByteArray bytes;
    for (const Edit &edit : edits)
        bytes += edit.inserted;
    const auto inserted = bytes.isEmpty() ? nullptr : Storage::fromBytes(bytes);

    std::vector<Piece> pieces;
    pieces.reserve(old.size() + 2 * edits.size());
    const auto add = [&](const std::shared_ptr<Storage> &storage, qint64 start, qint64 length, qint64 newlines) {
        if (!pieces.empty() && pieces.back().storage == storage && pieces.back().start + pieces.back().length == start) {
            pieces.back().length += length;
            pieces.back().newlines += newlines;
        } else {
            pieces.push_back({storage, start, length, newlines});
        }
    };
    size_t at = 0;
    qint64 offset = 0; // into the piece at `at`
    const auto pass = [&](qint64 length, bool keep) {
        while (length > 0 && at < old.size()) {
            const Piece &piece = old[at];
            const qint64 step = std::min(length, piece.length - offset), start = piece.start + offset;
            if (keep)
                add(piece.storage, start, step,
                    step == piece.length ? piece.newlines : piece.storage->newlines(start, start + step));
            length -= step;
            offset += step;
            if (offset == piece.length) {
                ++at;
                offset = 0;
            }
        }
    };
    qint64 pos = 0, used = 0;
    for (const Edit &edit : edits) {
        pass(edit.pos - pos, true);
        pass(edit.removed, false);
        pos = edit.pos + edit.removed;
        if (const qint64 length = edit.inserted.size(); length > 0) {
            add(inserted, used, length, inserted->newlines(used, used + length));
            used += length;
        }
    }
    pass(size() - pos, true);

    // Typing at many places leaves crumbs beside each other. Copied together
    // they stay as few as the places are, however long that goes on.
    constexpr qint64 Crumb = 128;
    std::vector<Piece> joined;
    joined.reserve(pieces.size());
    QByteArray copied;
    for (size_t i = 0; i < pieces.size();) {
        size_t end = i;
        while (end < pieces.size() && pieces[end].length <= Crumb)
            ++end;
        if (end - i < 2) {
            joined.push_back(pieces[i++]);
            continue;
        }
        Piece whole{nullptr, copied.size(), 0, 0};
        for (; i < end; ++i) {
            copied.append(pieces[i].storage->data() + pieces[i].start, pieces[i].length);
            whole.length += pieces[i].length;
            whole.newlines += pieces[i].newlines;
        }
        joined.push_back(whole);
    }
    if (!copied.isEmpty()) {
        const auto storage = Storage::fromBytes(copied);
        for (Piece &piece : joined)
            if (!piece.storage)
                piece.storage = storage;
    }
    m_root = build(joined);
}
