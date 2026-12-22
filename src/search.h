#pragma once

#include <atomic>
#include <vector>

#include "document.h"

struct SearchQuery {
    QString pattern;
    bool regex = false;
    bool caseSensitive = false;
    bool wholeWord = false;
};

struct Match {
    qint64 pos, length;
};

struct SearchResult {
    std::vector<Match> matches;
    bool truncated = false; // stopped at the limit
    QString error;
};

// Both only read the text they are given, so they run on any thread. In a
// text over 64 MB a match can't span the 16 MB windows it is searched in,
// which end at line ends. Given ranges to stay within, which are in order, a
// match has to fit in one of them.
SearchResult searchText(const Text &text, const SearchQuery &query, qint64 limit, const std::atomic<bool> *cancel = nullptr,
                        qint64 from = 0, const std::vector<Range> *within = nullptr);
// The edits that replace every match in [from, to), looking from `from` on
// but seeing the text around it. In a regex, $1 or ${1} is
// a group, $0 the match, and \n, \t, \\ and \$ what they say.
std::vector<Edit> replaceEdits(const Text &text, const SearchQuery &query, const QString &replacement,
                               const QByteArray &newline, qint64 from, qint64 to, QString *error,
                               const std::atomic<bool> *cancel = nullptr, const std::vector<Range> *within = nullptr);
