#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QMap>
#include <QString>
#include <map>
#include <memory>
#include <vector>

struct re_pattern_buffer;

// A stretch of a line, in bytes, and the scopes it is in.
struct ScopedSpan {
    int from, to;
    int scopes;
};

// Splits lines into scopes with a TextMate grammar, the way TextMate and
// VS Code do. What a line leaves open is a state, a small number; the same
// state always has the same number, so two of them compare as numbers do.
//
// Not for use from more than one thread: the compiled patterns remember where
// they last matched.
class Tokenizer {
public:
    // Grammars by scope name: where each one's JSON is.
    using Sources = QMap<QString, QString>;

    // inject lists the grammars that add their patterns to this one's.
    Tokenizer(const Sources &sources, const QString &scope, const QStringList &inject = {});
    ~Tokenizer();

    bool valid() const { return m_root >= 0; }
    static constexpr int Start = 0; // the state before the first line

    // line has no line ending. Returns the state after it.
    int tokenize(int state, const QByteArray &line, bool firstLine, std::vector<ScopedSpan> *spans);
    // From the outermost scope in.
    QList<QByteArray> scopeNames(int scopes) const;
    int parentScopes(int scopes) const { return m_scopes[size_t(scopes)].parent; }
    const QByteArray &scopeName(int scopes) const { return m_scopes[size_t(scopes)].name; }
    size_t scopeCount() const { return m_scopes.size(); }

private:
    struct Regex {
        QByteArray source;
        re_pattern_buffer *compiled = nullptr;
        bool tried = false;
        bool anchored = false; // \A or \G: where it is asked matters
        // The last search, good for the rest of the same pass over a line.
        quint64 pass = 0;
        int searched = 0;
        std::vector<int> regions; // start and end of each group; empty: none
        ~Regex();
    };
    struct Capture {
        QByteArray name, content;
        int patterns = -1; // the rule to go through the captured text with
    };
    struct Rule {
        enum Kind { Group, Match, BeginEnd, BeginWhile } kind = Group;
        int grammar = 0;
        QByteArray name, content;
        std::shared_ptr<Regex> begin; // or the match
        QByteArray end;               // or the while
        bool endRefers = false;       // to groups of begin
        bool endLast = false;
        QMap<int, Capture> beginCaptures, endCaptures;
        std::vector<int> patterns;
        QString include; // resolved when first needed
        bool flat = false;
        std::vector<int> candidates; // patterns with every group opened up
    };
    struct Grammar {
        QString scope;
        int root = -1;
        QHash<QString, int> repository;
    };
    struct Scope {
        int parent;
        QByteArray name;
    };
    struct Injection {
        QList<QList<QByteArray>> selectors; // any of them; "-x" must not match
        bool left = false;
        int rule = -1;
    };
    struct Frame {
        int rule = -1;
        int end = -1; // the end pattern, in m_ends
        int nameScopes = 0, contentScopes = 0;
        bool capturedEnd = false; // what began it reached the end of the line
        int entered = -1, anchor = -1;
    };
    struct StateNode {
        int parent, rule, end, nameScopes, contentScopes;
        bool capturedEnd;
        auto operator<=>(const StateNode &) const = default;
    };
    struct Found {
        int rule = -1; // -1 for the end of the current one
        Regex *regex = nullptr;
        std::vector<int> regions;
    };
    struct Pass; // one line, or the part of one a capture covers

    int load(const QString &scope);
    int compile(const QJsonObject &json, int grammar, QHash<QString, int> *names);
    int rootOf(QString include, int grammar);
    const std::vector<int> &candidates(int rule);
    void flatten(int rule, std::vector<int> &into, std::vector<char> &seen);
    QMap<int, Capture> captures(const QJsonValue &json, int grammar);
    Regex *endRegex(int end);
    int endId(const QByteArray &source);
    int pushScopes(int parent, const QByteArray &names);
    bool selects(const Injection &injection, int scopes);

    bool search(Regex *regex, const Pass &pass, int from, bool first, bool atAnchor);
    void better(Regex *regex, int rule, const Pass &pass, int from, bool first, bool atAnchor, Found *best);
    bool find(const Pass &pass, const std::vector<Frame> &stack, int from, bool first, int anchor, Found *found);
    void run(Pass &pass, std::vector<Frame> &stack, int from, bool first, bool checkWhile);
    void capture(Pass &pass, const std::vector<Frame> &stack, const QMap<int, Capture> &captures,
                 const std::vector<int> &regions, bool first);
    void produce(Pass &pass, int scopes, int to);

    Sources m_sources;
    std::vector<Grammar> m_grammars;
    QHash<QString, int> m_loaded;
    std::vector<Rule> m_rules;
    std::vector<Injection> m_injections;
    std::map<std::pair<int, size_t>, bool> m_selected;
    std::vector<Scope> m_scopes;
    std::map<std::pair<int, QByteArray>, int> m_scopeIds;
    std::vector<std::unique_ptr<Regex>> m_ends;
    QHash<QByteArray, int> m_endIds;
    std::vector<StateNode> m_states;
    std::map<StateNode, int> m_stateIds;
    int m_root = -1;
    quint64 m_passes = 0;
    int m_depth = 0, m_nested = 0; // how deep in captures, and how many on this line
};
