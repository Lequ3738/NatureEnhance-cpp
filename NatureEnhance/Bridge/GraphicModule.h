#pragma once
#include "Main.h"

// 图形模块桥：宿主传入已加载的图形模块路径，解析 sprite 层绘制所需的 C 导出，
// 让 Room 与 SpriteLayer 直接调用图形模块，源码不依赖模块文件名。
namespace GraphicBridge
{
    // 解析宿主传入的模块与必需导出；失败返回 false 并在 graphicbridge.log 写原因。
    bool Init(const char* modulePath);
    bool Ready();

    bool SpriteExists(int id);
    int SpriteFrames(int id);
    int SpriteWidth(int id);
    int SpriteHeight(int id);
    int SpriteOriginX(int id);
    int SpriteOriginY(int id);

    // 绘制一帧精灵，返回 true 表示绘制调用成功完成。
    bool DrawSpriteExt(int id, double frame, double x, double y, double xscale, double yscale,
        double rotation, int color, double alpha);
}

expReal ImportGraphicModule(GMString modulePath);
