#include "GraphicModule.h"
#include "RunnerHook.h"
#include <string>

namespace
{
    typedef double(__cdecl* FnExists)(double);
    typedef double(__cdecl* FnUnary)(double);
    typedef double(__cdecl* FnDrawExt)(double, double, double, double, double, double, double,
        double, double);

    bool s_ready = false;
    FnExists s_spriteExists = nullptr;
    FnUnary s_spriteNumber = nullptr;
    FnUnary s_spriteWidth = nullptr;
    FnUnary s_spriteHeight = nullptr;
    FnUnary s_spriteXOffset = nullptr;
    FnUnary s_spriteYOffset = nullptr;
    FnDrawExt s_drawSpriteExt = nullptr;
    FnDrawExt s_drawSpriteBatchExt = nullptr;

    template <typename T>
    bool LoadRequired(HMODULE module, const char* name, T& out)
    {
        out = (T)GetProcAddress(module, name);
        if (out == nullptr)
        {
            std::string msg = std::string("missing export: ") + name;
            gm80hook::LogLine("graphicbridge.log", msg.c_str());
            return false;
        }
        return true;
    }

    // 取路径末段文件名：宿主传入完整路径时 GetModuleHandleW 可能因尚未登记别名而失败。
    std::wstring BaseName(const std::wstring& path)
    {
        size_t pos = path.find_last_of(L"\\/");
        return pos == std::wstring::npos ? path : path.substr(pos + 1);
    }
}

bool GraphicBridge::Init(const char* modulePath)
{
    s_ready = false;
    if (modulePath == nullptr || modulePath[0] == '\0')
    {
        gm80hook::LogLine("graphicbridge.log", "module path is empty.");
        return false;
    }

    int len = MultiByteToWideChar(CP_ACP, 0, modulePath, -1, nullptr, 0);
    if (len <= 0)
    {
        gm80hook::LogLine("graphicbridge.log", "module path conversion failed.");
        return false;
    }
    std::wstring wpath(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_ACP, 0, modulePath, -1, wpath.data(), len);
    wpath.resize(static_cast<size_t>(len - 1));

    HMODULE module = GetModuleHandleW(wpath.c_str());
    if (module == nullptr)
    {
        std::wstring base = BaseName(wpath);
        module = GetModuleHandleW(base.c_str());
    }
    if (module == nullptr)
    {
        gm80hook::LogLine("graphicbridge.log", "module not loaded.");
        return false;
    }

    if (!LoadRequired(module, "atlas_sprite_exists", s_spriteExists) ||
        !LoadRequired(module, "atlas_sprite_get_width", s_spriteWidth) ||
        !LoadRequired(module, "atlas_sprite_get_height", s_spriteHeight) ||
        !LoadRequired(module, "atlas_sprite_get_xoffset", s_spriteXOffset) ||
        !LoadRequired(module, "atlas_sprite_get_yoffset", s_spriteYOffset) ||
        !LoadRequired(module, "atlas_sprite_get_number", s_spriteNumber) ||
        !LoadRequired(module, "atlas_draw_sprite_ext", s_drawSpriteExt))
        return false;

    // 可选导出：存在时走统一合批路径，缺失时退回逐条图集绘制导出。
    s_drawSpriteBatchExt = (FnDrawExt)GetProcAddress(module, "gmg_draw_sprite_ext");
    s_ready = true;
    return true;
}

bool GraphicBridge::Ready()
{
    return s_ready;
}

bool GraphicBridge::SpriteExists(int id)
{
    return s_ready && s_spriteExists((double)id) != 0.0;
}

int GraphicBridge::SpriteFrames(int id)
{
    return s_ready ? (int)s_spriteNumber((double)id) : 0;
}

int GraphicBridge::SpriteWidth(int id)
{
    return s_ready ? (int)s_spriteWidth((double)id) : 0;
}

int GraphicBridge::SpriteHeight(int id)
{
    return s_ready ? (int)s_spriteHeight((double)id) : 0;
}

int GraphicBridge::SpriteOriginX(int id)
{
    return s_ready ? (int)s_spriteXOffset((double)id) : 0;
}

int GraphicBridge::SpriteOriginY(int id)
{
    return s_ready ? (int)s_spriteYOffset((double)id) : 0;
}

bool GraphicBridge::DrawSpriteExt(int id, double frame, double x, double y, double xscale,
    double yscale, double rotation, int color, double alpha)
{
    if (!s_ready)
        return false;

    if (s_drawSpriteBatchExt != nullptr)
    {
        if (s_drawSpriteBatchExt((double)id, frame, x, y, xscale, yscale, rotation,
            (double)color, alpha) != 0.0)
            return true;
    }

    return s_drawSpriteExt((double)id, frame, x, y, xscale, yscale, rotation,
        (double)color, alpha) != 0.0;
}

expReal ImportGraphicModule(GMString modulePath)
{
    try
    {
        return GraphicBridge::Init(modulePath) ? 1.0 : 0.0;
    }
    catch (...)
    {
        return 0.0;
    }
}
