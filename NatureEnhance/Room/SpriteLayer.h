#pragma once
#include "Main.h"
#include <vector>

// sprite 层记录：字段顺序与房间 .bin 解析结果对应，几何信息在加载时从图形模块缓存。
struct SpriteRec
{
    int sprite;               // 资源 id：原生 sprite 或图集图像
    int blend;                // draw_sprite_ext 颜色混合值
    double x, y;              // 房间坐标
    double scrollX, scrollY;  // 视差系数
    double curIndex;          // 当前动画帧
    double speed;             // 动画推进速度，0 表示静止
    double xscale, yscale, alpha;
    int frames, width, height, originX, originY;
};

namespace SpriteLayers
{
    constexpr int LayerCount = 8;

    extern std::vector<SpriteRec> g_layers[LayerCount];

    // 经图形模块桥读取 sprite 的帧数、尺寸与原点并写入缓存字段；桥未就绪时写 0。
    void FillGeometry(SpriteRec& rec);
    void ClearAll();
}

expReal RoomDrawSprites(GMReal layer, GMReal offsetX, GMReal offsetY, GMReal viewX, GMReal viewY,
    GMReal gameW, GMReal gameH, GMReal drawAlpha);
