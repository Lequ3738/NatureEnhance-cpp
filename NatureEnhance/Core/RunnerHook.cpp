#include "RunnerHook.h"

#include <cstdio>
#include <cstring>

#include <windows.h>

namespace gm80hook
{

    std::uint8_t* base()
    {
        return reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
    }

    namespace
    {

        // 所有 thunk 共用一个小 RWX 池；钩子启动时装一次不再卸，bump 分配即可。
        constexpr std::size_t kPoolSize = 4096;
        std::uint8_t* g_pool = nullptr;
        std::size_t g_poolUsed = 0;

        bool AppendFile(const char* path, const char* line, int len)
        {
            HANDLE h = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                return false;
            DWORD written = 0;
            WriteFile(h, line, static_cast<DWORD>(len), &written, nullptr);
            CloseHandle(h);
            return true;
        }

    } // namespace

    std::uint8_t* AllocThunk(std::size_t size)
    {
        if (!g_pool)
        {
            g_pool = reinterpret_cast<std::uint8_t*>(
                VirtualAlloc(nullptr, kPoolSize, MEM_COMMIT | MEM_RESERVE,
                PAGE_EXECUTE_READWRITE));
            if (!g_pool)
                return nullptr;
        }
        size = (size + 15) & ~std::size_t(15);
        if (g_poolUsed + size > kPoolSize)
            return nullptr;
        std::uint8_t* mem = g_pool + g_poolUsed;
        g_poolUsed += size;
        return mem;
    }

    bool Rel32Fits(std::intptr_t rel)
    {
        return rel >= INT32_MIN && rel <= INT32_MAX;
    }

    void LogLine(const char* fileName, const char* msg)
    {
#ifdef _DEBUG
        char dllPath[MAX_PATH] = "?";
        HMODULE self = nullptr;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(&LogLine), &self) && self)
            GetModuleFileNameA(self, dllPath, MAX_PATH);

        SYSTEMTIME st;
        GetLocalTime(&st);
        char line[1024];
        int len = std::snprintf(line, sizeof line, "[%04u-%02u-%02u %02u:%02u:%02u] %s\r\n",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, msg);
        if (len <= 0)
            return;

        char path[MAX_PATH];
        std::snprintf(path, MAX_PATH, "%s", dllPath);
        char* slash = std::strrchr(path, '\\');
        if (slash && std::strstr(dllPath, "gm_ttt_") == nullptr)
        {
            std::strcpy(slash + 1, fileName);
            if (AppendFile(path, line, len))
                return;
        }

        char temp[MAX_PATH];
        if (GetTempPathA(MAX_PATH, temp))
        {
            std::strncat(temp, fileName, MAX_PATH - std::strlen(temp) - 1);
            AppendFile(temp, line, len);
        }
#else
        (void)fileName;
        (void)msg;
#endif
    }

    bool InlineHook::install(std::uint32_t rva, void* detourFn)
    {
        if (thunk_)
            return false;

        target_ = base() + rva;

        std::uint8_t* mem = AllocThunk(kPrologueLen + 5);
        if (!mem)
            return false;

        // thunk：搬移后的序言 + 跳回 target+9。两处跳转都先验 rel32 范围再写。
        std::memcpy(orig_, target_, kPrologueLen);
        std::memcpy(mem, orig_, kPrologueLen);
        std::uint8_t* backJmp = mem + kPrologueLen;
        std::intptr_t backRel = (target_ + kPrologueLen) - (backJmp + 5);
        std::intptr_t detourRel = reinterpret_cast<std::uint8_t*>(detourFn) - (target_ + 5);
        if (!Rel32Fits(backRel) || !Rel32Fits(detourRel))
            return false;

        backJmp[0] = 0xE9;
        std::memcpy(backJmp + 1, &backRel, 4);

        DWORD oldProtect = 0;
        if (!VirtualProtect(target_, 16, PAGE_EXECUTE_READWRITE, &oldProtect))
            return false;
        target_[0] = 0xE9;
        std::memcpy(target_ + 1, &detourRel, 4);
        VirtualProtect(target_, 16, oldProtect, &oldProtect);
        FlushInstructionCache(GetCurrentProcess(), target_, 16);

        thunk_ = mem;
        return true;
    }

    void InlineHook::uninstall()
    {
        if (!thunk_)
            return;

        DWORD oldProtect = 0;
        if (VirtualProtect(target_, 16, PAGE_EXECUTE_READWRITE, &oldProtect))
        {
            std::memcpy(target_, orig_, kPrologueLen);
            VirtualProtect(target_, 16, oldProtect, &oldProtect);
            // 16 是页内保护/刷新窗口，不是缓冲长度（分析器按 kPrologueLen 建模）
#pragma warning(suppress: 6385)
            FlushInstructionCache(GetCurrentProcess(), target_, 16);
        }
        target_ = nullptr;
        thunk_ = nullptr;
    }

    bool patchBytes(std::uint32_t rva, const unsigned char* repl, std::size_t len)
    {
        std::uint8_t* at = base() + rva;

        DWORD oldProtect = 0;
        if (!VirtualProtect(at, len, PAGE_EXECUTE_READWRITE, &oldProtect))
            return false;
        std::memcpy(at, repl, len);
        VirtualProtect(at, len, oldProtect, &oldProtect);
        FlushInstructionCache(GetCurrentProcess(), at, len);
        return true;
    }

} // namespace gm80hook
