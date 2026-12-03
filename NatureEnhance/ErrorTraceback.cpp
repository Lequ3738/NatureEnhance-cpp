#include "ErrorTraceback.h"
#include "Main.h"
#include "RunnerHook.h"
#include "json.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>

#include <windows.h>

// GM8.0 报错增强：runner 组装错误文本时会丢掉调用点信息——脚本栈只前置 "In script <名字>:"，
// 内建函数（ds_* 等）直接调 ShowError 时连位置都没有。分派路径被挂钩维护 (codeObj, pos, funcId)
// 影子栈，补回行号、位置、源码行与完整脚本链。

namespace errtrace
{

    using gm80hook::base;

    // ---------------------------------------------------------------- 影子栈

    struct Frame
    {
        std::uint32_t codeObj; // code object the call site lives in ([ctx+0xC])
        std::uint32_t pos;     // 1-based char position of the call site
        std::uint32_t funcId;  // id of what the frame calls ([callNode+4])
    };

    constexpr int kMaxFrames = 256;

    static Frame g_frames[kMaxFrames];
    static int g_depth = 0; // counts every active call frame, even past kMaxFrames
    static bool g_installed = false;
    static bool g_busy = false; // true while the ShowError hook composes its text

    // ---------------------------------------------------------------- asm 可见符号

    extern "C" {
    void* g_fnLStrCatN = nullptr;     // runner LStrCatN
    void* g_fnSourceDecompress = nullptr;     // runner code-source decompressor
    void* g_callOpOrig = nullptr;     // thunks back into the original functions
    void* g_showErrOrig = nullptr;
    void* g_sinkOrig = nullptr;
    }

    // 安装时解析一次（实现地址固定）；内建表本身在报错时再读，runner 可能在初始化时重设。
    static std::uintptr_t g_fnShowErrorImpl = 0;

    // ---------------------------------------------------------------- 构造字符串

    // Delphi 字面量风格 AnsiString：引用计数 -1 永不释放，runner 拷贝时无需回收。
    template <std::size_t N>
    struct FakeStr
    {
        long ref = -1;
        long len = 0;
        char data[N] = {};
    };

    static FakeStr<64> g_linePiece;  // " (line N, position P)"
    static FakeStr<16> g_undefName;  // "<undefined>"
    static FakeStr<16384> g_block;   // full "Error in code ..." block
    static FakeStr<32768> g_finalText; // full display text with the event header rewritten

    // 调用链离开事件代码时的非脚本帧，显示时拼进 "for object X:" 头行。
    static Frame g_eventLoc = {0, 0, 0};
    static bool g_pendingEventLoc = false;

    // ---------------------------------------------------------------- runner 助手

    static char** ErrBufVar()
    {
        // *RVA_ErrBufVarPtr 是错误文本 AnsiString 变量的地址。
        auto slot = reinterpret_cast<char** volatile*>(base() + gm80hook::RVA_ErrBufVarPtr);
        return reinterpret_cast<char**>(*slot);
    }

    // LStrCatN(&目标变量, 段数, 各段)：目标 := 各段按文本顺序拼接。
    // runner ABI 把段数放 edx、各段压栈；被调方自己清栈（lea esp,[esp+edx*4] 后 jmp），
    // 这里不能再清，否则栈被清两遍。
    __declspec(naked) static void __cdecl catCall(void* destVar, int count, void* const* sources)
    {
        __asm
        {
            push ebx
            push esi
            push edi
            mov  eax, [esp + 16]      ; destVar
            mov  esi, [esp + 20]      ; count
            mov  edi, [esp + 24]      ; sources
            xor  ecx, ecx
        pushLoop:
            cmp  ecx, esi
            jae  pushedAll
            push dword ptr [edi + ecx * 4]
            inc  ecx
            jmp  pushLoop
        pushedAll:
            mov  edx, esi
            call dword ptr [g_fnLStrCatN]
            pop  edi
            pop  esi
            pop  ebx
            ret
        }
    }

    // 存的源码是压缩流，经 runner 自己的解压器写进它管理的 AnsiString 槽（每次调用先清）。
    static void* g_sourceVar = nullptr;

    __declspec(naked) static void __cdecl decompressSource(const void* codeObj, void* outVar)
    {
        __asm
        {
            mov  eax, [esp + 4]       ; codeObj
            mov  edx, [esp + 8]       ; &AnsiString var
            call dword ptr [g_fnSourceDecompress]
            ret
        }
    }

    static bool sourceOf(std::uint32_t codeObj, const char** outSrc, long* outLen)
    {
        if (!codeObj || !g_fnSourceDecompress)
            return false;
        __try
        {
            decompressSource(reinterpret_cast<const void*>(codeObj), &g_sourceVar);
        } __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
        const char* src = *reinterpret_cast<char* volatile*>(&g_sourceVar);
        if (!src)
            return false;
        long len = *reinterpret_cast<const long*>(src - 4);
        if (len < 0)
            return false;
        *outSrc = src;
        *outLen = len;
        return true;
    }

    struct LineCol
    {
        int line;
        int col;
    };

    // 对齐 runner 的计数：CR 必断行；LF 只在前一字节不是 CR 时断行。col 即报告的 "at position"。
    static LineCol lineAt(const char* src, long len, std::uint32_t pos)
    {
        LineCol lc = {1, 0};
        if (!src || len <= 0)
            return lc;
        if (pos < 1)
            pos = 1;
        if (pos > static_cast<std::uint32_t>(len))
            pos = len;
        for (long i = 1; i <= static_cast<long>(pos); ++i)
        {
            unsigned char c = static_cast<unsigned char>(src[i - 1]);
            if (c == 0x0D ||
                (c == 0x0A && (i == 1 || static_cast<unsigned char>(src[i - 2]) != 0x0D)))
            {
                ++lc.line;
                lc.col = 0;
            }
            else
            {
                ++lc.col;
            }
        }
        return lc;
    }

    static long copySourceLine(const char* src, long len, std::uint32_t pos, char* dst,
        std::size_t cap)
    {
        if (pos < 1)
            pos = 1;
        if (pos > static_cast<std::uint32_t>(len))
            pos = len;
        long b = static_cast<long>(pos) - 1;
        while (b > 0 && src[b - 1] != 0x0D && src[b - 1] != 0x0A)
            --b;
        long e = static_cast<long>(pos) - 1;
        while (e < len && src[e] != 0x0D && src[e] != 0x0A)
            ++e;
        long n = e - b;
        if (static_cast<std::size_t>(n) > cap - 1)
            n = static_cast<long>(cap) - 1;
        std::memcpy(dst, src + b, n);
        dst[n] = 0;
        return n;
    }

    static int scriptCount()
    {
        return *reinterpret_cast<int volatile*>(base() + gm80hook::RVA_ScriptCount);
    }

    static const char* scriptNameAt(int idx)
    {
        auto names = *reinterpret_cast<std::uintptr_t volatile*>(base() +
            gm80hook::RVA_ScriptNameArray);
        if (!names || idx < 0 || idx >= scriptCount())
            return nullptr;
        return *reinterpret_cast<const char* volatile*>(names + static_cast<std::uintptr_t>(idx) *
            4);
    }

    // 找出存储的代码对象等于 codeObj 的脚本；事件动作、execute_string 文本等返回 -1。
    // [res+8] 就是代码对象本身，没有额外间接。
    static int scriptIndexOfCodeObj(std::uint32_t codeObj)
    {
        if (!codeObj)
            return -1;
        int count = scriptCount();
        if (count <= 0)
            return -1;
        auto resArr = *reinterpret_cast<std::uintptr_t volatile*>(base() +
            gm80hook::RVA_ScriptResArray);
        if (!resArr)
            return -1;
        for (int i = 0; i < count; ++i)
        {
            auto res = *reinterpret_cast<std::uint32_t volatile*>(resArr +
                static_cast<std::uintptr_t>(i) * 4);
            if (!res)
                continue;
            auto code = *reinterpret_cast<std::uint32_t volatile*>(
                static_cast<std::uintptr_t>(res) + gm80hook::OFF_ScriptResCode);
            if (code == codeObj)
                return i;
        }
        return -1;
    }

    // ---------------------------------------------------------------- 调用点影子栈

    static void PrependScriptFrame(unsigned scriptIdx, std::uint32_t codeObj,
        std::uint32_t callPos);

    extern "C" void __cdecl errtraceCallOpEnter(const unsigned* saved)
    {
        // saved[0]=eax(ctx)、saved[1]=edx(callNode)、saved[2]=ecx(result)
        ++g_depth;
        if (g_depth > kMaxFrames)
            return;

        Frame f = {0, 0, 0};
        __try
        {
            std::uintptr_t ctx = saved[0];
            std::uintptr_t node = saved[1];
            if (ctx && node)
            {
                f.codeObj = *reinterpret_cast<std::uint32_t*>(ctx + gm80hook::OFF_CtxCodeObj);
                f.pos = *reinterpret_cast<std::uint32_t*>(node + gm80hook::OFF_NodePos);
                f.funcId = *reinterpret_cast<std::uint32_t*>(node + gm80hook::OFF_NodeFuncId);
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            f = Frame{0, 0, 0};
        }
        g_frames[g_depth - 1] = f;
    }

    // 分派返回 -1 表示调用失败。脚本调用（funcId 100000..499999）据此前置
    // "In script <名字> (line N, position P):"，刚弹出的帧带着准确调用点。
    extern "C" void __cdecl errtraceCallOpLeave(unsigned retval)
    {
        if (g_depth <= 0)
            return;
        --g_depth;

        if (retval != 0xFFFFFFFFu)
            return;
        if (g_depth >= kMaxFrames)
            return; // 溢出路径没有写槽

        Frame f = g_frames[g_depth];
        if (f.funcId < gm80hook::FID_SCRIPT_BASE || f.funcId >= gm80hook::FID_EXT_BASE)
            return;

        __try
        {
            PrependScriptFrame(f.funcId - gm80hook::FID_SCRIPT_BASE, f.codeObj, f.pos);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
    }

    __declspec(naked) static void CallOpDetour()
    {
        __asm
        {
            push ecx
            push edx
            push eax
            mov  eax, esp
            push eax
            call errtraceCallOpEnter
            add  esp, 4
            mov  eax, [esp]         ; ctx
            mov  edx, [esp + 4]     ; callNode
            mov  ecx, [esp + 8]     ; result
            call dword ptr [g_callOpOrig]
            push eax                ; keep the return value
            push eax                ; arg for errtraceCallOpLeave
            call errtraceCallOpLeave
            add  esp, 4
            pop  eax
            add  esp, 12
            ret
        }
    }

    // ---------------------------------------------------------------- 脚本名前置

    // 把调用点的 " (line N, position P)" 格式化进 g_linePiece。存的调用位置指向调用 token 内一个字符，
    // 报告位置取 token 起点（GM8 位置 1 基）。
    static void FormatLoc(std::uint32_t codeObj, std::uint32_t callPos)
    {
        g_linePiece.data[0] = 0;
        g_linePiece.len = 0;
        const char* src = nullptr;
        long len = 0;
        if (callPos != 0 && codeObj != 0 && sourceOf(codeObj, &src, &len))
        {
            LineCol lc = lineAt(src, len, callPos);
            if (lc.line >= 1)
            {
                int startPos = lc.col > 1 ? lc.col - 1 : lc.col;
                std::snprintf(g_linePiece.data, sizeof g_linePiece.data, " (line %d, position %d)",
                    lc.line, startPos);
                g_linePiece.len = static_cast<long>(std::strlen(g_linePiece.data));
            }
        }
    }

    static void PrependScriptFrame(unsigned scriptIdx, std::uint32_t codeObj, std::uint32_t callPos)
    {
        const char* name = scriptNameAt(static_cast<int>(scriptIdx));
        if (!name)
        {
            std::strcpy(g_undefName.data, "<undefined>");
            g_undefName.len = 12;
            name = g_undefName.data;
        }

        void* sources[6];
        int n = 0;
        sources[n++] = base() + gm80hook::RVA_LitInScript;
        sources[n++] = const_cast<char*>(name);

        // 调用点位置在调用方的代码对象里。
        FormatLoc(codeObj, callPos);
        if (g_linePiece.data[0])
            sources[n++] = g_linePiece.data;

        sources[n++] = base() + gm80hook::RVA_LitColon;
        sources[n++] = base() + gm80hook::RVA_LitCR;
        sources[n++] = *ErrBufVar();

        catCall(ErrBufVar(), n, sources);
    }

    // ---------------------------------------------------------------- 内建 ShowError（位置块）

    // 按影子栈重建原生风格的错误块。top 是失败内建调用的帧，下面的帧描述脚本链；
    // 主动 show_error 省略源码行与 caret。
    static const char* BuildBuiltinErrorBlock(const Frame& top, const char* msg, bool intentional)
    {
        const char* src = nullptr;
        long len = 0;
        if (!sourceOf(top.codeObj, &src, &len))
            return msg;

        // 编译器把调用位置存成 token 起点 + 1；caret 列用原始值，正好落在调用 token 首字符。
        LineCol lc = lineAt(src, len, top.pos);
        unsigned caretCol = lc.col > 501 ? 501u : static_cast<unsigned>(lc.col);

        char lineBuf[512];
        long lineLen = copySourceLine(src, len, top.pos, lineBuf, sizeof lineBuf);
        if (lineLen > 500)
            lineLen = 500;

        char* p = g_block.data;
        // 开头空一行：把指示行（头/链）与代码块（或主动报错的消息）隔开。
        *p++ = '\r';
        if (!intentional)
        {
            std::memcpy(p, "   ", 3);
            p += 3;
            std::memcpy(p, lineBuf, lineLen);
            p += lineLen;
            *p++ = '\r';
            // caret 与调用 token 起点视觉对齐（用原始位置）。
            for (int i = 0; i <= static_cast<int>(caretCol); ++i)
                *p++ = ' ';
            *p++ = '^';
            *p++ = '\r';
        }
        std::size_t rem = sizeof g_block.data - static_cast<std::size_t>(p - g_block.data) - 1;
        std::size_t msgLen = std::strlen(msg);
        if (msgLen > rem)
            msgLen = rem;
        std::memcpy(p, msg, msgLen);
        p += msgLen;
        *p = 0;
        g_block.len = static_cast<long>(p - g_block.data);

        char** buf = ErrBufVar();
        void* one[1] = {g_block.data};
        catCall(buf, 1, one);

        // 链上每一层都带调用点，最内层定位到失败调用本身。遇到第一段非脚本代码
        // （事件动作、execute_string 文本等）停止，该帧就是调用链离开事件代码处，
        // 显示时拼进 "for object X:" 头行。
        g_pendingEventLoc = false;
        for (int i = g_depth - 1; i >= 0; --i)
        {
            int idx = scriptIndexOfCodeObj(g_frames[i].codeObj);
            if (idx < 0)
            {
                g_eventLoc = g_frames[i];
                g_pendingEventLoc = true;
                break;
            }
            const char* name = scriptNameAt(idx);
            if (!name)
                break;

            void* parts[6];
            int n = 0;
            parts[n++] = base() + gm80hook::RVA_LitInScript;
            parts[n++] = const_cast<char*>(name);
            FormatLoc(g_frames[i].codeObj, g_frames[i].pos);
            if (g_linePiece.data[0])
                parts[n++] = g_linePiece.data;
            parts[n++] = base() + gm80hook::RVA_LitColon;
            parts[n++] = base() + gm80hook::RVA_LitCR;
            parts[n++] = *buf;
            catCall(buf, static_cast<int>(n), parts);
        }
        return *buf;
    }

    extern "C" const char* __cdecl errtraceShowErrorPre(const char* msg, unsigned fatal)
    {
        (void)fatal;
        if (!msg)
            return msg;
        if (!g_installed || g_busy)
            return msg;
        // 代码错误正在自己拼文本，不插手。
        if (*reinterpret_cast<volatile unsigned char*>(base() + gm80hook::RVA_ErrorInProgress) != 0)
            return msg;
        if (g_depth <= 0 || g_depth > kMaxFrames)
            return msg;

        const Frame& top = g_frames[g_depth - 1];
        bool builtinOrExt =
            top.funcId < gm80hook::FID_SCRIPT_BASE || top.funcId >= gm80hook::FID_EXT_BASE;
        if (!builtinOrExt || !top.codeObj)
            return msg;

        // show_error() 是主动报错：保留调用栈，跳过源码行与 caret。
        // 内建表双重间接（0x58FBE8 → 数组变量 → 堆条目），与分派器的解析一致。
        bool intentional = false;
        if (top.funcId < gm80hook::FID_SCRIPT_BASE && g_fnShowErrorImpl)
        {
            auto tableVar = *reinterpret_cast<std::uintptr_t volatile*>(base() +
                gm80hook::RVA_BuiltinTable);
            if (tableVar)
            {
                auto arrBase = *reinterpret_cast<std::uintptr_t volatile*>(tableVar);
                if (arrBase)
                {
                    auto impl = *reinterpret_cast<std::uintptr_t volatile*>(
                        arrBase + 80ULL * top.funcId + gm80hook::OFF_BuiltinFnPtr);
                    if (impl == g_fnShowErrorImpl)
                        intentional = true;
                }
            }
        }

        const char* result = msg;
        g_busy = true;
        __try
        {
            result = BuildBuiltinErrorBlock(top, msg, intentional);
        } __except (EXCEPTION_EXECUTE_HANDLER)
        {
            result = msg;
        }
        g_busy = false;
        return result;
    }

    // ---------------------------------------------------------------- 致命错误遗书

    // 由 MCPFatalInit 设置；非空表示启用，路径即遗书文件。
    static std::string g_fatalReportPath;
    static bool g_fatalWritten = false;

    // 致命错误即使关掉弹窗，runner 也会立刻放弃整帧并退出，GML 侧的错误处理可能轮不到，
    // 所以在这里先把完整错误文本写盘。写入失败一律静默丢弃，不影响原有的错误显示。
    static void WriteFatalReport(const char* text)
    {
        if (g_fatalReportPath.empty() || g_fatalWritten || !text)
            return;

        try
        {
            // runner 的文本是 GBK 字节；转换失败时退回原始字节，dump 的 replace 会兜住非法序列。
            const char* utf8 = ChangeCoding(text, "GBK", "UTF-8");
            std::string body(utf8 ? utf8 : text);
            delete[] const_cast<char*>(utf8);

            nlohmann::ordered_json doc;
            doc["fatal"] = 1;
            doc["time"] = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            doc["source"] = "engine";
            doc["text"] = body;

            const std::string payload = doc.dump(-1, ' ', false,
                nlohmann::ordered_json::error_handler_t::replace);

            FILE* file = std::fopen(g_fatalReportPath.c_str(), "wb");
            if (!file)
                return;

            const std::size_t written = std::fwrite(payload.data(), 1, payload.size(), file);
            std::fclose(file);
            if (written == payload.size())
                g_fatalWritten = true;
        }
        catch (...)
        {
        }
    }

    // 致命错误遗书的开关：空串关闭，非空则记下路径并重新武装。恒返回 1。
    expReal MCPFatalInit(GMString reportPath)
    {
        try
        {
            g_fatalReportPath = reportPath ? reportPath : "";
            g_fatalWritten = false;
        }
        catch (...)
        {
        }
        finish;
    }

    // ---------------------------------------------------------------- 显示出口（头行拼接）

    // 所有错误文本的最终出口。内建路径报错待拼时，把调用链离开事件代码处的位置
    // 拼进 "for object X:" 头行。
    static const char* __cdecl SinkPreRewrite(const char* text)
    {
        if (!g_pendingEventLoc || !text)
            return text;
        g_pendingEventLoc = false;

        const char* anchor = std::strstr(text, "for object ");
        if (!anchor)
            return text;
        const char* colon = std::strchr(anchor, ':');
        if (!colon)
            return text;

        FormatLoc(g_eventLoc.codeObj, g_eventLoc.pos);
        if (!g_linePiece.data[0])
            return text;

        std::size_t preLen = static_cast<std::size_t>(colon - text);
        std::size_t locLen = static_cast<std::size_t>(g_linePiece.len);
        const char* after = colon + 1;
        std::size_t afterLen = std::strlen(after);
        // 原生头行发 ":\r\n\r\n"；后面直接跟脚本链时收成一个换行，空行留给本块开头的 \r。
        if (afterLen >= 4 && after[0] == '\r' && after[1] == '\n' && after[2] == '\r' &&
            after[3] == '\n')
        {
            after += 2;
            afterLen -= 2;
        }
        if (preLen + locLen + 1 + afterLen + 1 > sizeof g_finalText.data)
            return text;

        std::memcpy(g_finalText.data, text, preLen);
        std::memcpy(g_finalText.data + preLen, g_linePiece.data, locLen);
        g_finalText.data[preLen + locLen] = ':';
        std::memcpy(g_finalText.data + preLen + locLen + 1, after, afterLen + 1);
        g_finalText.len = static_cast<long>(preLen + locLen + 1 + afterLen);
        return g_finalText.data;
    }

    // 遗书取改写后的文本：写的是最终要显示的那份，不是改写前的原文。
    extern "C" const char* __cdecl errtraceSinkPre(const char* text, unsigned fatal)
    {
        const char* finalText = SinkPreRewrite(text);
        if (fatal != 0)
            WriteFatalReport(finalText);
        return finalText;
    }

    __declspec(naked) static void SinkDetour()
    {
        // 与 ShowErrorDetour 同契约：text 在 eax、fatal 在 dl，调用方的 ebx/esi/edi 不动。
        __asm
        {
            push ebp
            mov  ebp, esp
            push ecx                 ; [ebp-4]  original ecx
            push edx                 ; [ebp-8]  original edx (fatal flag in dl)
            push ebx                 ; [ebp-12] original ebx
            mov  ebx, eax            ; ebx = text
            push edx                 ; fatal
            push ebx                 ; text
            call errtraceSinkPre
            add  esp, 8              ; eax = text to display
            push eax                 ; [ebp-16] final text
            mov  eax, [ebp - 12]
            mov  ebx, eax            ; restore original ebx
            mov  edx, [ebp - 8]      ; restore original edx
            mov  ecx, [ebp - 4]      ; restore original ecx
            pop  eax                 ; eax = final text
            call dword ptr [g_sinkOrig]
            mov  esp, ebp
            pop  ebp
            ret
        }
    }

    __declspec(naked) static void ShowErrorDetour()
    {
        // 原 ShowError 按 Delphi ABI 保留调用方的 ebx/esi/edi（并消费入参 ebx），
        // 所以 ecx/edx/ebx 必须原样到达 pre 钩子与原函数，只有 eax 携带（可能被替换的）消息。
        __asm
        {
            push ebp
            mov  ebp, esp
            push ecx                 ; [ebp-4]  original ecx
            push edx                 ; [ebp-8]  original edx (fatal flag in dl)
            push ebx                 ; [ebp-12] original ebx
            mov  ebx, eax            ; ebx = original message
            push edx                 ; fatal
            push ebx                 ; msg
            call errtraceShowErrorPre
            add  esp, 8              ; eax = message to display
            push eax                 ; [ebp-16] final message
            mov  eax, [ebp - 12]
            mov  ebx, eax            ; restore original ebx
            mov  edx, [ebp - 8]      ; restore original edx
            mov  ecx, [ebp - 4]      ; restore original ecx
            pop  eax                 ; eax = final message
            call dword ptr [g_showErrOrig]
            mov  esp, ebp
            pop  ebp
            ret
        }
    }

    // ---------------------------------------------------------------- 安装ation

    static gm80hook::InlineHook g_hookCallOp;
    static gm80hook::InlineHook g_hookShowError;
    static gm80hook::InlineHook g_hookSink;

    bool Install()
    {
        if (g_installed)
            return true;

        g_fnLStrCatN = base() + gm80hook::RVA_LStrCatN;
        g_fnSourceDecompress = base() + gm80hook::RVA_SourceDecompress;
        g_fnShowErrorImpl = reinterpret_cast<std::uintptr_t>(base() + gm80hook::RVA_ShowErrorImpl);

        if (!g_hookCallOp.install(gm80hook::RVA_CallOpDispatch, CallOpDetour))
        {
            gm80hook::LogLine("errtrace.log", "call-op hook install failed.");
            return false;
        }
        g_callOpOrig = g_hookCallOp.target();

        // 与分派侧的 "In script" 链配对：从这里起原生无位置前置被抑制，文本由分派钩子接管。
        if (!gm80hook::patchBytes(gm80hook::RVA_SuppressJnz, gm80hook::PATCH_SuppressJmp,
            sizeof gm80hook::PATCH_SuppressJmp))
        {
            g_hookCallOp.uninstall();
            return false;
        }

        if (!g_hookShowError.install(gm80hook::RVA_ShowError, ShowErrorDetour))
        {
            gm80hook::patchBytes(gm80hook::RVA_SuppressJnz, gm80hook::ORIG_SuppressJnz,
                sizeof gm80hook::ORIG_SuppressJnz);
            g_hookCallOp.uninstall();
            return false;
        }
        g_showErrOrig = g_hookShowError.target();

        if (!g_hookSink.install(gm80hook::RVA_ErrorDisplaySink, SinkDetour))
        {
            g_hookShowError.uninstall();
            gm80hook::patchBytes(gm80hook::RVA_SuppressJnz, gm80hook::ORIG_SuppressJnz,
                sizeof gm80hook::ORIG_SuppressJnz);
            g_hookCallOp.uninstall();
            return false;
        }
        g_sinkOrig = g_hookSink.target();

        g_installed = true;
        gm80hook::LogLine("errtrace.log", "installed.");
        return true;
    }

    void Uninstall()
    {
        if (!g_installed)
            return;
        // 按安装逆序还原。宿主可能在 runner 仍执行 GML 时释放本 DLL。
        g_hookSink.uninstall();
        g_hookShowError.uninstall();
        gm80hook::patchBytes(gm80hook::RVA_SuppressJnz, gm80hook::ORIG_SuppressJnz,
            sizeof gm80hook::ORIG_SuppressJnz);
        g_hookCallOp.uninstall();
        g_installed = false;
    }

} // namespace errtrace
