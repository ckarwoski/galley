#include "grammar.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QStringList>
#include <algorithm>
#include <oniguruma.h>

struct Tokenizer::Pass {
    QByteArray line; // with its \n
    int length;      // how much of it to look at
    quint64 number;
    std::vector<ScopedSpan> *spans;
    int *produced;
};

namespace {

// $1, ${1:/downcase} and the like in a scope name stand for what was matched.
QByteArray expandName(const QByteArray &name, const QByteArray &line, const std::vector<int> &regions) {
    if (!name.contains('$'))
        return name;
    QByteArray out;
    for (int i = 0; i < name.size(); ++i) {
        if (name[i] != '$' || i + 1 >= name.size()) {
            out += name[i];
            continue;
        }
        int at = i + 1;
        const bool braces = name[at] == '{';
        if (braces)
            ++at;
        int group = 0;
        const int digits = at;
        while (at < name.size() && isdigit(uchar(name[at])))
            group = group * 10 + name[at++] - '0';
        if (at == digits) {
            out += name[i];
            continue;
        }
        QByteArray command;
        if (braces) {
            const int close = int(name.indexOf('}', at));
            if (close < 0)
                break;
            command = name.mid(at, close - at);
            at = close + 1;
        }
        QByteArray text;
        if (size_t(2 * group + 1) < regions.size() && regions[size_t(2 * group)] >= 0)
            text = line.mid(regions[size_t(2 * group)], regions[size_t(2 * group + 1)] - regions[size_t(2 * group)]).trimmed();
        while (text.startsWith('.'))
            text.remove(0, 1);
        if (command == ":/downcase")
            text = text.toLower();
        else if (command == ":/upcase")
            text = text.toUpper();
        out += text;
        i = at - 1;
    }
    return out;
}

bool refersBack(const QByteArray &source) {
    for (int i = 0; i + 1 < source.size(); ++i)
        if (source[i] == '\\') {
            if (isdigit(uchar(source[i + 1])))
                return true;
            ++i;
        }
    return false;
}

// \z is the end of the whole text, and what is matched is always one line of it:
// as in other editors, a rule that ends there goes on.
QByteArray withoutTextEnd(const QByteArray &source) {
    QByteArray out;
    for (int i = 0; i < source.size(); ++i) {
        if (source[i] == '\\' && i + 1 < source.size()) {
            const char next = source[++i];
            out += next == 'z' ? QByteArray("(?!)") : QByteArray("\\") + next;
        } else {
            out += source[i];
        }
    }
    return out;
}

// An end pattern with \1 replaced by what group 1 of the begin matched.
QByteArray fillBack(const QByteArray &source, const QByteArray &line, const std::vector<int> &regions) {
    QByteArray out;
    for (int i = 0; i < source.size(); ++i) {
        if (source[i] != '\\' || i + 1 >= source.size()) {
            out += source[i];
            continue;
        }
        if (!isdigit(uchar(source[i + 1]))) {
            out += source[i];
            out += source[++i];
            continue;
        }
        size_t group = 0;
        while (i + 1 < source.size() && isdigit(uchar(source[i + 1])))
            group = group * 10 + size_t(source[++i] - '0');
        if (2 * group + 1 < regions.size() && regions[2 * group] >= 0)
            for (const char c : line.mid(regions[2 * group], regions[2 * group + 1] - regions[2 * group])) {
                if (c && strchr("-\\{}*+?|^$.,[]()# \t\n", c))
                    out += '\\';
                out += c;
            }
    }
    return out;
}

bool scopeMatches(const QByteArray &scope, const QByteArray &selector) {
    return scope.startsWith(selector) && (scope.size() == selector.size() || scope[selector.size()] == '.');
}

} // namespace

Tokenizer::Regex::~Regex() {
    if (compiled)
        onig_free(compiled);
}

Tokenizer::Tokenizer(const Sources &sources, const QString &scope, const QStringList &inject) : m_sources(sources) {
    static const bool ready = [] {
        OnigEncoding utf8 = ONIG_ENCODING_UTF8;
        onig_initialize(&utf8, 1);
        // A pattern that explodes on some odd line is given up on, not waited for.
        onig_set_retry_limit_in_match(100000);
        onig_set_retry_limit_in_search(400000);
        return true;
    }();
    Q_UNUSED(ready);
    m_scopes.push_back({-1, {}});
    const int grammar = load(scope);
    if (grammar < 0)
        return;
    m_root = m_grammars[size_t(grammar)].root;
    m_states.push_back({-1, m_root, -1, 0, 0, false});
    const int base = pushScopes(0, m_rules[size_t(m_root)].name);
    m_states[0].nameScopes = m_states[0].contentScopes = base;
    m_stateIds[m_states[0]] = Start;

    const auto addInjection = [&](QString selector, int rule) {
        Injection injection;
        injection.rule = rule;
        for (QString part : selector.split(',')) {
            part = part.trimmed();
            if (part.startsWith("L:") || part.startsWith("R:")) {
                injection.left = injection.left || part.startsWith("L:");
                part = part.mid(2);
            }
            QList<QByteArray> words;
            bool negate = false;
            for (const QString &word : part.split(' ', Qt::SkipEmptyParts)) {
                if (word == "-") {
                    negate = true;
                    continue;
                }
                words << (negate ? "-" : "") + word.toUtf8();
                negate = false;
            }
            injection.selectors << words;
        }
        m_injections.push_back(injection);
    };
    for (const QString &name : inject) {
        const int at = load(name);
        if (at < 0)
            continue;
        QFile file(m_sources.value(name));
        if (file.open(QIODevice::ReadOnly))
            addInjection(QJsonDocument::fromJson(file.readAll()).object().value("injectionSelector").toString(),
                         m_grammars[size_t(at)].root);
    }
    QFile file(m_sources.value(scope));
    if (file.open(QIODevice::ReadOnly)) {
        const QJsonObject own = QJsonDocument::fromJson(file.readAll()).object().value("injections").toObject();
        for (auto it = own.begin(); it != own.end(); ++it)
            addInjection(it.key(), compile(it.value().toObject(), grammar, nullptr));
    }
}

Tokenizer::~Tokenizer() = default;

// --- Reading grammars ---

int Tokenizer::load(const QString &scope) {
    if (const auto known = m_loaded.constFind(scope); known != m_loaded.constEnd())
        return *known;
    m_loaded[scope] = -1;
    QFile file(m_sources.value(scope));
    if (!m_sources.contains(scope) || !file.open(QIODevice::ReadOnly))
        return -1;
    const QJsonObject json = QJsonDocument::fromJson(file.readAll()).object();
    if (!json.contains("patterns"))
        return -1;
    const int grammar = int(m_grammars.size());
    m_loaded[scope] = grammar;
    m_grammars.push_back({scope, -1, {}});

    // Every name first: the patterns refer to each other in circles.
    QHash<QString, int> names;
    const QJsonObject repository = json.value("repository").toObject();
    for (auto it = repository.begin(); it != repository.end(); ++it) {
        names[it.key()] = int(m_rules.size());
        m_rules.emplace_back();
    }
    m_grammars[size_t(grammar)].repository = names;
    for (auto it = repository.begin(); it != repository.end(); ++it) {
        const int made = compile(it.value().toObject(), grammar, &names);
        m_rules[size_t(names[it.key()])] = m_rules[size_t(made)];
    }
    QJsonObject top{{"patterns", json.value("patterns")}, {"name", scope}};
    const int root = compile(top, grammar, &names);
    m_grammars[size_t(grammar)].root = root;
    return grammar;
}

QMap<int, Tokenizer::Capture> Tokenizer::captures(const QJsonValue &json, int grammar) {
    QMap<int, Capture> out;
    const QJsonObject object = json.toObject();
    for (auto it = object.begin(); it != object.end(); ++it) {
        bool number = false;
        const int group = it.key().toInt(&number);
        if (!number)
            continue;
        const QJsonObject from = it.value().toObject();
        Capture capture;
        capture.name = from.value("name").toString().toUtf8();
        capture.content = from.value("contentName").toString().toUtf8();
        if (from.contains("patterns"))
            capture.patterns = compile({{"patterns", from.value("patterns")}}, grammar, nullptr);
        out[group] = capture;
    }
    return out;
}

int Tokenizer::compile(const QJsonObject &json, int grammar, QHash<QString, int> *names) {
    Rule rule;
    rule.grammar = grammar;
    rule.name = json.value("name").toString().toUtf8();
    rule.content = json.value("contentName").toString().toUtf8();
    const auto regex = [](const QJsonValue &source) {
        auto made = std::make_shared<Regex>();
        made->source = source.toString().toUtf8();
        made->anchored = made->source.contains("\\G") || made->source.contains("\\A");
        return made;
    };
    // A rule may bring names of its own.
    if (json.contains("repository") && names) {
        const QJsonObject own = json.value("repository").toObject();
        for (auto it = own.begin(); it != own.end(); ++it)
            if (!m_grammars[size_t(grammar)].repository.contains(it.key())) {
                const int id = compile(it.value().toObject(), grammar, nullptr);
                m_grammars[size_t(grammar)].repository[it.key()] = id;
            }
    }
    if (json.contains("include")) {
        rule.include = json.value("include").toString();
    } else if (json.contains("match")) {
        rule.kind = Rule::Match;
        rule.begin = regex(json.value("match"));
        rule.beginCaptures = captures(json.value("captures"), grammar);
    } else if (json.contains("begin")) {
        const bool loops = json.contains("while");
        rule.kind = loops ? Rule::BeginWhile : Rule::BeginEnd;
        rule.begin = regex(json.value("begin"));
        rule.end = json.value(loops ? "while" : "end").toString().toUtf8();
        rule.endRefers = refersBack(rule.end);
        rule.endLast = json.value("applyEndPatternLast").toVariant().toBool();
        const QJsonValue both = json.value("captures");
        rule.beginCaptures = captures(json.contains("beginCaptures") ? json.value("beginCaptures") : both, grammar);
        const QString endKey = loops ? "whileCaptures" : "endCaptures";
        rule.endCaptures = captures(json.contains(endKey) ? json.value(endKey) : both, grammar);
    }
    for (const QJsonValue &pattern : json.value("patterns").toArray())
        rule.patterns.push_back(compile(pattern.toObject(), grammar, nullptr));
    m_rules.push_back(std::move(rule));
    return int(m_rules.size()) - 1;
}

// The name comes by value: loading a grammar moves the rules it is kept in.
int Tokenizer::rootOf(QString include, int grammar) {
    if (include == "$self")
        return m_grammars[size_t(grammar)].root;
    if (include == "$base")
        return m_root;
    if (include.startsWith('#'))
        return m_grammars[size_t(grammar)].repository.value(include.mid(1), -1);
    const qsizetype hash = include.indexOf('#');
    const int other = load(hash < 0 ? include : include.left(hash));
    if (other < 0) // a language we have no grammar for stays plain
        return -1;
    return hash < 0 ? m_grammars[size_t(other)].root : m_grammars[size_t(other)].repository.value(include.mid(hash + 1), -1);
}

void Tokenizer::flatten(int rule, std::vector<int> &into, std::vector<char> &seen) {
    if (rule < 0)
        return;
    if (seen.size() < m_rules.size())
        seen.resize(m_rules.size());
    if (seen[size_t(rule)])
        return;
    seen[size_t(rule)] = 1;
    if (!m_rules[size_t(rule)].include.isEmpty())
        // Looking up an include can load a grammar and move the rules.
        return flatten(rootOf(m_rules[size_t(rule)].include, m_rules[size_t(rule)].grammar), into, seen);
    if (m_rules[size_t(rule)].kind != Rule::Group) {
        into.push_back(rule);
        return;
    }
    const std::vector<int> patterns = m_rules[size_t(rule)].patterns;
    for (const int pattern : patterns)
        flatten(pattern, into, seen);
}

const std::vector<int> &Tokenizer::candidates(int rule) {
    if (!m_rules[size_t(rule)].flat) {
        std::vector<int> found;
        std::vector<char> seen;
        const std::vector<int> patterns = m_rules[size_t(rule)].patterns;
        if (!m_rules[size_t(rule)].include.isEmpty())
            flatten(rule, found, seen);
        for (const int pattern : patterns)
            flatten(pattern, found, seen);
        m_rules[size_t(rule)].candidates = std::move(found);
        m_rules[size_t(rule)].flat = true;
    }
    return m_rules[size_t(rule)].candidates;
}

// --- Scopes ---

int Tokenizer::pushScopes(int parent, const QByteArray &names) {
    if (names.isEmpty())
        return parent;
    for (const QByteArray &name : names.split(' ')) {
        if (name.isEmpty())
            continue;
        const auto [it, added] = m_scopeIds.try_emplace({parent, name}, int(m_scopes.size()));
        if (added)
            m_scopes.push_back({parent, name});
        parent = it->second;
    }
    return parent;
}

QList<QByteArray> Tokenizer::scopeNames(int scopes) const {
    QList<QByteArray> names;
    for (; scopes > 0; scopes = m_scopes[size_t(scopes)].parent)
        names.prepend(m_scopes[size_t(scopes)].name);
    return names;
}

bool Tokenizer::selects(const Injection &injection, int scopes) {
    const auto key = std::pair{scopes, size_t(&injection - m_injections.data())};
    if (const auto known = m_selected.find(key); known != m_selected.end())
        return known->second;
    const QList<QByteArray> names = scopeNames(scopes);
    const bool selected = std::any_of(injection.selectors.begin(), injection.selectors.end(), [&](const QList<QByteArray> &words) {
        qsizetype at = 0;
        for (const QByteArray &word : words) {
            if (word.startsWith('-')) {
                const QByteArray not_ = word.mid(1);
                if (std::any_of(names.begin(), names.end(), [&](const QByteArray &name) { return scopeMatches(name, not_); }))
                    return false;
                continue;
            }
            while (at < names.size() && !scopeMatches(names[at], word))
                ++at;
            if (at++ >= names.size())
                return false;
        }
        return !words.isEmpty();
    });
    m_selected[key] = selected;
    return selected;
}

int Tokenizer::endId(const QByteArray &source) {
    if (const auto known = m_endIds.constFind(source); known != m_endIds.constEnd())
        return *known;
    auto regex = std::make_unique<Regex>();
    regex->source = source;
    regex->anchored = source.contains("\\G") || source.contains("\\A");
    m_ends.push_back(std::move(regex));
    return m_endIds[source] = int(m_ends.size()) - 1;
}

Tokenizer::Regex *Tokenizer::endRegex(int end) { return m_ends[size_t(end)].get(); }

// --- Matching ---

bool Tokenizer::search(Regex *regex, const Pass &pass, int from, bool first, bool atAnchor) {
    if (!regex->tried) {
        regex->tried = true;
        const QByteArray pattern = withoutTextEnd(regex->source);
        const auto *source = reinterpret_cast<const OnigUChar *>(pattern.constData());
        OnigErrorInfo error;
        if (onig_new(&regex->compiled, source, source + pattern.size(), ONIG_OPTION_CAPTURE_GROUP, ONIG_ENCODING_UTF8,
                     ONIG_SYNTAX_DEFAULT, &error)
            != ONIG_NORMAL)
            regex->compiled = nullptr;
    }
    if (!regex->compiled)
        return false;
    if (!regex->anchored && regex->pass == pass.number && regex->searched <= from
        && (regex->regions.empty() || regex->regions[0] >= from))
        return !regex->regions.empty();

    static OnigRegion *region = onig_region_new();
    const auto *text = reinterpret_cast<const OnigUChar *>(pass.line.constData());
    OnigOptionType options = ONIG_OPTION_NONE;
    if (!first)
        options |= ONIG_OPTION_NOT_BEGIN_STRING;
    if (!atAnchor)
        options |= ONIG_OPTION_NOT_BEGIN_POSITION;
    const int at = int(onig_search(regex->compiled, text, text + pass.length, text + from, text + pass.length, region, options));
    regex->pass = pass.number;
    regex->searched = from;
    regex->regions.clear();
    if (at < 0)
        return false;
    for (int i = 0; i < region->num_regs; ++i) {
        regex->regions.push_back(region->beg[i]);
        regex->regions.push_back(region->end[i]);
    }
    return true;
}

// Keeps the match that starts first, and of those the one asked for first.
void Tokenizer::better(Regex *regex, int rule, const Pass &pass, int from, bool first, bool atAnchor, Found *best) {
    if (best->regex && best->regions[0] <= from)
        return;
    if (search(regex, pass, from, first, atAnchor) && (!best->regex || regex->regions[0] < best->regions[0]))
        *best = {rule, regex, regex->regions};
}

bool Tokenizer::find(const Pass &pass, const std::vector<Frame> &stack, int from, bool first, int anchor, Found *found) {
    const Frame &top = stack.back();
    const bool atAnchor = anchor == from;
    const std::vector<int> patterns = candidates(top.rule);
    const bool ends = m_rules[size_t(top.rule)].kind == Rule::BeginEnd && top.end >= 0;
    const bool endLast = m_rules[size_t(top.rule)].endLast;
    if (ends && !endLast)
        better(endRegex(top.end), -1, pass, from, first, atAnchor, found);
    for (const int rule : patterns)
        better(m_rules[size_t(rule)].begin.get(), rule, pass, from, first, atAnchor, found);
    if (ends && endLast)
        better(endRegex(top.end), -1, pass, from, first, atAnchor, found);

    Found injected;
    bool left = false;
    for (const bool side : {true, false})
        for (const Injection &injection : m_injections) {
            if (injection.left != side || !selects(injection, top.contentScopes))
                continue;
            Found own;
            const std::vector<int> rules = candidates(injection.rule);
            for (const int rule : rules)
                better(m_rules[size_t(rule)].begin.get(), rule, pass, from, first, atAnchor, &own);
            if (own.regex && (!injected.regex || own.regions[0] < injected.regions[0])) {
                injected = own;
                left = side;
            }
        }
    if (injected.regex
        && (!found->regex || injected.regions[0] < found->regions[0] || (left && injected.regions[0] == found->regions[0])))
        *found = injected;
    return found->regex != nullptr;
}

void Tokenizer::produce(Pass &pass, int scopes, int to) {
    to = std::min(to, int(pass.line.size()) - 1); // never the line ending
    if (to <= *pass.produced)
        return;
    if (pass.spans) {
        if (!pass.spans->empty() && pass.spans->back().scopes == scopes && pass.spans->back().to == *pass.produced)
            pass.spans->back().to = to;
        else
            pass.spans->push_back({*pass.produced, to, scopes});
    }
    *pass.produced = to;
}

void Tokenizer::capture(Pass &pass, const std::vector<Frame> &stack, const QMap<int, Capture> &captures,
                        const std::vector<int> &regions, bool first) {
    if (captures.isEmpty())
        return;
    const int most = regions[1];
    std::vector<std::pair<int, int>> open; // scopes, and where they end
    for (auto it = captures.begin(); it != captures.end(); ++it) {
        const size_t group = size_t(it.key());
        if (2 * group + 1 >= regions.size())
            continue;
        const int from = regions[2 * group], to = std::min(regions[2 * group + 1], pass.length);
        if (from < 0 || from >= to)
            continue;
        if (from > most)
            break;
        while (!open.empty() && open.back().second <= from) {
            produce(pass, open.back().first, open.back().second);
            open.pop_back();
        }
        const int around = open.empty() ? stack.back().contentScopes : open.back().first;
        produce(pass, around, from);
        const int named = pushScopes(around, expandName(it->name, pass.line, regions));
        if (it->patterns >= 0) {
            // The captured text goes through patterns of its own. Those can
            // capture in turn, but not for ever, nor in ever more places.
            if (m_depth < 20 && m_nested < 20000) {
                ++m_depth;
                ++m_nested;
                std::vector<Frame> inner = stack;
                Frame frame;
                frame.rule = it->patterns;
                frame.nameScopes = named;
                frame.contentScopes = pushScopes(named, expandName(it->content, pass.line, regions));
                frame.entered = from;
                inner.push_back(frame);
                Pass part{pass.line, to, ++m_passes, pass.spans, pass.produced};
                run(part, inner, from, first && from == 0, false);
                --m_depth;
            }
            continue;
        }
        if (named != around)
            open.push_back({named, to});
    }
    while (!open.empty()) {
        produce(pass, open.back().first, open.back().second);
        open.pop_back();
    }
}

void Tokenizer::run(Pass &pass, std::vector<Frame> &stack, int from, bool first, bool checkWhile) {
    int anchor = -1;
    if (checkWhile) {
        anchor = stack.back().capturedEnd ? 0 : -1;
        // Everything begun with a while goes on only if this line says so.
        for (size_t i = 0; i < stack.size(); ++i) {
            if (m_rules[size_t(stack[i].rule)].kind != Rule::BeginWhile)
                continue;
            Regex *regex = endRegex(stack[i].end);
            const bool goesOn = search(regex, pass, from, first, anchor == from);
            if (!goesOn) {
                stack.resize(i);
                break;
            }
            const std::vector<int> regions = regex->regions;
            const std::vector<Frame> below(stack.begin(), stack.begin() + qsizetype(i) + 1);
            produce(pass, below.back().contentScopes, regions[0]);
            const QMap<int, Capture> ends = m_rules[size_t(stack[i].rule)].endCaptures;
            capture(pass, below, ends, regions, first);
            produce(pass, below.back().contentScopes, regions[1]);
            anchor = regions[1];
            if (regions[1] > from) {
                from = regions[1];
                first = false;
            }
        }
    }

    while (true) {
        Found found;
        if (!find(pass, stack, from, first, anchor, &found))
            break;
        const int start = found.regions[0], end = found.regions[1];
        const bool advanced = end > from;
        if (found.rule < 0) {
            const QMap<int, Capture> ends = m_rules[size_t(stack.back().rule)].endCaptures;
            produce(pass, stack.back().contentScopes, start);
            stack.back().contentScopes = stack.back().nameScopes;
            capture(pass, stack, ends, found.regions, first);
            produce(pass, stack.back().contentScopes, end);
            const Frame popped = stack.back();
            stack.pop_back();
            anchor = popped.anchor;
            if (!advanced && popped.entered == from) {
                // In and out again without moving: the grammar would do it for ever.
                stack.push_back(popped);
                break;
            }
        } else {
            const Rule &rule = m_rules[size_t(found.rule)];
            const Rule::Kind kind = rule.kind;
            const QMap<int, Capture> begins = rule.beginCaptures;
            const QByteArray content = rule.content, ending = rule.end;
            const bool refers = rule.endRefers;
            produce(pass, stack.back().contentScopes, start);
            Frame frame;
            frame.rule = found.rule;
            frame.nameScopes = frame.contentScopes =
                pushScopes(stack.back().contentScopes, expandName(rule.name, pass.line, found.regions));
            frame.entered = from;
            frame.anchor = anchor;
            frame.capturedEnd = end == int(pass.line.size());
            stack.push_back(frame);
            capture(pass, stack, begins, found.regions, first);
            produce(pass, stack.back().contentScopes, end);
            if (kind == Rule::Match) {
                stack.pop_back();
                if (!advanced) {
                    if (stack.size() > 1)
                        stack.pop_back();
                    break;
                }
            } else {
                anchor = end;
                stack.back().contentScopes = pushScopes(stack.back().nameScopes, expandName(content, pass.line, found.regions));
                stack.back().end = endId(refers ? fillBack(ending, pass.line, found.regions) : ending);
                if (!advanced) {
                    bool again = false;
                    for (size_t i = stack.size() - 1; i-- > 0 && stack[i].entered == from;)
                        again = again || stack[i].rule == found.rule;
                    if (again) {
                        stack.pop_back();
                        break;
                    }
                }
            }
        }
        if (end > from) {
            from = end;
            first = false;
        }
        if (from >= pass.length && !advanced && stack.size() > 200)
            break;
    }
    produce(pass, stack.back().contentScopes, pass.length);
}

int Tokenizer::tokenize(int state, const QByteArray &line, bool firstLine, std::vector<ScopedSpan> *spans) {
    std::vector<Frame> stack;
    for (int at = state; at >= 0; at = m_states[size_t(at)].parent) {
        const StateNode &node = m_states[size_t(at)];
        Frame frame;
        frame.rule = node.rule;
        frame.end = node.end;
        frame.nameScopes = node.nameScopes;
        frame.contentScopes = node.contentScopes;
        frame.capturedEnd = node.capturedEnd;
        stack.push_back(frame);
    }
    std::reverse(stack.begin(), stack.end());

    QByteArray text = line;
    // Oniguruma trusts that UTF-8 is whole.
    if (!QUtf8StringView(text).isValidUtf8())
        for (char &c : text)
            if (uchar(c) >= 0x80)
                c = '?';
    text += '\n';
    int produced = 0;
    m_depth = m_nested = 0;
    Pass pass{text, int(text.size()), ++m_passes, spans, &produced};
    run(pass, stack, 0, firstLine, true);

    // A runaway nest of rules is cut off; it is only color.
    if (stack.size() > 200)
        stack.resize(200);
    int parent = -1;
    for (const Frame &frame : stack) {
        const StateNode node{parent, frame.rule, frame.end, frame.nameScopes, frame.contentScopes, frame.capturedEnd};
        const auto [it, added] = m_stateIds.try_emplace(node, int(m_states.size()));
        if (added)
            m_states.push_back(node);
        parent = it->second;
    }
    return parent;
}
