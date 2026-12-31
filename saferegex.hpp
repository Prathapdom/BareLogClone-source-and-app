// ECMAScript regular expressions that cannot overflow the stack or run away on one line.
// std::regex recurses once per character and backtracks without limit, so `(\w|\s)+x` on a long line crashed the app and
// `(a+)+$` froze it. This matcher keeps its own stack on the heap and never tries the same step at the same position twice.
// Back references cannot use that shortcut, so every search also has a step budget; past it, the line counts as no match.
#pragma once
#include <algorithm>
#include <cwctype>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace saferegex {

struct Error : std::runtime_error { using std::runtime_error::runtime_error; };

inline wchar_t foldChar(wchar_t c) { return c < 0x80 ? (c >= L'A' && c <= L'Z' ? wchar_t(c + 32) : c) : (wchar_t)std::towlower((wint_t)c); }
inline bool isWord(wchar_t c) { return c == L'_' || std::iswalnum((wint_t)c); }

class Regex {
public:
    static constexpr int64_t StepBudget = 2000000; // a few milliseconds
    static constexpr size_t MaxProgram = 20000, MaxDepth = 200;
    static constexpr int MaxRepeat = 10000;

    Regex() = default;
    // Throws Error when the pattern is not valid.
    Regex(const std::wstring& pattern, bool ignoreCase) : src(pattern), icase(ignoreCase) {
        int root = parseAlt(0);
        if (at < src.size()) throw Error("unmatched )");
        for (int r : refs) if (r > groups) throw Error("no such group");
        memo = refs.empty();
        emit(root);
        add(Accept);
        nodes.clear(); nodes.shrink_to_fit();
    }

    // Finds the first match in s[from, n) and sets its range. steps is what is left of the budget.
    bool search(const wchar_t* s, size_t n, size_t from, size_t& start, size_t& end, int64_t& steps) const {
        if (prog.empty() || n > INT32_MAX / 2) return false;
        Run r(*this, s, (int)n, steps);
        for (int p = (int)from; p <= (int)n; ++p) {
            int e = 0;
            if (r.run(0, (int)prog.size(), p, e, 0, -1, p == (int)from)) { start = (size_t)p; end = (size_t)e; return true; }
            if (steps < 0) return false;
        }
        return false;
    }
    bool search(const wchar_t* s, size_t n) const { size_t a, b; int64_t steps = StepBudget; return search(s, n, 0, a, b, steps); }
    // Appends the [start, end) ranges of the matches that are not empty, at most `limit`.
    void findAll(const wchar_t* s, size_t n, std::vector<std::pair<size_t, size_t>>& out, size_t limit) const {
        size_t from = 0, a = 0, b = 0;
        int64_t steps = StepBudget;
        while (out.size() < limit && search(s, n, from, a, b, steps)) {
            if (a == b) {
                // An empty match: take a longer one from the same place if there is one, as std::regex_iterator does.
                Run r(*this, s, (int)n, steps);
                int e = 0;
                if (!r.run(0, (int)prog.size(), (int)a, e, 0, (int)a, true)) { if (steps < 0) return; from = a + 1; if (from > n) return; continue; }
                b = (size_t)e;
            }
            out.push_back({a, b});
            from = b;
        }
    }

private:
    enum Op : uint8_t { Char, Any, Set, Split, Jump, Bol, Eol, WordB, NotWordB, Look, NotLook, Save, Ref, Mark, Check, Accept };
    struct Inst { Op op; int x = 0, y = 0; };
    enum Kind : uint8_t { NEmpty, NInst, NCat, NAlt, NRepeat, NGroup, NLook };
    struct Node { Kind kind = NEmpty; Inst inst{Any}; std::vector<int> kids; int min = 0, max = -1; bool greedy = true, neg = false, assertion = false; int group = 0; size_t depth = 0; };
    struct CharSet {
        bool neg = false, low[256] = {};
        std::vector<std::pair<wchar_t, wchar_t>> ranges;
        std::vector<std::pair<wctype_t, bool>> types; // type, negated
        bool word = false, notWord = false;
        bool test1(wchar_t c) const {
            for (auto& r : ranges) if (c >= r.first && c <= r.second) return true;
            for (auto& t : types) if ((std::iswctype((wint_t)c, t.first) != 0) != t.second) return true;
            return (word && isWord(c)) || (notWord && !isWord(c));
        }
        bool slow(wchar_t c, bool icase) const { return (test1(c) || (icase && (test1((wchar_t)std::towlower((wint_t)c)) || test1((wchar_t)std::towupper((wint_t)c))))) != neg; }
        void finish(bool icase) { for (int i = 0; i < 256; ++i) low[i] = slow((wchar_t)i, icase); }
        bool test(wchar_t c, bool icase) const { return (uint32_t)c < 256 ? low[(uint32_t)c] : slow(c, icase); }
    };

    std::wstring src;
    bool icase = false, memo = true;
    size_t at = 0;
    int groups = 0, marks = 0;
    size_t emitted = 0;
    std::vector<int> refs, openGroups;
    std::vector<Node> nodes;
    std::vector<Inst> prog;
    std::vector<CharSet> sets;

    // ---------------------------------------------------------------- parser

    int node(Kind k, std::vector<int> kids = {}) {
        Node n; n.kind = k;
        for (int c : kids) n.depth = std::max(n.depth, nodes[(size_t)c].depth + 1);
        if (n.depth > MaxDepth) throw Error("nested too deeply");
        n.kids = std::move(kids);
        nodes.push_back(std::move(n));
        return (int)nodes.size() - 1;
    }
    int leaf(Op op, int x = 0, bool assertion = false) { int i = node(NInst); nodes[(size_t)i].inst = {op, x, 0}; nodes[(size_t)i].assertion = assertion; return i; }
    int literal(wchar_t c) { return leaf(Char, (int)(icase ? foldChar(c) : c)); }
    int setNode(CharSet cs) { cs.finish(icase); sets.push_back(std::move(cs)); return leaf(Set, (int)sets.size() - 1); }
    bool more() const { return at < src.size(); }
    bool eat(const wchar_t* t) { size_t k = std::char_traits<wchar_t>::length(t); if (src.compare(at, k, t) != 0) return false; at += k; return true; }

    int parseAlt(size_t depth) {
        if (depth > MaxDepth) throw Error("nested too deeply");
        std::vector<int> alts{parseCat(depth)};
        while (more() && src[at] == L'|') { ++at; alts.push_back(parseCat(depth)); }
        return alts.size() == 1 ? alts[0] : node(NAlt, alts);
    }
    int parseCat(size_t depth) {
        std::vector<int> items;
        while (more() && src[at] != L'|' && src[at] != L')') {
            int a = parseAtom(depth);
            for (;;) {
                int lo, hi;
                if (!quantifier(lo, hi)) break;
                if (nodes[(size_t)a].assertion) throw Error("nothing to repeat");
                bool greedy = !(more() && src[at] == L'?' && ++at);
                a = node(NRepeat, {a});
                nodes[(size_t)a].min = lo; nodes[(size_t)a].max = hi; nodes[(size_t)a].greedy = greedy;
            }
            items.push_back(a);
        }
        return items.size() == 1 ? items[0] : node(NCat, items);
    }
    int number() {
        if (!more() || src[at] < L'0' || src[at] > L'9') throw Error("bad repeat count");
        int v = 0;
        for (; more() && src[at] >= L'0' && src[at] <= L'9'; ++at) { v = v * 10 + (src[at] - L'0'); if (v > MaxRepeat) throw Error("repeat count too large"); }
        return v;
    }
    bool quantifier(int& lo, int& hi) {
        if (!more()) return false;
        switch (src[at]) {
        case L'*': ++at; lo = 0; hi = -1; return true;
        case L'+': ++at; lo = 1; hi = -1; return true;
        case L'?': ++at; lo = 0; hi = 1; return true;
        case L'{':
            ++at; lo = hi = number();
            if (eat(L",")) hi = more() && src[at] != L'}' ? number() : -1;
            if (!eat(L"}") || (hi >= 0 && hi < lo)) throw Error("bad repeat count");
            return true;
        }
        return false;
    }
    int parseAtom(size_t depth) {
        wchar_t c = src[at++];
        switch (c) {
        case L'^': return leaf(Bol, 0, true);
        case L'$': return leaf(Eol, 0, true);
        case L'.': return leaf(Any);
        case L'[': return parseSet();
        case L'\\': return parseEscape();
        case L'*': case L'+': case L'?': case L'{': throw Error("nothing to repeat");
        case L'(': {
            bool look = false, neg = false; int group = 0;
            if (eat(L"?=")) look = true;
            else if (eat(L"?!")) look = neg = true;
            else if (eat(L"?:")) {}
            else if (more() && src[at] == L'?') throw Error("unknown group type");
            else { group = ++groups; openGroups.push_back(group); }
            int body = parseAlt(depth + 1);
            if (!eat(L")")) throw Error("missing )");
            if (group) openGroups.pop_back();
            if (!look && !group) { int g = node(NCat, {body}); return g; }
            int g = node(look ? NLook : NGroup, {body});
            nodes[(size_t)g].neg = neg; nodes[(size_t)g].group = group; nodes[(size_t)g].assertion = look;
            return g;
        }
        }
        return literal(c);
    }
    wchar_t hexChar(int digits) {
        unsigned v = 0;
        for (int i = 0; i < digits; ++i, ++at) {
            wchar_t c = more() ? src[at] : L'\0';
            int d = c >= L'0' && c <= L'9' ? c - L'0' : c >= L'a' && c <= L'f' ? c - L'a' + 10 : c >= L'A' && c <= L'F' ? c - L'A' + 10 : -1;
            if (d < 0) throw Error("bad character code");
            v = v * 16 + (unsigned)d;
        }
        return (wchar_t)v;
    }
    // \d \D \s \S \w \W
    static bool addClass(CharSet& cs, wchar_t c) {
        switch (c) {
        case L'd': cs.types.push_back({std::wctype("digit"), false}); return true;
        case L'D': cs.types.push_back({std::wctype("digit"), true}); return true;
        case L's': cs.types.push_back({std::wctype("space"), false}); return true;
        case L'S': cs.types.push_back({std::wctype("space"), true}); return true;
        case L'w': cs.word = true; return true;
        case L'W': cs.notWord = true; return true;
        }
        return false;
    }
    // A single escaped character; `at` is just past the letter c.
    wchar_t escapedChar(wchar_t c) {
        switch (c) {
        case L'0': return L'\0'; case L'f': return L'\f'; case L'n': return L'\n'; case L'r': return L'\r'; case L't': return L'\t'; case L'v': return L'\v';
        case L'x': return hexChar(2);
        case L'u': return hexChar(4);
        case L'c': if (!more()) throw Error("bad escape"); return (wchar_t)(src[at++] & 31);
        }
        return c;
    }
    int parseEscape() {
        if (!more()) throw Error("trailing backslash");
        wchar_t c = src[at++];
        if (c == L'b') return leaf(WordB, 0, true);
        if (c == L'B') return leaf(NotWordB, 0, true);
        CharSet cs;
        if (addClass(cs, c)) return setNode(cs);
        if (c >= L'1' && c <= L'9') {
            int v = c - L'0';
            while (more() && src[at] >= L'0' && src[at] <= L'9' && v < 1000) v = v * 10 + (src[at++] - L'0');
            if (v > groups || std::find(openGroups.begin(), openGroups.end(), v) != openGroups.end()) throw Error("no such group");
            refs.push_back(v);
            return leaf(Ref, v);
        }
        return literal(escapedChar(c));
    }
    // [:name:], [=c=] or [.c.]; `at` is on the inner '['.
    bool posixItem(CharSet& cs, wchar_t& single) {
        if (at + 1 >= src.size() || (src[at + 1] != L':' && src[at + 1] != L'=' && src[at + 1] != L'.')) return false;
        wchar_t kind = src[at + 1];
        size_t close = src.find(std::wstring(1, kind) + L"]", at + 2);
        if (close == std::wstring::npos) throw Error("unfinished class name");
        std::wstring name = src.substr(at + 2, close - at - 2);
        at = close + 2;
        if (kind == L':') {
            std::string a; for (wchar_t c : name) a += c < 0x80 ? (char)foldChar(c) : '?';
            if (icase && (a == "lower" || a == "upper")) a = "alpha";
            if (a.size() == 1 && (a == "d" || a == "s" || a == "w")) { addClass(cs, (wchar_t)a[0]); return true; }
            wctype_t t = std::wctype(a.c_str());
            if (!t) throw Error("unknown class name");
            cs.types.push_back({t, false});
            return true;
        }
        if (name.size() != 1) throw Error("unknown character name");
        single = name[0];
        return true;
    }
    int parseSet() {
        CharSet cs;
        cs.neg = eat(L"^");
        // One character, or a class that cannot be part of a range (returns false).
        auto item = [&](wchar_t& c) -> bool {
            if (src[at] == L'[') { c = L'\0'; size_t before = at; bool isName = before + 1 < src.size() && src[before + 1] == L':'; if (posixItem(cs, c)) return !isName; }
            c = src[at++];
            if (c != L'\\') return true;
            if (!more()) throw Error("trailing backslash");
            c = src[at++];
            if (addClass(cs, c)) return false;
            c = c == L'b' ? L'\b' : escapedChar(c);
            return true;
        };
        for (;;) {
            if (!more()) throw Error("missing ]");
            if (src[at] == L']') { ++at; break; }
            wchar_t a, b;
            if (!item(a)) continue;
            if (at + 1 < src.size() && src[at] == L'-' && src[at + 1] != L']') {
                ++at;
                if (!item(b)) { cs.ranges.push_back({a, a}); cs.ranges.push_back({L'-', L'-'}); continue; }
                if (b < a) throw Error("range out of order");
                cs.ranges.push_back({a, b});
            } else cs.ranges.push_back({a, a});
        }
        return setNode(cs);
    }

    // ---------------------------------------------------------------- compiler

    int add(Op op, int x = 0, int y = 0) {
        if (prog.size() >= MaxProgram) throw Error("pattern too large");
        prog.push_back({op, x, y});
        return (int)prog.size() - 1;
    }
    int here() const { return (int)prog.size(); }
    void setSplit(int i, bool greedy, int body, int out) { prog[(size_t)i].x = greedy ? body : out; prog[(size_t)i].y = greedy ? out : body; }
    void emit(int ni) {
        if (++emitted > 10 * MaxProgram) throw Error("pattern too large");
        const Node& n = nodes[(size_t)ni]; // emit() never adds nodes, so this stays valid
        switch (n.kind) {
        case NEmpty: break;
        case NInst: add(n.inst.op, n.inst.x, n.inst.y); break;
        case NCat: for (int k : n.kids) emit(k); break;
        case NAlt: {
            std::vector<int> jumps;
            for (size_t i = 0; i < n.kids.size(); ++i) {
                if (i + 1 == n.kids.size()) { emit(n.kids[i]); break; }
                int s = add(Split); emit(n.kids[i]); jumps.push_back(add(Jump));
                setSplit(s, true, s + 1, here());
            }
            for (int j : jumps) prog[(size_t)j].x = here();
            break;
        }
        case NGroup: {
            int g = n.group;
            if (!memo) add(Save, 2 * g);
            emit(n.kids[0]);
            if (!memo) add(Save, 2 * g + 1);
            break;
        }
        case NLook: { int l = add(n.neg ? NotLook : Look); emit(n.kids[0]); add(Accept); prog[(size_t)l].x = here(); break; }
        case NRepeat: {
            for (int i = 0; i < n.min; ++i) emit(n.kids[0]);
            if (n.max < 0) {
                // The memo stops a loop whose body matched nothing; without it the loop checks for that itself.
                int s = add(Split), m = marks;
                if (!memo) { ++marks; add(Mark, m); }
                emit(n.kids[0]);
                if (!memo) add(Check, m);
                add(Jump, s);
                setSplit(s, n.greedy, s + 1, here());
            } else {
                std::vector<int> splits;
                for (int i = n.min; i < n.max; ++i) { splits.push_back(add(Split)); emit(n.kids[0]); }
                for (int s : splits) setSplit(s, n.greedy, s + 1, here());
            }
            break;
        }
        }
    }

    // ---------------------------------------------------------------- matcher

    struct Scratch { std::vector<std::pair<int, int>> stack; std::vector<uint64_t> seen; };
    struct Run {
        const Regex& re; const wchar_t* s; int n; int64_t& steps;
        std::vector<int> regs; // group starts and ends, then loop marks; only with back references
        Run(const Regex& r, const wchar_t* text, int len, int64_t& budget) : re(r), s(text), n(len), steps(budget) {}

        // One scratch area per nesting level of look-aheads, reused between lines.
        static Scratch& scratch(size_t level) {
            thread_local std::vector<std::unique_ptr<Scratch>> all;
            while (all.size() <= level) all.push_back(std::make_unique<Scratch>());
            return *all[level];
        }
        bool wordEdge(int p) const { return (p > 0 && isWord(s[p - 1])) != (p < n && isWord(s[p])); }

        // Runs the program part [lo, hi) from position p. Steps already tried from an earlier start stay marked unless `fresh`,
        // since they failed there too. notEndingAt refuses a match that ends at that position.
        bool run(int lo, int hi, int p, int& end, size_t level, int notEndingAt, bool fresh) {
            Scratch& sc = scratch(level);
            auto& stack = sc.stack;
            const size_t width = (size_t)n + 1;
            if (re.memo) { if (fresh) { size_t words = ((size_t)(hi - lo) * width + 63) / 64; sc.seen.assign(words, 0); steps -= (int64_t)(words / 16); } }
            else if (level == 0) regs.assign((size_t)(2 * (re.groups + 1) + re.marks), -1);
            stack.clear();
            int pc = lo;
            const int marksAt = 2 * (re.groups + 1);
            auto set = [&](int reg, int value) { stack.push_back({-1 - reg, regs[(size_t)reg]}); regs[(size_t)reg] = value; };
            for (;;) {
                bool ok = true;
                while (ok) {
                    if (--steps < 0) return false;
                    if (re.memo) {
                        size_t bit = (size_t)(pc - lo) * width + (size_t)p;
                        uint64_t mask = 1ull << (bit & 63);
                        if (sc.seen[bit >> 6] & mask) break;
                        sc.seen[bit >> 6] |= mask;
                    }
                    const Inst& i = re.prog[(size_t)pc];
                    switch (i.op) {
                    case Char: ok = p < n && (re.icase ? foldChar(s[p]) : s[p]) == (wchar_t)i.x; ++p; ++pc; break;
                    case Any: ok = p < n && s[p] != L'\n' && s[p] != L'\r'; ++p; ++pc; break;
                    case Set: ok = p < n && re.sets[(size_t)i.x].test(s[p], re.icase); ++p; ++pc; break;
                    case Split: stack.push_back({i.y, p}); pc = i.x; break;
                    case Jump: pc = i.x; break;
                    case Bol: ok = p == 0; ++pc; break;
                    case Eol: ok = p == n; ++pc; break;
                    case WordB: ok = wordEdge(p); ++pc; break;
                    case NotWordB: ok = !wordEdge(p); ++pc; break;
                    case Look: case NotLook: {
                        std::vector<int> before = regs;
                        int e = 0;
                        bool hit = run(pc + 1, i.x, p, e, level + 1, -1, true);
                        if (steps < 0) return false;
                        ok = hit == (i.op == Look);
                        if (!ok || i.op == NotLook) regs = before;
                        else for (size_t k = 0; k < regs.size(); ++k) if (regs[k] != before[k]) stack.push_back({-1 - (int)k, before[k]});
                        pc = i.x;
                        break;
                    }
                    case Save: set(i.x, p); ++pc; break;
                    case Mark: set(marksAt + i.x, p); ++pc; break;
                    case Check: ok = regs[(size_t)(marksAt + i.x)] != p; ++pc; break;
                    case Ref: {
                        int a = regs[(size_t)(2 * i.x)], b = regs[(size_t)(2 * i.x + 1)], len = b - a;
                        ok = a >= 0 && b >= a && len <= n - p;
                        for (int k = 0; ok && k < len; ++k) ok = re.icase ? foldChar(s[a + k]) == foldChar(s[p + k]) : s[a + k] == s[p + k];
                        steps -= len > 0 ? len : 0;
                        p += len; ++pc;
                        break;
                    }
                    case Accept: if (p == notEndingAt) { ok = false; break; } end = p; return true;
                    }
                }
                // Go back to the latest untried alternative, undoing register changes on the way.
                while (!stack.empty() && stack.back().first < 0) { regs[(size_t)(-1 - stack.back().first)] = stack.back().second; stack.pop_back(); }
                if (stack.empty()) return false;
                pc = stack.back().first; p = stack.back().second; stack.pop_back();
            }
        }
    };
};

} // namespace saferegex
