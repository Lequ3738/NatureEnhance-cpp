#include "StringFast.h"

#include "Gmapi.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// 原生 string() 每次调用都先重建一份 Delphi 区域设置对象，再进类型分支，
// 连字符串原样返回也要付这笔钱。快路径把区域设置整个跳过，只做数值分档输出。

namespace stringfast
{

    namespace
    {

        // 2^63 在两端的可表示边界：恰好 -2^63 是合法 int64，+2^63 已越界。
        constexpr double kIntLimit = 9223372036854775808.0;
        constexpr double kSciThreshold = 1e10;
        constexpr double kPreRoundThreshold = 1e9;

        // 十进制整数写进 out，返回字节数。
        int WriteI64(char* out, std::int64_t v)
        {
            char tmp[24];
            int n = 0;
            const bool neg = v < 0;
            // 先折成无符号再取位，避免 INT64_MIN 取反溢出。
            std::uint64_t u = neg ? std::uint64_t(-(v + 1)) + 1 : std::uint64_t(v);
            do
            {
                tmp[n++] = char('0' + u % 10);
                u /= 10;
            } while (u);

            int w = 0;
            if (neg)
                out[w++] = '-';
            while (n)
                out[w++] = tmp[--n];
            return w;
        }

        // 两位小数定点，半值远离零；舍入到零时丢掉负号。
        int WriteFixedTwo(char* out, double v)
        {
            const bool neg = v < 0.0;
            const double a = neg ? -v : v;
            const std::int64_t scaled = std::int64_t(a * 100.0 + 0.5);
            const std::int64_t ip = scaled / 100;
            const int ff = int(scaled % 100);

            int w = 0;
            if (neg && scaled != 0)
                out[w++] = '-';
            w += WriteI64(out + w, ip);
            out[w++] = '.';
            out[w++] = char('0' + ff / 10);
            out[w++] = char('0' + ff % 10);
            return w;
        }

        // 10 位有效数字科学计数：尾零剥掉，指数不带正号也不带前导零。
        int WriteScientific(char* out, double v)
        {
            char buf[64];
            std::snprintf(buf, sizeof buf, "%.9E", v < 0 ? -v : v);

            char* ep = std::strchr(buf, 'E');
            int mantLen = int(ep - buf);
            while (mantLen > 1 && buf[mantLen - 1] == '0')
                --mantLen;
            if (mantLen > 1 && buf[mantLen - 1] == '.')
                --mantLen;

            int w = 0;
            if (v < 0)
                out[w++] = '-';
            std::memcpy(out + w, buf, std::size_t(mantLen));
            w += mantLen;
            out[w++] = 'E';
            w += WriteI64(out + w, std::atoi(ep + 1));
            return w;
        }

        // 按实测口径分档写实数，返回字节数。
        // NaN 与越界都落到 ERROR：NaN 参与比较恒假，一条范围判断同时覆盖两种情况。
        int FormatReal(char* out, double v)
        {
            if (!(v >= -kIntLimit && v < kIntLimit))
            {
                std::memcpy(out, "ERROR", 5);
                return 5;
            }

            // 整数判定只需截断比较：原值恰为整数时截断无损，否则必然不相等。
            const std::int64_t i = std::int64_t(v);
            if (double(i) == v)
                return WriteI64(out, i);

            const double a = v < 0 ? -v : v;
            if (a >= kSciThreshold)
                return WriteScientific(out, v);
            if (a >= kPreRoundThreshold)
            {
                const std::int64_t w = std::int64_t(a + 0.5);
                if (double(w) >= kSciThreshold)
                    return WriteScientific(out, v);

                int n = 0;
                if (v < 0)
                    out[n++] = '-';
                n += WriteI64(out + n, w);
                out[n++] = '.';
                out[n++] = '0';
                out[n++] = '0';
                return n;
            }
            return WriteFixedTwo(out, v);
        }

        // 与原生 string 同形：result、最大实参数、实参数组三个栈参，被调方清 12 字节。
        // 走原生 ABI 而不是 GMAPI 的 handler 宏：后者要往 0x400804 写全局槽，本 DLL 其余部分不碰那对槽。
        void __stdcall FastString(gm::PGMVALUE result, int, gm::GMVALUE* args)
        {
            if (result == nullptr)
                return;

            const gm::GMVALUE& a0 = args[0];
            if (a0.type == gm::VT_STRING)
            {
                // 空串在 GM8 里是空指针，原生内建同样先判空再动引用计数。
                result->type = gm::VT_STRING;
                if (a0.string == nullptr)
                    result->string = nullptr;
                else
                    gm::core::DelphiStringSet(a0.string, &result->string);
                return;
            }

            char buf[64];
            const int n = FormatReal(buf, a0.real);
            buf[n] = '\0';
            result->Set(buf);
        }

        gm::GMFUCTION g_origString = nullptr;
        gm::GMFUCTION g_origReal = nullptr;

        // 内建的真实 ABI：三个栈参，被调方清 12 字节。
        using NativeBuiltin = void(__stdcall*)(gm::PGMVALUE, int, gm::GMVALUE*);

        // 解析十进制实数文本，失败返回 false。
        // 与实测口径一致：空串与单独的小数点得 0 且算成功，单独的符号算失败。
        bool ParseReal(const char* s, int len, double& out)
        {
            while (len > 0 && static_cast<unsigned char>(*s) <= 0x20)
            {
                ++s;
                --len;
            }
            while (len > 0 && static_cast<unsigned char>(s[len - 1]) <= 0x20)
                --len;

            if (len == 0)
            {
                out = 0.0;
                return true;
            }

            const char* p = s;
            const char* end = s + len;
            bool neg = false;
            if (*p == '+' || *p == '-')
            {
                neg = (*p == '-');
                ++p;
            }

            double v = 0.0;
            bool anyDigit = false;
            while (p < end && *p >= '0' && *p <= '9')
            {
                v = v * 10.0 + (*p - '0');
                anyDigit = true;
                ++p;
            }
            if (p < end && *p == '.')
            {
                ++p;
                double fr = 1.0;
                while (p < end && *p >= '0' && *p <= '9')
                {
                    fr *= 0.1;
                    v += (*p - '0') * fr;
                    anyDigit = true;
                    ++p;
                }
            }

            // 指数部分：只有 e 后面没有数字时按原生行为忽略掉。
            if (p < end && (*p == 'e' || *p == 'E'))
            {
                const char* q = p + 1;
                bool expNeg = false;
                if (q < end && (*q == '+' || *q == '-'))
                {
                    expNeg = (*q == '-');
                    ++q;
                }
                int exp = 0;
                bool anyExp = false;
                while (q < end && *q >= '0' && *q <= '9')
                {
                    exp = exp * 10 + (*q - '0');
                    anyExp = true;
                    ++q;
                }
                if (anyExp)
                {
                    double mul = 1.0;
                    for (int i = 0; i < exp; ++i)
                        mul *= 10.0;
                    if (expNeg)
                        v /= mul;
                    else
                        v *= mul;
                    p = q;
                }
            }

            if (p != end)
            {
                out = 0.0;
                return false;
            }
            // 只有符号没有数字算失败，只有小数点算成功得 0。
            if (!anyDigit && len > 0 && (s[0] == '+' || s[0] == '-'))
            {
                out = 0.0;
                return false;
            }

            out = neg ? -v : v;
            return true;
        }

        // 与原生 real 同形。实数参数原样返回，字符串参数就地解析。
        // 解析失败时交给原生实现：只有它带着 Delphi 的 SEH 帧，能正确抛 "Error in function real()."。
        void __stdcall FastReal(gm::PGMVALUE result, int maxArgs, gm::GMVALUE* args)
        {
            if (result == nullptr)
                return;

            const gm::GMVALUE& a0 = args[0];
            result->type = gm::VT_REAL;
            if (a0.type != gm::VT_STRING)
            {
                result->real = a0.real;
                return;
            }

            const int len = a0.string == nullptr ? 0 : *reinterpret_cast<const int*>(a0.string - 4);
            double v = 0.0;
            if (!ParseReal(a0.string == nullptr ? "" : a0.string, len, v))
            {
                // 原生的 ABI 是三个栈参，与 GMAPI 的 GMFUCTION 声明不同型，按原生型调用。
                reinterpret_cast<NativeBuiltin>(g_origReal)(result, maxArgs, args);
                return;
            }
            result->real = v;
        }

    } // namespace

    bool Install()
    {
        g_origString = gm::CGMAPI::GetGMFunctionAddress("string");
        g_origReal = gm::CGMAPI::GetGMFunctionAddress("real");
        if (g_origString == nullptr || g_origReal == nullptr)
            return false;

        // -2 = 只换实现，实参个数保持原样。
        gm::CGMAPI::GMFunctionRegister("string", -2,
            reinterpret_cast<gm::GMFUCTION>(&FastString));
        gm::CGMAPI::GMFunctionRegister("real", -2,
            reinterpret_cast<gm::GMFUCTION>(&FastReal));
        return true;
    }

    void Uninstall()
    {
        if (g_origReal != nullptr)
        {
            gm::CGMAPI::GMFunctionRegister("real", -2, g_origReal);
            g_origReal = nullptr;
        }
        if (g_origString != nullptr)
        {
            // -2 = 只换实现，实参个数保持原样。
            gm::CGMAPI::GMFunctionRegister("string", -2, g_origString);
            g_origString = nullptr;
        }
    }

} // namespace stringfast
