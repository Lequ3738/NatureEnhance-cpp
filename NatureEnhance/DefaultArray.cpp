#include "DefaultArray.h"

#include "Main.h"
#include "RunnerHook.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
#include <windows.h>

// C++ port of scrDefaultArray (the DSL array initializer). The GML script
// stays the syntax authority (its 22-line doc header); this file mirrors it
// feature for feature, including every error branch. Differences that are
// deliberate:
//   - error messages are English (the native show_error dialog is a Win32
//     control and renders the game's UTF-8 text as mojibake)
//   - element writes go through the runner's write inner directly
//     (INNER_variable_local_set) instead of the variable_local_array*_set
//     builtins, skipping one dispatch layer per element
//   - a row/column reaching 32000 during parsing aborts the call with a
//     non-fatal "Array index >= 32000" dialog; the GML version reaches the
//     same dialog through the array VM and additionally aborts the event
//
// Positions in error messages count UTF-8 code points, matching what the GML
// script reports through the project's overridden string_char_at /
// string_pos / string_length.

// ---------------------------------------------------------------- asm bridges

// Symbols referenced from inline assembly live at file scope with C linkage:
// C++ name decoration would make them unaddressable from __asm.
extern "C" void* g_daInnerWrite = nullptr;   // INNER_variable_local_set
extern "C" void* g_daResolveEntry = nullptr; // VarNameResolve entry (varres-hooked when installed)

// eax = GM AnsiString, -> eax = id. Tail-jump through the hooked entry so the
// varres resolver cache applies to every lookup.
extern "C" __declspec(naked) int __cdecl da_resolve(const char* name) {
    __asm {
        mov eax, [esp + 4]
        jmp dword ptr [g_daResolveEntry]
    }
}

// INNER_variable_local_set(self=eax, id=edx, flat=ecx, nameBlock=ebx,
// valueRV on stack, callee-clean). EBX must point at writable memory - the
// inner sets the block's type byte to 1 (string), same as the stock builtins
// do with their argument block.
extern "C" __declspec(naked) void __cdecl da_call_inner(void* self, int id, int flat,
                                                        void* valueRV, void* nameBlock) {
    __asm {
        push ebx
        mov  eax, [esp + 8]            ; self
        mov  edx, [esp + 12]           ; id
        mov  ecx, [esp + 16]           ; flat index
        mov  ebx, [esp + 24]           ; name RValue block
        push [esp + 20]                ; value RValue
        call dword ptr [g_daInnerWrite]
        pop  ebx
        ret
    }
}

// ---------------------------------------------------------------- error branches

// One enum entry per show_game_error site in scrDefaultArray, in source order.
// Probe reports the branch index so the differential harness can verify
// branch + position without depending on message text.
enum {
    kExpectedBracket = 1,     // 1: expression must start with [
    kMissingCloseBracket,     // 2
    kRowRepMissingCount,      // 3
    kRowRepNoDigits,          // 4
    kRowRepNotPositive,       // 5
    kRowRepNotAlone,          // 6
    kRowRepFirstRow,          // 7
    kRowRepConsecutive,       // 8
    kStringUnterminated,      // 9
    kStringBadEscape,         // 10
    kStringNewline,           // 11
    kParenUnclosed,           // 12
    kParenIncomplete,         // 13
    kDivByZero,               // 14
    kParenExpectDigit,        // 15
    kOperatorMisplaced,       // 16
    kParenBadChar,            // 17
    kRangeEndNotNumber,       // 18
    kEmptyRange,              // 19
    kUnexpectedDot,           // 20
    kExpectDigit,             // 21
    kUnknownLiteral,          // 22
    kLoneStar,                // 23
    kUnexpectedChar,          // 24
    kRangeStartNotNumber,     // 25
    kFillWithRepeat,          // 26
    kFillNotLineEnd,          // 27
    kRepeatMissingCount,      // 28
    kRepeatNoDigits,          // 29
    kRepeatNotPositive,       // 30
    kFillRangeWithRepeat,     // 31
    kArithOutsideParen,       // 32
    kExpectSeparator,         // 33
    kEmptyRow,                // 34
    kTrailingAfterBracket,    // 35
    kEmptyArray,              // 36
    // 37 is not a parse error: row/column hit the runner's 32000 array index
    // limit mid-parse (the GML script dies in the array VM instead).
    kArrayIndexLimit = 37,
    // A ',' or ';' where an element should start: line-leading or doubled
    // separator (replaces the old kEmptyRow report, which was misleading).
    kLeadingSeparator = 38,
};

constexpr int kMaxDim = 32000; // GM8 array index limit per dimension

struct DaError {
    int branch;
    int pos;              // 1-based code point; 0 when the branch has none
    bool fatal = true;
    std::string detail;   // dynamic part of branches 22/24 (raw text)
};

[[noreturn]] void parseFail(int branch, int pos, bool hasPos, std::string detail = std::string()) {
    throw DaError{branch, hasPos ? pos : 0, true, std::move(detail)};
}

[[noreturn]] void failDimLimit() {
    throw DaError{kArrayIndexLimit, 0, false, std::string()};
}

// ---------------------------------------------------------------- lexer

struct Lexer {
    std::string_view s;
    size_t pos = 1;   // 1-based code point position of the cursor (GML _p)
    size_t byte = 0;  // byte offset of the cursor

    static size_t cpLenAt(std::string_view v, size_t b) {
        unsigned char lead = static_cast<unsigned char>(v[b]);
        size_t n = lead < 0x80              ? 1
                   : (lead & 0xE0) == 0xC0 ? 2
                   : (lead & 0xF0) == 0xE0 ? 3
                   : (lead & 0xF8) == 0xF0 ? 4
                                           : 1;
        if (b + n > v.size())
            n = v.size() - b;
        return n;
    }

    std::string_view cur() const {
        if (byte >= s.size())
            return {};
        return s.substr(byte, cpLenAt(s, byte));
    }

    void adv() {
        if (byte < s.size()) {
            byte += cpLenAt(s, byte);
            pos += 1;
        }
    }

    // Byte-level reads stand in for one-code-point lookaheads: every lookahead
    // comparison in the grammar is against ASCII, and the continuation/lead
    // bytes of a multi-byte sequence are never ASCII.
    char byteAt(size_t b) const { return b < s.size() ? s[b] : '\0'; }
    char curByte() const { return byteAt(byte); }
    char peekByte(size_t k) const { return byteAt(byte + k); }

    static bool isDigitByte(char c) { return c >= '0' && c <= '9'; }
    bool isDigit() const { return isDigitByte(curByte()); }

    // Converts the consumed token bytes [from, to). Mirrors GM8 real() on the
    // token shapes this grammar produces: optional sign, digits, optional
    // fraction. A leading '+' is dropped (the scanner already drops it for
    // whole tokens; this also covers fraction-only tokens like "-.5", which
    // get normalized to "(-)0.xxx" that from_chars is guaranteed to accept.
    static double numberFrom(std::string_view range) {
        const char* b = range.data();
        const char* e = b + range.size();
        if (b < e && *b == '+')
            ++b;
        bool neg = b < e && *b == '-';
        const char* d = neg ? b + 1 : b;
        double v = 0.0;
        if (d < e && *d == '.') {
            char buf[64];
            size_t n = static_cast<size_t>(e - d);
            if (n + 2 <= sizeof buf) {
                size_t w = 0;
                if (neg)
                    buf[w++] = '-';
                buf[w++] = '0';
                std::memcpy(buf + w, d, n);
                std::from_chars(buf, buf + w + n, v);
            } else {
                std::string t;
                t.reserve(n + 2);
                if (neg)
                    t.push_back('-');
                t.push_back('0');
                t.append(d, e);
                std::from_chars(t.data(), t.data() + t.size(), v);
            }
        } else {
            auto r = std::from_chars(b, e, v);
            if (r.ec == std::errc::result_out_of_range)
                v = 0.0; // 309+ digit literals; not a corpus-reachable shape
        }
        return v;
    }

    // The [-]digits token consumed up to the cursor.
    double numberSince(size_t start) const {
        return numberFrom(s.substr(start, byte - start));
    }
};

// ---------------------------------------------------------------- values

struct Elem {
    bool isStr = false;
    bool ownStr = false; // true -> decoded owns the bytes, false -> view
    double num = 0.0;
    std::string_view view{};
    std::string decoded;

    std::string_view str() const { return ownStr ? std::string_view(decoded) : view; }

    static Elem fromNum(double v) {
        Elem e;
        e.num = v;
        return e;
    }
};

struct Row {
    std::vector<Elem> cells;
    bool fillHas = false;
    Elem fillVal{};
    bool isRep = false;
};

// ---------------------------------------------------------------- pre-clean

// Strips whitespace and //-comments while keeping quoted literals (and their
// escape pairs) byte-exact - the GML script's cleaning pass, code points and all.
std::string preClean(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    char q = 0;
    size_t i = 0;
    while (i < in.size()) {
        size_t cs = Lexer::cpLenAt(in, i);
        char c = in[i];
        if (q) {
            out.append(in.substr(i, cs));
            if (c == '\\') {
                i += cs;
                if (i >= in.size())
                    break; // dangling backslash at EOF: the GML loop ends too
                size_t cs2 = Lexer::cpLenAt(in, i);
                out.append(in.substr(i, cs2));
                i += cs2;
                continue;
            }
            if (c == q)
                q = 0;
            i += cs;
            continue;
        }
        if (c == '"' || c == '\'') {
            q = c;
            out.append(in.substr(i, cs));
        } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            // dropped
        } else if (c == '/' && i + 1 < in.size() && in[i + 1] == '/') {
            i += cs;
            while (i < in.size() && in[i] != '\r' && in[i] != '\n')
                i += 1;
            if (i < in.size())
                i += 1; // consume the line break
            continue;
        } else {
            out.append(in.substr(i, cs));
        }
        i += cs;
    }
    return out;
}

// ---------------------------------------------------------------- parser

void emitCell(Row& row, Elem e) {
    if (row.cells.size() >= static_cast<size_t>(kMaxDim))
        failDimLimit();
    row.cells.push_back(std::move(e));
}

// Row-repeat count after a leading '*'. GML sites: 行重复缺少次数 /
// 行重复缺少有效数字 / 行重复次数须为不小于 1 的整数.
void scanRowRepeatCount(Lexer& lx, double& outCnt) {
    if (!(lx.curByte() == '-' || lx.isDigit()))
        parseFail(kRowRepMissingCount, lx.pos, true);
    size_t start = lx.byte;
    bool hasDig = false;
    if (lx.curByte() == '-')
        lx.adv();
    while (lx.isDigit()) {
        hasDig = true;
        lx.adv();
    }
    if (!hasDig)
        parseFail(kRowRepNoDigits, lx.pos, true);
    double cnt = lx.numberSince(start);
    if (std::floor(cnt) != cnt || cnt < 1)
        parseFail(kRowRepNotPositive, 0, false);
    outCnt = cnt;
}

// Repeat-suffix count after an element's '*'. Same shape, distinct branches:
// 缺少重复次数 / 缺少有效重复次数 / 重复次数须为不小于 1 的整数.
double scanRepeatCount(Lexer& lx) {
    if (!(lx.curByte() == '-' || lx.isDigit()))
        parseFail(kRepeatMissingCount, lx.pos, true);
    size_t start = lx.byte;
    bool hasDig = false;
    if (lx.curByte() == '-')
        lx.adv();
    while (lx.isDigit()) {
        hasDig = true;
        lx.adv();
    }
    if (!hasDig)
        parseFail(kRepeatNoDigits, lx.pos, true);
    double cnt = lx.numberSince(start);
    if (std::floor(cnt) != cnt || cnt < 1)
        parseFail(kRepeatNotPositive, 0, false);
    return cnt;
}

// Range end after '..'. GML branch: 范围终点须是数字.
double scanRangeEnd(Lexer& lx) {
    if (!(lx.curByte() == '-' || lx.isDigit()))
        parseFail(kRangeEndNotNumber, lx.pos, true);
    size_t start = lx.byte;
    bool hasDig = false;
    if (lx.curByte() == '-')
        lx.adv();
    while (lx.isDigit()) {
        hasDig = true;
        lx.adv();
    }
    if (!hasDig)
        parseFail(kRangeEndNotNumber, lx.pos, true);
    return lx.numberSince(start);
}

double parenApply(char op, double a, double b, int pos) {
    switch (op) {
        case '+': return a + b;
        case '-': return a - b;
        case '*': return a * b;
        default:
            if (b == 0)
                parseFail(kDivByZero, pos, true);
            return a / b;
    }
}

// Bracket four-arithmetic over two stacks - the GML script's 双栈求值
// including its token quirks (leading '+' dropped, ".5" accepted,
// "-.5"/"+.5" rejected because the digit flag only counts integer digits).
double parseParen(Lexer& lx) {
    lx.adv(); // consume '('
    std::vector<double> ov;
    std::vector<char> os;
    bool expectVal = true;
    while (true) {
        if (lx.cur().empty())
            parseFail(kParenUnclosed, lx.pos, true);
        char c = lx.curByte();
        if (c == ')') {
            bool closedNested = false;
            while (!os.empty()) {
                char op = os.back();
                if (op == '(') {
                    os.pop_back();
                    closedNested = true;
                    break;
                }
                os.pop_back();
                if (op == 'n') {
                    // unary minus applied to the value completed just before it
                    if (ov.empty())
                        parseFail(kParenIncomplete, lx.pos, true);
                    ov.back() = -ov.back();
                    continue;
                }
                if (ov.size() < 2)
                    parseFail(kParenIncomplete, lx.pos, true);
                double b = ov.back();
                ov.pop_back();
                double a = ov.back();
                ov.pop_back();
                ov.push_back(parenApply(op, a, b, lx.pos));
            }
            lx.adv();
            if (!closedNested)
                break;
            expectVal = false;
            continue;
        }
        if (c == '(') {
            os.push_back('(');
            lx.adv();
            expectVal = true;
            continue;
        }
        bool isNum = false;
        if (lx.isDigit())
            isNum = true;
        else if (c == '.')
            isNum = Lexer::isDigitByte(lx.peekByte(1));
        else if (c == '-' || c == '+') {
            if (expectVal) {
                if (lx.peekByte(1) == '(') {
                    // unary sign applied to a sub-parenthesis: -(...) / +(...)
                    if (c == '-')
                        os.push_back('n');
                    lx.adv(); // consume the sign, '(' handled next iteration
                    continue;
                }
                isNum = true;
            }
        }
        if (isNum) {
            size_t start = lx.byte;
            bool hasDig = false;
            if (c == '-' || c == '+' || c == '.')
                lx.adv(); // sign / leading dot only - never the first digit
            while (lx.isDigit()) {
                hasDig = true;
                lx.adv();
            }
            if (lx.curByte() == '.' && Lexer::isDigitByte(lx.peekByte(1))) {
                lx.adv();
                while (lx.isDigit()) {
                    hasDig = true; // a fraction counts: "-.5" is a valid number
                    lx.adv();
                }
            }
            if (!hasDig)
                parseFail(kParenExpectDigit, lx.pos, true);
            ov.push_back(lx.numberSince(start));
            expectVal = false;
            continue;
        }
        if (c == '+' || c == '-' || c == '*' || c == '/') {
            if (expectVal)
                parseFail(kOperatorMisplaced, lx.pos, true);
            int pb = (c == '*' || c == '/') ? 2 : 1;
            while (!os.empty() && os.back() != '(' && os.back() != 'n') {
                int pa = (os.back() == '*' || os.back() == '/') ? 2 : 1;
                if (pa < pb)
                    break;
                char op = os.back();
                os.pop_back();
                if (ov.size() < 2)
                    parseFail(kParenIncomplete, lx.pos, true);
                double b = ov.back();
                ov.pop_back();
                double a = ov.back();
                ov.pop_back();
                ov.push_back(parenApply(op, a, b, lx.pos));
            }
            os.push_back(c);
            lx.adv();
            expectVal = true;
            continue;
        }
        parseFail(kParenBadChar, lx.pos, true);
    }
    if (ov.size() != 1)
        parseFail(kParenIncomplete, lx.pos, true);
    return ov[0];
}

// Quoted literal with the \" \' \\ escapes. Zero-copy when the literal has no
// escapes (the common case): the value is a view into the cleaned buffer,
// whose lifetime outlives the parse (kept alive by the callers).
Elem parseStringLiteral(Lexer& lx) {
    char q = lx.curByte();
    lx.adv();
    size_t start = lx.byte;
    std::string decoded;
    bool anyEscape = false;
    while (true) {
        if (lx.cur().empty())
            parseFail(kStringUnterminated, lx.pos, true);
        char c = lx.curByte();
        if (c == '\\') {
            if (lx.byte + 1 >= lx.s.size())
                parseFail(kStringUnterminated, lx.pos, true);
            char c2 = lx.peekByte(1);
            if (c2 != '"' && c2 != '\'' && c2 != '\\')
                parseFail(kStringBadEscape, lx.pos, true);
            if (!anyEscape) {
                decoded.assign(lx.s.substr(start, lx.byte - start));
                anyEscape = true;
            }
            decoded.push_back(c2);
            lx.adv();
            lx.adv();
        } else if (c == q) {
            lx.adv();
            Elem e;
            e.isStr = true;
            if (anyEscape) {
                e.ownStr = true;
                e.decoded = std::move(decoded);
            } else {
                e.view = lx.s.substr(start, lx.byte - start - 1);
            }
            return e;
        } else if (c == '\r' || c == '\n') {
            parseFail(kStringNewline, lx.pos, true);
        } else {
            if (anyEscape)
                decoded.append(lx.cur()); // zero-copy window closed above
            lx.adv();
        }
    }
}

void parseRowRepeat(Lexer& lx, std::vector<Row>& rows) {
    lx.adv(); // consume '*'
    double cnt = 0;
    scanRowRepeatCount(lx, cnt);
    if (!(lx.cur() == ";" || lx.cur() == "]"))
        parseFail(kRowRepNotAlone, lx.pos, true);
    if (rows.empty())
        parseFail(kRowRepFirstRow, 0, false);
    if (rows.back().isRep)
        parseFail(kRowRepConsecutive, 0, false);
    int n = static_cast<int>(cnt);
    for (int k = 1; k < n; ++k) {
        if (rows.size() >= static_cast<size_t>(kMaxDim))
            failDimLimit();
        Row copy;
        copy.isRep = true;
        copy.fillHas = rows.back().fillHas;
        copy.fillVal = rows.back().fillVal;
        copy.cells = rows.back().cells;
        rows.push_back(std::move(copy));
    }
}

void parseNormalRow(Lexer& lx, std::vector<Row>& rows) {
    Row row;
    bool hasFill = false;
    Elem fillVal{};
    while (true) {
        if (lx.cur().empty())
            parseFail(kMissingCloseBracket, lx.pos, true);
        std::string_view c = lx.cur();
        if (c == "," || c == ";" || c == "]")
            break;

        // ===== single element =====
        size_t seqStart = row.cells.size();
        bool fillJustSet = false;
        bool seqDone = false;
        Elem val{};
        int atom = -1; // 0 number, 1 string, 2 word, 3 paren - range/fill gate

        if (lx.curByte() == '"' || lx.curByte() == '\'') {
            val = parseStringLiteral(lx);
            atom = 1;
        } else if (lx.curByte() == '(') {
            val = Elem::fromNum(parseParen(lx));
            atom = 3;
        } else if (lx.curByte() == '.') {
            // '..'-prefixed range (start omitted) or .5 decimal
            if (lx.peekByte(1) == '.') {
                lx.adv();
                lx.adv();
                double end = scanRangeEnd(lx);
                if (end <= 0)
                    parseFail(kEmptyRange, 0, false);
                long long rng = static_cast<long long>(std::floor(end));
                for (long long i = 0; i < rng; ++i)
                    emitCell(row, Elem::fromNum(static_cast<double>(i)));
                seqDone = true;
            } else if (Lexer::isDigitByte(lx.peekByte(1))) {
                size_t start = lx.byte; // range starts at the '.', numberFrom prepends the 0
                lx.adv();
                while (lx.isDigit())
                    lx.adv();
                val = Elem::fromNum(lx.numberSince(start));
                atom = 0;
            } else {
                parseFail(kUnexpectedDot, lx.pos, true);
            }
        } else if (lx.curByte() == '-' || lx.curByte() == '+' || lx.isDigit()) {
            size_t start = lx.byte;
            bool hasDig = false;
            if (lx.curByte() == '-' || lx.curByte() == '+')
                lx.adv();
            while (lx.isDigit()) {
                hasDig = true;
                lx.adv();
            }
            if (lx.curByte() == '.' && Lexer::isDigitByte(lx.peekByte(1))) {
                lx.adv();
                while (lx.isDigit()) {
                    hasDig = true; // a fraction counts: "-.5" is a valid number
                    lx.adv();
                }
            }
            if (!hasDig)
                parseFail(kExpectDigit, lx.pos, true);
            val = Elem::fromNum(lx.numberSince(start));
            atom = 0;
        } else if (lx.curByte() >= 'a' && lx.curByte() <= 'z') {
            size_t start = lx.byte;
            while (lx.curByte() >= 'a' && lx.curByte() <= 'z')
                lx.adv();
            std::string_view word = lx.s.substr(start, lx.byte - start);
            if (word == "true")
                val = Elem::fromNum(1.0);
            else if (word == "false")
                val = Elem::fromNum(0.0);
            else
                parseFail(kUnknownLiteral, 0, false, std::string(word));
            atom = 2;
        } else if (lx.curByte() == '*') {
            parseFail(kLoneStar, lx.pos, true);
        } else {
            parseFail(kUnexpectedChar, lx.pos, true, std::string(c));
        }

        // ===== range or fill (numeric atoms only can range) =====
        if (!seqDone && lx.curByte() == '.' && lx.peekByte(1) == '.') {
            lx.adv();
            lx.adv();
            bool isNum = lx.curByte() == '-' || lx.isDigit();
            if (atom == 0 && isNum) {
                double end = scanRangeEnd(lx);
                if (val.num >= end)
                    parseFail(kEmptyRange, 0, false);
                long long rng = static_cast<long long>(std::floor(end - val.num));
                for (long long i = 0; i < rng; ++i)
                    emitCell(row, Elem::fromNum(val.num + static_cast<double>(i)));
                seqDone = true;
            } else {
                if (isNum)
                    parseFail(kRangeStartNotNumber, lx.pos, true);
                hasFill = true;
                fillVal = val;
                fillJustSet = true;
            }
        }
        if (!seqDone)
            emitCell(row, val);

        // ===== repeat suffix =====
        if (fillJustSet) {
            if (lx.curByte() == '*')
                parseFail(kFillWithRepeat, lx.pos, true);
            if (!(lx.cur() == ";" || lx.cur() == "]"))
                parseFail(kFillNotLineEnd, lx.pos, true);
        } else if (lx.curByte() == '*') {
            lx.adv();
            double cnt = scanRepeatCount(lx);
            size_t seqLen = row.cells.size() - seqStart;
            for (int t = 1; t < static_cast<int>(cnt); t += 1)
                for (size_t i = 0; i < seqLen; ++i)
                    emitCell(row, row.cells[seqStart + i]);
            if (lx.curByte() == '.' && lx.peekByte(1) == '.')
                parseFail(kFillRangeWithRepeat, lx.pos, true);
        }

        // ===== element separator =====
        if (lx.cur().empty())
            parseFail(kMissingCloseBracket, lx.pos, true);
        c = lx.cur();
        if (c == ",") {
            lx.adv();
            continue;
        }
        if (c == ";" || c == "]")
            break;
        if (c == "+" || c == "-" || c == "*" || c == "/")
            parseFail(kArithOutsideParen, lx.pos, true);
        parseFail(kExpectSeparator, lx.pos, true);
    }

    if (row.cells.empty()) {
        // Only a separator break can land here (EOF and ']' exit earlier), so
        // this is a leading or doubled ',' / ';' - not an "empty row".
        parseFail(kLeadingSeparator, lx.pos, true);
    }
    row.fillHas = hasFill;
    row.fillVal = fillVal;
    row.isRep = false;
    rows.push_back(std::move(row));
}

// The full grammar: '[' rows ']' plus the end-of-input and fill rules.
// Throws DaError on every path scrDefaultArray reports. `cleaned` must
// outlive the returned rows: string elements may view its bytes.
std::vector<Row> parseExpr(std::string_view cleaned) {
    Lexer lx{cleaned};
    std::vector<Row> rows;

    if (lx.cur() != "[")
        parseFail(kExpectedBracket, lx.pos, true);
    lx.adv();

    while (true) {
        if (lx.cur().empty())
            parseFail(kMissingCloseBracket, lx.pos, true);
        if (lx.cur() == "]")
            break;
        if (lx.cur() == "*")
            parseRowRepeat(lx, rows);
        else
            parseNormalRow(lx, rows);
        if (lx.cur() == ";")
            lx.adv();
        else
            break;
    }

    lx.adv(); // consume ']'
    if (!lx.cur().empty())
        parseFail(kTrailingAfterBracket, lx.pos, true);
    if (rows.empty())
        parseFail(kEmptyArray, 0, false);

    // Pad fill rows up to the longest row.
    size_t maxLen = 0;
    for (const Row& r : rows)
        maxLen = std::max(maxLen, r.cells.size());
    for (Row& r : rows) {
        while (r.fillHas && r.cells.size() < maxLen)
            r.cells.push_back(r.fillVal);
    }
    return rows;
}

// ---------------------------------------------------------------- error rendering

constexpr const char* kMsgEn[] = {
    nullptr,
    "expression must start with [",
    "missing closing ]",
    "row repetition is missing a count",
    "row repetition is missing a valid number",
    "row repetition count must be an integer >= 1",
    "row repetition '*count' must occupy a whole row",
    "the first row cannot be a row repetition",
    "row repetitions cannot be used consecutively",
    "unterminated string literal",
    "string escapes only support \" ' \\",
    "a string literal cannot span lines",
    "unclosed parenthesis expression",
    "incomplete parenthesis expression",
    "division by zero",
    "expected a number inside parentheses",
    "operator in wrong position",
    "parentheses only support numbers and + - * /",
    "range end must be a number",
    "empty range: start must be < end",
    "unexpected '.'",
    "expected a number",
    "unknown literal ",
    "'*' must follow a value or range and cannot stand alone",
    "unexpected character ",
    "range start must be a numeric literal",
    "a fill value cannot carry a repeat suffix",
    "auto-fill is only allowed at the end of a row",
    "missing repeat count",
    "missing a valid repeat count",
    "repeat count must be an integer >= 1",
    "fill and range cannot carry a repeat suffix",
    "arithmetic is only allowed inside parentheses; element-level '*' repeats",
    "expected ',' ';' or ']' after an element",
    "a row has no elements; empty arrays are not supported",
    "trailing content after ]",
    "empty arrays are not supported",
    "Array index >= 32000",
    "missing element before ',' or ';'",
};

std::string renderMessage(const DaError& e, std::string_view name) {
    std::string msg = "scrDefaultArray: ";
    msg += kMsgEn[e.branch];
    if (e.branch == kArrayIndexLimit)
        return msg; // runner-style message: no name/position suffix
    if (e.branch == kUnknownLiteral || e.branch == kUnexpectedChar)
        msg.append(e.detail); // dynamic word / character
    msg += " (";
    msg.append(name);
    if (e.pos > 0) {
        msg += ", position ";
        msg += std::to_string(e.pos);
    }
    msg += ")";
    return msg;
}

// ---------------------------------------------------------------- probe descriptor

// "<rows>|<l0>,<l1>,...|<row0 cells csv>;<row1 cells csv>..."
// reals as %.17g (round-trips through GM8 real()), strings quoted with
// backslash escapes for `,` `;` `|` `\` `"`. Parse failures return
// "ERR|<branch>|<pos|0>|<detail>".
std::string probeDescriptor(std::string_view expr) {
    std::string cleaned = preClean(expr);
    std::vector<Row> rows;
    try {
        rows = parseExpr(cleaned);
    } catch (const DaError& e) {
        std::string out = "ERR|";
        out += std::to_string(e.branch);
        out += '|';
        out += std::to_string(e.pos);
        out += '|';
        out.append(e.detail);
        return out;
    }

    std::string out;
    out += std::to_string(rows.size());
    out += '|';
    for (size_t r = 0; r < rows.size(); ++r) {
        out += std::to_string(rows[r].cells.size());
        if (r + 1 < rows.size())
            out += ',';
    }
    out += '|';
    char num[48];
    for (size_t r = 0; r < rows.size(); ++r) {
        for (size_t c = 0; c < rows[r].cells.size(); ++c) {
            const Elem& e = rows[r].cells[c];
            if (e.isStr) {
                out += '"';
                for (char ch : e.str()) {
                    if (ch == ',' || ch == ';' || ch == '|' || ch == '\\' || ch == '"')
                        out += '\\';
                    out += ch;
                }
                out += '"';
            } else {
                std::snprintf(num, sizeof num, "%.17g", e.num);
                out += num;
            }
            if (c + 1 < rows[r].cells.size())
                out += ',';
        }
        if (r + 1 < rows.size())
            out += ';';
    }
    return out;
}

// ---------------------------------------------------------------- write path

namespace {

#ifdef _DEBUG
void logLine(const char* msg) {
    char dllPath[MAX_PATH] = "?";
    HMODULE self = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&logLine), &self) && self)
        GetModuleFileNameA(self, dllPath, MAX_PATH);
    char path[MAX_PATH];
    std::snprintf(path, MAX_PATH, "%s", dllPath);
    char* slash = std::strrchr(path, '\\');
    if (!slash)
        return;
    std::strcpy(slash + 1, "defaultarray.log");
    HANDLE h = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return;
    DWORD written = 0;
    WriteFile(h, msg, static_cast<DWORD>(std::strlen(msg)), &written, nullptr);
    WriteFile(h, "\r\n", 2, &written, nullptr);
    CloseHandle(h);
}
#else
inline void logLine(const char*) {}
#endif

// TRUE when the INNER write path is unavailable and the export must fall back
// to the marshaled gm:: variable_local_array*_set wrappers.
bool g_fallbackToGm = true;

void showRunnerError(const std::string& msg, bool fatal) {
    // Through the builtin dispatcher: the exact path GML show_error takes, so
    // the errtrace-enhanced report picks it up unchanged.
    gm::GMVALUE args[2];
    args[0].Set(msg.c_str());
    args[1].Set(fatal ? 1.0 : 0.0);
    gm::GMVALUE result;
    gm::core::RunnerCallFunction(gm::CGMAPI::GMAPIGMFunctionTable(gm::id_show_error), args, 2, &result);
}

} // namespace

expReal DefaultArray(GMString name, GMString expr) {
    // Existence guard, identical to the GML script's variable_local_exists
    // (including its "uninitialized reads as 0" behavior on that game setting).
    if (gm::variable_local_exists(gm::CGMVariable(name)))
        return 0.0;

    std::string_view nameView(name, *reinterpret_cast<const std::uint32_t*>(name - 4));

    std::string cleaned = preClean(expr);
    std::vector<Row> rows;
    try {
        rows = parseExpr(cleaned);
    } catch (const DaError& e) {
        showRunnerError(renderMessage(e, nameView), e.fatal);
        return 0.0;
    }

    void* self = gmapi ? gmapi->GetCurrentInstancePtr() : nullptr;
    if (!self)
        return 0.0;

    const int id = da_resolve(name);
    if (id < 0)
        return 0.0;

    if (g_fallbackToGm) {
        const std::string nameStr(nameView);
        if (rows.size() == 1) {
            for (size_t i = 0; i < rows[0].cells.size(); ++i) {
                const Elem& e = rows[0].cells[i];
                if (e.isStr)
                    gm::variable_local_array_set(gm::CGMVariable(nameStr), static_cast<int>(i),
                                                 gm::CGMVariable(std::string(e.str())));
                else
                    gm::variable_local_array_set(gm::CGMVariable(nameStr), static_cast<int>(i),
                                                 gm::CGMVariable(e.num));
            }
        } else {
            for (size_t r = 0; r < rows.size(); ++r)
                for (size_t c = 0; c < rows[r].cells.size(); ++c) {
                    const Elem& e = rows[r].cells[c];
                    if (e.isStr)
                        gm::variable_local_array2_set(gm::CGMVariable(nameStr), static_cast<int>(r),
                                                      static_cast<int>(c),
                                                      gm::CGMVariable(std::string(e.str())));
                    else
                        gm::variable_local_array2_set(gm::CGMVariable(nameStr), static_cast<int>(r),
                                                      static_cast<int>(c), gm::CGMVariable(e.num));
                }
        }
        return 1.0;
    }

    // Direct write inner: one call per element, storage semantics inherited
    // from the stock builtins (including the "single index 0 stored as scalar"
    // quirk, since the inner is the code that produces it).
    gm::GMVALUE nameRV{};
    nameRV.type = gm::VT_STRING;
    nameRV.string = name;
    gm::GMVALUE value{};
    const char* tmpStr = nullptr;

    auto writeFlat = [&](int flat, const Elem& e) {
        if (e.isStr) {
            gm::core::DelphiStringSetFromPChar(std::string(e.str()).c_str(), &tmpStr);
            value.type = gm::VT_STRING;
            value.string = tmpStr;
        } else {
            value.type = gm::VT_REAL;
            value.real = e.num;
        }
        da_call_inner(self, id, flat, &value, &nameRV);
        if (e.isStr)
            gm::core::DelphiStringClear(&tmpStr);
    };

    if (rows.size() == 1) {
        for (size_t i = 0; i < rows[0].cells.size(); ++i)
            writeFlat(static_cast<int>(i), rows[0].cells[i]);
    } else {
        for (size_t r = 0; r < rows.size(); ++r)
            for (size_t c = 0; c < rows[r].cells.size(); ++c)
                writeFlat(static_cast<int>(r) * kMaxDim + static_cast<int>(c), rows[r].cells[c]);
    }
    return 1.0;
}

expString DefaultArrayProbe(GMString expr) {
    GMReturnString = probeDescriptor(std::string_view(expr));
    return GMReturnString.c_str();
}

// ---------------------------------------------------------------- install

namespace defaultarray {

bool Install() {
    g_daInnerWrite = nullptr;
    g_daResolveEntry = nullptr;
    g_fallbackToGm = true;

    g_daResolveEntry = gm80hook::base() + gm80hook::RVA_VarNameResolve;

    if (std::memcmp(gm80hook::base() + gm80hook::RVA_INNER_VarLocalSet,
                    gm80hook::SIG_INNER_VarLocalSet,
                    sizeof gm80hook::SIG_INNER_VarLocalSet) != 0) {
        char text[160];
        std::snprintf(text, sizeof text,
                      "defaultarray: INNER signature mismatch at rva 0x%X, using gm:: fallback writes.",
                      gm80hook::RVA_INNER_VarLocalSet);
        logLine(text);
        return false;
    }

    g_daInnerWrite = gm80hook::base() + gm80hook::RVA_INNER_VarLocalSet;
    g_fallbackToGm = false;
    logLine("defaultarray: installed (direct write inner).");
    return true;
}

void Uninstall() {
    g_daInnerWrite = nullptr;
    g_daResolveEntry = nullptr;
    g_fallbackToGm = true;
    logLine("defaultarray: uninstalled.");
}

} // namespace defaultarray
