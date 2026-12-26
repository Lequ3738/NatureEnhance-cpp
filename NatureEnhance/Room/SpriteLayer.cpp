#include "SpriteLayer.h"
#include "Bridge/GraphicModule.h"
#include "RunnerHook.h"
#include <algorithm>
#include <cmath>

namespace SpriteLayers
{
    std::vector<SpriteRec> g_layers[LayerCount];
}

namespace
{
    bool s_bridgeErrorLogged = false;
}

void SpriteLayers::FillGeometry(SpriteRec& rec)
{
    rec.frames = GraphicBridge::SpriteFrames(rec.sprite);
    rec.width = GraphicBridge::SpriteWidth(rec.sprite);
    rec.height = GraphicBridge::SpriteHeight(rec.sprite);
    rec.originX = GraphicBridge::SpriteOriginX(rec.sprite);
    rec.originY = GraphicBridge::SpriteOriginY(rec.sprite);
}

void SpriteLayers::ClearAll()
{
    for (int i = 0; i < LayerCount; ++i)
        g_layers[i].clear();
}

expReal RoomDrawSprites(GMReal layer, GMReal offsetX, GMReal offsetY, GMReal viewX, GMReal viewY,
    GMReal gameW, GMReal gameH, GMReal drawAlpha)
{
    try
    {
        int index = static_cast<int>(layer);
        if (index < 0 || index >= SpriteLayers::LayerCount)
            return 0.0;

        if (!GraphicBridge::Ready())
        {
            if (!s_bridgeErrorLogged)
            {
                s_bridgeErrorLogged = true;
                gm80hook::LogLine("graphicbridge.log", "draw skipped: bridge not ready.");
                ShowMessage("图形模块桥未就绪，无法绘制 sprite 层。", "NatureEnhance Error",
                    MB_OK | MB_ICONERROR);
            }
            return 0.0;
        }

        std::vector<SpriteRec>& list = SpriteLayers::g_layers[index];
        double cx = viewX + gameW / 2;
        double cy = viewY + gameH / 2;
        double rx = viewX + gameW;
        double ry = viewY + gameH;

        for (SpriteRec& rec : list)
        {
            if (rec.x < viewX - 400 || rec.x > rx + 400 || rec.y < viewY - 400 ||
                rec.y > ry + 400)
                continue;

            double px = cx + (rec.x - cx) * rec.scrollX;
            double py = cy + (rec.y - cy) * rec.scrollY;

            double left = px - rec.originX * rec.xscale;
            double top = py - rec.originY * rec.yscale;
            double right = left + rec.width * rec.xscale;
            double bottom = top + rec.height * rec.yscale;

            // 偏移量只加绘制坐标，不参与剔除：与 GML 原语义一致。
            if (std::max(left, right) < viewX || std::max(top, bottom) < viewY ||
                std::min(left, right) > rx || std::min(top, bottom) > ry)
                continue;

            GraphicBridge::DrawSpriteExt(rec.sprite, rec.curIndex, px + offsetX, py + offsetY,
                rec.xscale, rec.yscale, 0.0, rec.blend, rec.alpha * drawAlpha);

            // 先用当前帧绘制再推进，与原顺序一致。
            if (rec.speed != 0.0 && rec.frames > 0)
            {
                double next = std::fmod(rec.curIndex + rec.speed, static_cast<double>(rec.frames));
                if (next < 0)
                    next += rec.frames;
                rec.curIndex = next;
            }
        }

        return 1.0;
    }
    simplecatch("RoomDrawSprites()", 0)
}
