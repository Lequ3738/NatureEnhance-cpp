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

// scrDefaultArray 的 C++ 本体：DSL 数组初始化。语法以游戏仓脚本的文档头为准，本文件逐特性对齐。
// 报错文案用英文：原生 show_error 对话框按 UTF-8 显示会乱码；位置按 UTF-8 码点计。
// force 模式（fx_set_array 用）跳过存在性检查、拒绝字符串元素，写 = 出生 + 覆盖。
// 行列达到 32000 时中止，报非致命 "Array index >= 32000"；GML 版会连事件一起中止。

// ---------------------------------------------------------------- asm 桥

// 内联汇编只能按 C 链接名取符号，C++ 名字修饰后取不到。
extern "C" void* g_daInnerWrite = nullptr;   // INNER_variable_local_set

// INNER_variable_local_set 的 ABI：self=eax、id=edx、flat=ecx、名字块=ebx、
// 值 RValue 压栈、被调方清栈。EBX 必须指向可写内存——内层会把该块的类型字节置 1。
extern "C" __declspec(naked) void __cdecl da_call_inner(void* self, int id, int flat,
    void* valueRV, void* nameBlock)
{
    __asm
    {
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

// ---------------------------------------------------------------- 错误分支

// 每个枚举项对应 scrDefaultArray 的一个报错点，按源码顺序；探针报分支号，差分台架不依赖文案。
enum
{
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
    // 37 不是语法错误：解析中行列触到 runner 的 32000 上限（GML 版在数组 VM 里崩）。
    kArrayIndexLimit = 37,
    // 元素位置出现 ',' 或 ';'：行首或连续分隔符。
    kLeadingSeparator = 38,
    // 仅 force 模式：字符串元素，调用方已声明存储只放数字。
    kStringElement = 39,
};

constexpr int kMaxDim = 32000; // GM8 array index limit per dimension

struct DaError
{
    int branch;
    int pos;              // 1-based code point; 0 when the branch has none
    bool fatal = true;
    std::string detail;   // dynamic part of branches 22/24 (raw text)
};

[[noreturn]] void parseFail(int branch, int pos, bool hasPos, std::string detail = std::string())
{
    throw DaError{branch, hasPos ? pos : 0, true, std::move(detail)};
}

[[noreturn]] void failDimLimit()
{
    throw DaError{kArrayIndexLimit, 0, false, std::string()};
}

// ---------------------------------------------------------------- 词法

struct Lexer
{
    std::string_view s;
    size_t pos = 1;   // 1-based code point position of the cursor (GML _p)
    size_t byte = 0;  // byte offset of the cursor

    static size_t cpLenAt(std::string_view v, size_t b)
    {
        unsigned char lead = static_cast<unsigned char>(v[b]);
        size_t n;
        if (lead < 0x80)
            n = 1;
        else if ((lead & 0xE0) == 0xC0)
            n = 2;
        else if ((lead & 0xF0) == 0xE0)
            n = 3;
        else if ((lead & 0xF8) == 0xF0)
            n = 4;
        else
            n = 1;
        if (b + n > v.size())
            n = v.size() - b;
        return n;
    }

    std::string_view cur() const
    {
        if (byte >= s.size())
            return {};
        return s.substr(byte, cpLenAt(s, byte));
    }

    void adv()
    {
        if (byte < s.size())
        {
            byte += cpLenAt(s, byte);
            pos += 1;
        }
    }

    // 字节级预读：文法里的前瞻只比 ASCII，多字节序列的后续字节不会是 ASCII。
    char byteAt(size_t b) const
    {
        return b < s.size() ? s[b] : '\0';
    }
    char curByte() const
    {
        return byteAt(byte);
    }
    char peekByte(size_t k) const
    {
        return byteAt(byte + k);
    }

    static bool isDigitByte(char c)
    {
        return c >= '0' && c <= '9';
    }
    bool isDigit() const
    {
        return isDigitByte(curByte());
    }

    // 把已消费的 token 字节转成实数，对齐 GM8 real() 的 token 形态：可选符号、数字、可选小数。
    static double numberFrom(std::string_view range)
    {
        const char* b = range.data();
        const char* e = b + range.size();
        if (b < e && *b == '+')
            ++b;
        bool neg = b < e && *b == '-';
        const char* d = neg ? b + 1 : b;
        double v = 0.0;
        if (d < e && *d == '.')
        {
            char buf[64];
            size_t n = static_cast<size_t>(e - d);
            if (n + 2 <= sizeof buf)
            {
                size_t w = 0;
                if (neg)
                    buf[w++] = '-';
                buf[w++] = '0';
                std::memcpy(buf + w, d, n);
                std::from_chars(buf, buf + w + n, v);
            }
            else
            {
                std::string t;
                t.reserve(n + 2);
                if (neg)
                    t.push_back('-');
                t.push_back('0');
                t.append(d, e);
                std::from_chars(t.data(), t.data() + t.size(), v);
            }
        }
        else
        {
            auto r = std::from_chars(b, e, v);
            if (r.ec == std::errc::result_out_of_range)
                v = 0.0; // 309+ digit literals; not a corpus-reachable shape
        }
        return v;
    }

    // 光标处已消费的 [-]数字 token。
    double numberSince(size_t start) const
    {
        return numberFrom(s.substr(start, byte - start));
    }
};

// ---------------------------------------------------------------- 值

struct Elem
{
    bool isStr = false;
    bool ownStr = false; // true -> decoded owns the bytes, false -> view
    double num = 0.0;
    std::string_view view{};
    std::string decoded;

    std::string_view str() const
    {
        return ownStr ? std::string_view(decoded) : view;
    }

    static Elem fromNum(double v)
    {
        Elem e;
        e.num = v;
        return e;
    }
};

struct Row
{
    std::vector<Elem> cells;
    bool fillHas = false;
    Elem fillVal{};
    bool isRep = false;
};

// ---------------------------------------------------------------- 预清洗

// 去空白与 // 注释，保留引号字面量（含转义对）逐字节不变。
std::string preClean(std::string_view in)
{
    std::string out;
    out.reserve(in.size());
    char q = 0;
    size_t i = 0;
    while (i < in.size())
    {
        size_t cs = Lexer::cpLenAt(in, i);
        char c = in[i];
        if (q)
        {
            out.append(in.substr(i, cs));
            if (c == '\\')
            {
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
        if (c == '"' || c == '\'')
        {
            q = c;
            out.append(in.substr(i, cs));
        }
        else if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
        {
            // 丢弃
        }
        else if (c == '/' && i + 1 < in.size() && in[i + 1] == '/')
        {
            i += cs;
            while (i < in.size() && in[i] != '\r' && in[i] != '\n')
                i += 1;
            if (i < in.size())
                i += 1; // 消费换行
            continue;
        }
        else
        {
            out.append(in.substr(i, cs));
        }
        i += cs;
    }
    return out;
}

// ---------------------------------------------------------------- 语法

void emitCell(Row& row, Elem e)
{
    if (row.cells.size() >= static_cast<size_t>(kMaxDim))
        failDimLimit();
    row.cells.push_back(std::move(e));
}

// 前导 '*' 后的行重复次数；分支：行重复缺少次数 / 缺少有效数字 / 次数须为不小于 1 的整数。
void scanRowRepeatCount(Lexer& lx, double& outCnt)
{
    if (!(lx.curByte() == '-' || lx.isDigit()))
        parseFail(kRowRepMissingCount, lx.pos, true);
    size_t start = lx.byte;
    bool hasDig = false;
    if (lx.curByte() == '-')
        lx.adv();
    while (lx.isDigit())
    {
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

// 元素的 '*' 重复次数：形态同上，分支不同。
// 缺少重复次数 / 缺少有效重复次数 / 重复次数须为不小于 1 的整数.
double scanRepeatCount(Lexer& lx)
{
    if (!(lx.curByte() == '-' || lx.isDigit()))
        parseFail(kRepeatMissingCount, lx.pos, true);
    size_t start = lx.byte;
    bool hasDig = false;
    if (lx.curByte() == '-')
        lx.adv();
    while (lx.isDigit())
    {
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

// '..' 后的区间终点；分支：范围终点须是数字。
double scanRangeEnd(Lexer& lx)
{
    if (!(lx.curByte() == '-' || lx.isDigit()))
        parseFail(kRangeEndNotNumber, lx.pos, true);
    size_t start = lx.byte;
    bool hasDig = false;
    if (lx.curByte() == '-')
        lx.adv();
    while (lx.isDigit())
    {
        hasDig = true;
        lx.adv();
    }
    if (!hasDig)
        parseFail(kRangeEndNotNumber, lx.pos, true);
    return lx.numberSince(start);
}

double parenApply(char op, double a, double b, int pos)
{
    switch (op)
    {
        case '+': return a + b;
        case '-': return a - b;
        case '*': return a * b;
        default:
            if (b == 0)
                parseFail(kDivByZero, pos, true);
            return a / b;
    }
}

// 括号内四则运算，双栈求值；含 token 怪癖：丢弃前导 '+'、接受 ".5"、拒绝 "-.5"/"+.5"（数字标志只数整数位）。
double parseParen(Lexer& lx)
{
    lx.adv(); // 消费 '('
    std::vector<double> ov;
    std::vector<char> os;
    bool expectVal = true;
    while (true)
    {
        if (lx.cur().empty())
            parseFail(kParenUnclosed, lx.pos, true);
        char c = lx.curByte();
        if (c == ')')
        {
            bool closedNested = false;
            while (!os.empty())
            {
                char op = os.back();
                if (op == '(')
                {
                    os.pop_back();
                    closedNested = true;
                    break;
                }
                os.pop_back();
                if (op == 'n')
                {
                    // 一元负号作用于刚完成的值。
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
        if (c == '(')
        {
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
        else if (c == '-' || c == '+')
        {
            if (expectVal)
            {
                if (lx.peekByte(1) == '(')
                {
                    // 一元符号作用于子括号：-(...) / +(...)。
                    if (c == '-')
                        os.push_back('n');
                    lx.adv(); // 消费符号，'(' 下一轮处理
                    continue;
                }
                isNum = true;
            }
        }
        if (isNum)
        {
            size_t start = lx.byte;
            bool hasDig = false;
            if (c == '-' || c == '+' || c == '.')
                lx.adv(); // sign / leading dot only - never the first digit
            while (lx.isDigit())
            {
                hasDig = true;
                lx.adv();
            }
            if (lx.curByte() == '.' && Lexer::isDigitByte(lx.peekByte(1)))
            {
                lx.adv();
                while (lx.isDigit())
                {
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
        if (c == '+' || c == '-' || c == '*' || c == '/')
        {
            if (expectVal)
                parseFail(kOperatorMisplaced, lx.pos, true);
            int pb = (c == '*' || c == '/') ? 2 : 1;
            while (!os.empty() && os.back() != '(' && os.back() != 'n')
            {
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

// 引号字面量，支持 \" \' \\ 转义。无转义时零拷贝，值是清理缓冲的视图。
Elem parseStringLiteral(Lexer& lx)
{
    char q = lx.curByte();
    lx.adv();
    size_t start = lx.byte;
    std::string decoded;
    bool anyEscape = false;
    while (true)
    {
        if (lx.cur().empty())
            parseFail(kStringUnterminated, lx.pos, true);
        char c = lx.curByte();
        if (c == '\\')
        {
            if (lx.byte + 1 >= lx.s.size())
                parseFail(kStringUnterminated, lx.pos, true);
            char c2 = lx.peekByte(1);
            if (c2 != '"' && c2 != '\'' && c2 != '\\')
                parseFail(kStringBadEscape, lx.pos, true);
            if (!anyEscape)
            {
                decoded.assign(lx.s.substr(start, lx.byte - start));
                anyEscape = true;
            }
            decoded.push_back(c2);
            lx.adv();
            lx.adv();
        }
        else if (c == q)
        {
            lx.adv();
            Elem e;
            e.isStr = true;
            if (anyEscape)
            {
                e.ownStr = true;
                e.decoded = std::move(decoded);
            }
            else
            {
                e.view = lx.s.substr(start, lx.byte - start - 1);
            }
            return e;
        }
        else if (c == '\r' || c == '\n')
        {
            parseFail(kStringNewline, lx.pos, true);
        }
        else
        {
            if (anyEscape)
                decoded.append(lx.cur()); // zero-copy window closed above
            lx.adv();
        }
    }
}

void parseRowRepeat(Lexer& lx, std::vector<Row>& rows)
{
    lx.adv(); // 消费 '*'
    double cnt = 0;
    scanRowRepeatCount(lx, cnt);
    if (!(lx.cur() == ";" || lx.cur() == "]"))
        parseFail(kRowRepNotAlone, lx.pos, true);
    if (rows.empty())
        parseFail(kRowRepFirstRow, 0, false);
    if (rows.back().isRep)
        parseFail(kRowRepConsecutive, 0, false);
    int n = static_cast<int>(cnt);
    for (int k = 1; k < n; ++k)
    {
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

void parseNormalRow(Lexer& lx, std::vector<Row>& rows)
{
    Row row;
    bool hasFill = false;
    Elem fillVal{};
    while (true)
    {
        if (lx.cur().empty())
            parseFail(kMissingCloseBracket, lx.pos, true);
        std::string_view c = lx.cur();
        if (c == "," || c == ";" || c == "]")
            break;

        // ===== 单个元素 =====
        size_t seqStart = row.cells.size();
        bool fillJustSet = false;
        bool seqDone = false;
        Elem val{};
        int atom = -1; // 0 number, 1 string, 2 word, 3 paren - range/fill gate

        if (lx.curByte() == '"' || lx.curByte() == '\'')
        {
            val = parseStringLiteral(lx);
            atom = 1;
        }
        else if (lx.curByte() == '(')
        {
            val = Elem::fromNum(parseParen(lx));
            atom = 3;
        }
        else if (lx.curByte() == '.')
        {
            // '..' 前缀的区间（起点省略）或 .5 小数
            if (lx.peekByte(1) == '.')
            {
                lx.adv();
                lx.adv();
                double end = scanRangeEnd(lx);
                if (end < 0)
                    parseFail(kEmptyRange, 0, false);
                // 闭区间：0..end 含终点，个数 = end + 1（与注解长度修饰同一口径，2026-12-07）
                long long rng = static_cast<long long>(std::floor(end)) + 1;
                for (long long i = 0; i < rng; ++i)
                    emitCell(row, Elem::fromNum(static_cast<double>(i)));
                seqDone = true;
            }
            else if (Lexer::isDigitByte(lx.peekByte(1)))
            {
                size_t start = lx.byte; // range starts at the '.', numberFrom prepends the 0
                lx.adv();
                while (lx.isDigit())
                    lx.adv();
                val = Elem::fromNum(lx.numberSince(start));
                atom = 0;
            }
            else
            {
                parseFail(kUnexpectedDot, lx.pos, true);
            }
        }
        else if (lx.curByte() == '-' || lx.curByte() == '+' || lx.isDigit())
        {
            size_t start = lx.byte;
            bool hasDig = false;
            if (lx.curByte() == '-' || lx.curByte() == '+')
                lx.adv();
            while (lx.isDigit())
            {
                hasDig = true;
                lx.adv();
            }
            if (lx.curByte() == '.' && Lexer::isDigitByte(lx.peekByte(1)))
            {
                lx.adv();
                while (lx.isDigit())
                {
                    hasDig = true; // a fraction counts: "-.5" is a valid number
                    lx.adv();
                }
            }
            if (!hasDig)
                parseFail(kExpectDigit, lx.pos, true);
            val = Elem::fromNum(lx.numberSince(start));
            atom = 0;
        }
        else if (lx.curByte() >= 'a' && lx.curByte() <= 'z')
        {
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
        }
        else if (lx.curByte() == '*')
        {
            parseFail(kLoneStar, lx.pos, true);
        }
        else
        {
            parseFail(kUnexpectedChar, lx.pos, true, std::string(c));
        }

        // ===== 区间或填充（只有数字原子能区间） =====
        if (!seqDone && lx.curByte() == '.' && lx.peekByte(1) == '.')
        {
            lx.adv();
            lx.adv();
            bool isNum = lx.curByte() == '-' || lx.isDigit();
            if (atom == 0 && isNum)
            {
                double end = scanRangeEnd(lx);
                if (val.num > end)
                    parseFail(kEmptyRange, 0, false);
                // 闭区间：start..end 含两端，个数 = floor(end - start) + 1（2026-12-07 改）
                long long rng = static_cast<long long>(std::floor(end - val.num)) + 1;
                for (long long i = 0; i < rng; ++i)
                    emitCell(row, Elem::fromNum(val.num + static_cast<double>(i)));
                seqDone = true;
            }
            else
            {
                if (isNum)
                    parseFail(kRangeStartNotNumber, lx.pos, true);
                hasFill = true;
                fillVal = val;
                fillJustSet = true;
            }
        }
        if (!seqDone)
            emitCell(row, val);

        // ===== 重复后缀 =====
        if (fillJustSet)
        {
            if (lx.curByte() == '*')
                parseFail(kFillWithRepeat, lx.pos, true);
            if (!(lx.cur() == ";" || lx.cur() == "]"))
                parseFail(kFillNotLineEnd, lx.pos, true);
        }
        else if (lx.curByte() == '*')
        {
            lx.adv();
            double cnt = scanRepeatCount(lx);
            size_t seqLen = row.cells.size() - seqStart;
            for (int t = 1; t < static_cast<int>(cnt); t += 1)
                for (size_t i = 0; i < seqLen; ++i)
                    emitCell(row, row.cells[seqStart + i]);
            if (lx.curByte() == '.' && lx.peekByte(1) == '.')
                parseFail(kFillRangeWithRepeat, lx.pos, true);
        }

        // ===== 元素分隔符 =====
        if (lx.cur().empty())
            parseFail(kMissingCloseBracket, lx.pos, true);
        c = lx.cur();
        if (c == ",")
        {
            lx.adv();
            continue;
        }
        if (c == ";" || c == "]")
            break;
        if (c == "+" || c == "-" || c == "*" || c == "/")
            parseFail(kArithOutsideParen, lx.pos, true);
        parseFail(kExpectSeparator, lx.pos, true);
    }

    if (row.cells.empty())
    {
        // 只有分隔符能走到这里（EOF 和 ']' 已提前退出），即行首或连续 ',' / ';'。
        parseFail(kLeadingSeparator, lx.pos, true);
    }
    row.fillHas = hasFill;
    row.fillVal = fillVal;
    row.isRep = false;
    rows.push_back(std::move(row));
}

// 完整文法：'[' 行 ']' 加输入结束与填充规则。cleaned 必须活过返回的 rows：字符串元素可能引用它的字节。
std::vector<Row> parseExpr(std::string_view cleaned)
{
    Lexer lx{cleaned};
    std::vector<Row> rows;

    if (lx.cur() != "[")
        parseFail(kExpectedBracket, lx.pos, true);
    lx.adv();

    while (true)
    {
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

    lx.adv(); // 消费 ']'
    if (!lx.cur().empty())
        parseFail(kTrailingAfterBracket, lx.pos, true);
    if (rows.empty())
        parseFail(kEmptyArray, 0, false);

    // 填充行补齐到最长行。
    size_t maxLen = 0;
    for (const Row& r : rows)
        maxLen = std::max(maxLen, r.cells.size());
    for (Row& r : rows)
    {
        while (r.fillHas && r.cells.size() < maxLen)
            r.cells.push_back(r.fillVal);
    }
    return rows;
}

// ---------------------------------------------------------------- 错误文案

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
    "empty range: start must be <= end",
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
    "array elements must be numeric",
};

std::string renderMessage(const DaError& e, std::string_view name, bool force)
{
    std::string msg = force ? "fx_set_array: " : "scrDefaultArray: ";
    msg += kMsgEn[e.branch];
    if (e.branch == kArrayIndexLimit)
        return msg; // runner-style message: no name/position suffix
    if (e.branch == kUnknownLiteral || e.branch == kUnexpectedChar)
        msg.append(e.detail); // dynamic word / character
    msg += " (";
    msg.append(name);
    if (e.pos > 0)
    {
        msg += ", position ";
        msg += std::to_string(e.pos);
    }
    msg += ")";
    return msg;
}

// ---------------------------------------------------------------- 探针描述

// 探针输出："<行数>|<各行长度>|<逐行单元格>"；实数 %.17g，字符串转义 `,` `;` `|` `\` `"`。
// 解析失败返回 "ERR|<分支>|<位置>|<细节>"。
std::string probeDescriptor(std::string_view expr)
{
    std::string cleaned = preClean(expr);
    std::vector<Row> rows;
    try
    {
        rows = parseExpr(cleaned);
    }
    catch (const DaError& e)
    {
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
    for (size_t r = 0; r < rows.size(); ++r)
    {
        out += std::to_string(rows[r].cells.size());
        if (r + 1 < rows.size())
            out += ',';
    }
    out += '|';
    char num[48];
    for (size_t r = 0; r < rows.size(); ++r)
    {
        for (size_t c = 0; c < rows[r].cells.size(); ++c)
        {
            const Elem& e = rows[r].cells[c];
            if (e.isStr)
            {
                out += '"';
                for (char ch : e.str())
                {
                    if (ch == ',' || ch == ';' || ch == '|' || ch == '\\' || ch == '"')
                        out += '\\';
                    out += ch;
                }
                out += '"';
            }
            else
            {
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

// ---------------------------------------------------------------- 写出

namespace
{

    void showRunnerError(const std::string& msg, bool fatal)
    {
        // 走内建分派器，与 GML show_error 同一条路，errtrace 能接住。
        gm::GMVALUE args[2];
        args[0].Set(msg.c_str());
        args[1].Set(fatal ? 1.0 : 0.0);
        gm::GMVALUE result;
        gm::core::RunnerCallFunction(gm::CGMAPI::GMAPIGMFunctionTable(gm::id_show_error), args, 2,
            &result);
    }

    // 写一格：字符串先转 Delphi 串，写完立即释放。
    void WriteCell(void* self, int id, int flat, const Elem& e, gm::GMVALUE& nameRV)
    {
        gm::GMVALUE value{};
        const char* tmpStr = nullptr;
        if (e.isStr)
        {
            gm::core::DelphiStringSetFromPChar(std::string(e.str()).c_str(), &tmpStr);
            value.type = gm::VT_STRING;
            value.string = tmpStr;
        }
        else
        {
            value.type = gm::VT_REAL;
            value.real = e.num;
        }
        da_call_inner(self, id, flat, &value, &nameRV);
        if (e.isStr)
            gm::core::DelphiStringClear(&tmpStr);
    }

} // namespace

expReal DefaultArray(GMString name, GMString expr, GMReal force)
{
    if (g_daInnerWrite == nullptr)
        return 0.0;  // 内层签名不符时导出停用，不做替代写出

    // 存在性检查同 GML 的 variable_local_exists；force 模式无条件写 = 出生 + 覆盖。
    if (force < 0.5 && gm::variable_local_exists(gm::CGMVariable(name)))
        return 0.0;

    std::string_view nameView(name, *reinterpret_cast<const std::uint32_t*>(name - 4));

    std::string cleaned = preClean(expr);
    std::vector<Row> rows;
    try
    {
        rows = parseExpr(cleaned);
        if (force >= 0.5)
        {
            for (const Row& r : rows)
                for (const Elem& e : r.cells)
                    if (e.isStr)
                        parseFail(kStringElement, 0, false);
        }
    }
    catch (const DaError& e)
    {
        showRunnerError(renderMessage(e, nameView, force >= 0.5), e.fatal);
        return 0.0;
    }

    void* self = gmapi ? gmapi->GetCurrentInstancePtr() : nullptr;
    if (!self)
        return 0.0;

    const int id = gmapi->GetSymbolID(name);
    if (id < 10000)
        return 0.0;

    // 直写内层：每格一次调用，存储语义继承自内建（含「单下标 0 存成标量」的怪癖）。
    gm::GMVALUE nameRV{};
    nameRV.type = gm::VT_STRING;
    nameRV.string = name;

    if (rows.size() == 1)
    {
        for (size_t i = 0; i < rows[0].cells.size(); ++i)
            WriteCell(self, id, static_cast<int>(i), rows[0].cells[i], nameRV);
    }
    else
    {
        for (size_t r = 0; r < rows.size(); ++r)
            for (size_t c = 0; c < rows[r].cells.size(); ++c)
                WriteCell(self, id, static_cast<int>(r) * kMaxDim + static_cast<int>(c),
                    rows[r].cells[c], nameRV);
    }
    return 1.0;
}

expString DefaultArrayProbe(GMString expr)
{
    GMReturnString = probeDescriptor(std::string_view(expr));
    return GMReturnString.c_str();
}

// ---------------------------------------------------------------- 安装

namespace defaultarray
{

    bool Install()
    {
        g_daInnerWrite = gm80hook::base() + gm80hook::RVA_INNER_VarLocalSet;
        gm80hook::LogLine("defaultarray.log", "installed.");
        return true;
    }

    void Uninstall()
    {
        g_daInnerWrite = nullptr;
        gm80hook::LogLine("defaultarray.log", "uninstalled.");
    }

} // namespace defaultarray
