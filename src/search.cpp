#include "search.h"

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include <functional>
#include <memory>

namespace {

constexpr qint64 WholeText = 64 * 1024 * 1024;
constexpr qint64 Window = 16 * 1024 * 1024;

struct CodeDeleter {
    void operator()(pcre2_code *code) const { pcre2_code_free(code); }
};
struct DataDeleter {
    void operator()(pcre2_match_data *data) const { pcre2_match_data_free(data); }
};
using Code = std::unique_ptr<pcre2_code, CodeDeleter>;

Code compile(const SearchQuery &query, QString *error) {
    QByteArray pattern = query.pattern.toUtf8();
    if (!query.regex) {
        pattern.replace("\\E", "\\E\\\\E\\Q");
        pattern = "\\Q" + pattern + "\\E";
    }
    if (query.wholeWord)
        pattern = "\\b(?:" + pattern + ")\\b";
    uint32_t options = PCRE2_UTF | PCRE2_UCP | PCRE2_MULTILINE | PCRE2_MATCH_INVALID_UTF;
    if (!query.caseSensitive)
        options |= PCRE2_CASELESS;
    auto *context = pcre2_compile_context_create(nullptr);
    pcre2_set_newline(context, PCRE2_NEWLINE_ANYCRLF);
    int code = 0;
    PCRE2_SIZE offset = 0;
    Code compiled(pcre2_compile(reinterpret_cast<PCRE2_SPTR>(pattern.constData()), size_t(pattern.size()), options, &code,
                                &offset, context));
    pcre2_compile_context_free(context);
    if (!compiled) {
        char message[256];
        pcre2_get_error_message(code, reinterpret_cast<PCRE2_UCHAR *>(message), sizeof message);
        *error = QString::fromUtf8(message);
        return nullptr;
    }
    pcre2_jit_compile(compiled.get(), PCRE2_JIT_COMPLETE);
    return compiled;
}

using Visit = std::function<bool(qint64 base, const QByteArray &subject, const PCRE2_SIZE *groups, int count)>;

void eachMatch(const Text &text, qint64 from, const pcre2_code *code, const std::atomic<bool> *cancel, QString *error,
               const Visit &visit) {
    std::unique_ptr<pcre2_match_data, DataDeleter> data(pcre2_match_data_create_from_pattern(code, nullptr));
    const qint64 size = text.size();
    qint64 base = 0;
    do {
        qint64 end = size;
        if (size > WholeText && base + Window < size) {
            end = text.lineStart(text.lineOf(base + Window));
            if (end <= base) { // one enormous line
                end = base + Window;
                while (end > base && (text.at(end) & 0xC0) == 0x80)
                    --end;
                if (end == base) // not UTF-8, so there is no character to keep whole
                    end = base + Window;
            }
        }
        if (end <= from && end < size) {
            base = end;
            continue;
        }
        const QByteArray subject = text.read(base, end - base);
        PCRE2_SIZE at = PCRE2_SIZE(std::max<qint64>(0, from - base));
        uint32_t options = 0;
        for (;;) {
            if (cancel && cancel->load(std::memory_order_relaxed))
                return;
            const int count = pcre2_match(code, reinterpret_cast<PCRE2_SPTR>(subject.constData()), size_t(subject.size()),
                                          at, options, data.get(), nullptr);
            if (count < 0 && count != PCRE2_ERROR_NOMATCH) {
                char message[256];
                pcre2_get_error_message(count, reinterpret_cast<PCRE2_UCHAR *>(message), sizeof message);
                *error = QString::fromUtf8(message);
                return;
            }
            if (count == PCRE2_ERROR_NOMATCH) {
                if (options == 0 || at >= size_t(subject.size()))
                    break;
                // Nothing but an empty match here: step over one character.
                // \r\n is one: between its halves $ and ^ would match again.
                const bool crlf = subject[qsizetype(at)] == '\r' && at + 1 < size_t(subject.size()) && subject[qsizetype(at) + 1] == '\n';
                at += crlf ? 2 : 1;
                while (at < size_t(subject.size()) && (subject[qsizetype(at)] & 0xC0) == 0x80)
                    ++at;
                options = 0;
                continue;
            }
            const PCRE2_SIZE *groups = pcre2_get_ovector_pointer(data.get());
            // \K in a lookahead can end a match before it starts.
            if (groups[1] < groups[0])
                break;
            if (!visit(base, subject, groups, count))
                return;
            options = groups[0] == groups[1] ? PCRE2_NOTEMPTY_ATSTART | PCRE2_ANCHORED : 0;
            at = groups[1];
        }
        base = end;
    } while (base < size);
}

// Asked about matches from the first to the last.
class Within {
public:
    explicit Within(const std::vector<Range> *ranges) : m_ranges(ranges) {}
    bool has(qint64 from, qint64 to) {
        while (!over() && m_ranges && (*m_ranges)[m_next].to() < to)
            ++m_next;
        return !over() && (!m_ranges || (*m_ranges)[m_next].from() <= from);
    }
    bool over() const { return m_ranges && m_next >= m_ranges->size(); }

private:
    const std::vector<Range> *m_ranges;
    size_t m_next = 0;
};

QByteArray expand(const QByteArray &replacement, const QByteArray &newline, const QByteArray &subject,
                  const PCRE2_SIZE *groups, int count) {
    QByteArray out;
    for (qsizetype i = 0; i < replacement.size(); ++i) {
        const char c = replacement[i];
        const char next = i + 1 < replacement.size() ? replacement[i + 1] : '\0';
        if (c == '\\' && next) {
            ++i;
            if (next == 'n')
                out += newline;
            else if (next == 't')
                out += '\t';
            else if (next == '\\' || next == '$')
                out += next;
            else
                out += QByteArray(1, c) + next;
        } else if (c == '$' && (isdigit(uchar(next)) || next == '{')) {
            qsizetype j = i + (next == '{' ? 2 : 1);
            const qsizetype start = j;
            int group = 0;
            while (j < replacement.size() && isdigit(uchar(replacement[j])) && j - start < 2)
                group = group * 10 + replacement[j++] - '0';
            if (j == start || (next == '{' && (j >= replacement.size() || replacement[j] != '}'))) {
                out += c;
                continue;
            }
            if (group < count && groups[2 * group] != PCRE2_UNSET)
                out += subject.mid(qsizetype(groups[2 * group]), qsizetype(groups[2 * group + 1] - groups[2 * group]));
            i = next == '{' ? j : j - 1;
        } else {
            out += c;
        }
    }
    return out;
}

} // namespace

SearchResult searchText(const Text &text, const SearchQuery &query, qint64 limit, const std::atomic<bool> *cancel,
                        qint64 from, const std::vector<Range> *within) {
    SearchResult result;
    if (query.pattern.isEmpty() || (within && within->empty()))
        return result;
    const Code code = compile(query, &result.error);
    if (!code)
        return result;
    Within limits(within);
    if (within)
        from = std::max(from, text.lineStart(text.lineOf(within->front().from())));
    eachMatch(text, from, code.get(), cancel, &result.error, [&](qint64 base, const QByteArray &, const PCRE2_SIZE *groups, int) {
        if (!limits.has(base + qint64(groups[0]), base + qint64(groups[1])))
            return !limits.over();
        if (qint64(result.matches.size()) >= limit) {
            result.truncated = true;
            return false;
        }
        result.matches.push_back({base + qint64(groups[0]), qint64(groups[1] - groups[0])});
        return true;
    });
    return result;
}

std::vector<Edit> replaceEdits(const Text &text, const SearchQuery &query, const QString &replacement,
                               const QByteArray &newline, qint64 from, qint64 to, QString *error,
                               const std::atomic<bool> *cancel, const std::vector<Range> *within) {
    std::vector<Edit> edits;
    const Code code = query.pattern.isEmpty() ? nullptr : compile(query, error);
    if (!code)
        return edits;
    if (within && !within->empty()) // from where searchText() starts, to find the same
        from = std::max(from, text.lineStart(text.lineOf(within->front().from())));
    const QByteArray with = replacement.toUtf8();
    Within limits(within);
    eachMatch(text, from, code.get(), cancel, error, [&](qint64 base, const QByteArray &subject, const PCRE2_SIZE *groups, int count) {
        const qint64 pos = base + qint64(groups[0]), length = qint64(groups[1] - groups[0]);
        if (pos + length > to)
            return false;
        if (!limits.has(pos, pos + length))
            return !limits.over();
        edits.push_back({pos, length, query.regex ? expand(with, newline, subject, groups, count) : with});
        return true;
    });
    if (!error->isEmpty()) // all of them or none
        edits.clear();
    return edits;
}
