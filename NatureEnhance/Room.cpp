#include "Main.h"
#include "buffer.h"
#include <vector>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <utility>

std::vector<int> DrawSpritesList;

// 同房间热重载会话追踪：记录本房间内由 .bin 生成的内容，重载时先清除再重建。
// 正常切房只丢弃记录，不碰内容，防止操作已销毁的列表。
static std::vector<int> LiveTiles;
static std::vector<int> LiveInstances;
struct LiveSpriteRef
{
	int list;
	int pos;
	int map;
};
static std::vector<LiveSpriteRef> LiveSprites;

// 本次加载中创建的对象实例，等加载收尾时补派房间开始事件（见 DispatchRoomStart）。
static std::vector<int> PendingRoomStart;

// Live 增量协议（编辑器 delta v2）：编辑器会话 id → 游戏侧句柄/位置
static std::unordered_map<std::string, int> s_resCache;          // 资源名 → id（同名重复解析是执行字符串的开销大头）
static std::unordered_map<int, int> s_tileById;                  // id → tile 句柄
static std::unordered_map<int, LiveSpriteRef> s_sprRefById;      // id → 绘制列表引用
static std::unordered_map<int, int> s_instById;                  // id → 实例 id
static unsigned int s_expectedSeq = 0;                           // 下一 delta 的序号（全量后清 0）

// 最近一次房间操作摘要：全量=创建统计，增量=整批 op 摘要。批内 op 数超过 DeltaDetailMaxOps 时退化为聚合计数。
static std::string s_lastSummary;
static const UINT DeltaDetailMaxOps = 8;

// 资源名解析缓存：全量与增量共用。
static int GetResourceCached(const std::string& name)
{
	auto it = s_resCache.find(name);
	if (it != s_resCache.end())
		return it->second;
	int id = static_cast<int>(GetResource(name));
	s_resCache.emplace(name, id);
	return id;
}

// 精灵存在性判定：图集图像 id 不在 runner 原生 sprite 表里，gm::sprite_exists 只认原生表，
// 直接用它会把图集 sprite 误判为不存在。GML 侧 sprite_exists 是双域覆盖（atlas_sprite_exists），
// 故图集 id 交给 execute_string 走 GML 语义。每房每资源名只判一次（名字已缓存），不在热路径。
static bool SpriteExistsDual(int id)
{
	if (id >= 0 && id < 100000)
		return gm::sprite_exists(id) != 0;

	gm::CGMVariable result = gm::execute_string("return sprite_exists(" +
		std::to_string(id) + ")");
	return (double)result != 0;
}

static void RoomTilesSessionReset()
{
	LiveTiles.clear();
	LiveInstances.clear();
	LiveSprites.clear();
	s_tileById.clear();
	s_sprRefById.clear();
	s_instById.clear();
	s_expectedSeq = 0;
	s_lastSummary.clear();
	PendingRoomStart.clear();
}

// 自定义域实例是在 objGame 的 Other_4 里创建的，而房间开始的 Other_4 派发在进房时
// 已按当时的实例数取了快照（INNER_action_set_life 0x4B20D8），这批实例收不到本次
// 房间开始事件。加载收尾时补派一次，让它们和原生实例一样拿到 Other_4。
// 只在整房加载时调用；增量创建对齐 instance_create 语义，不补派。
//
// 必须走代码单元：event_perform 的目标实例来自调用帧的当前实例，
// 从 DLL 直接调只作用于 GMAPI 的 self 指针，派发不到目标实例。
static void DispatchRoomStart()
{
	if (PendingRoomStart.empty())
		return;

	std::string code;
	for (int id : PendingRoomStart)
		code += "with (" + std::to_string(id) + ") event_perform(ev_other, ev_room_start);\n";

	gm::execute_string(code);
	PendingRoomStart.clear();
}

// delta 删除一个精灵表项后，同一列表中更高位置的记录位置前移
static void AdjustSpritePositionsAfterDelete(int list, int pos)
{
	for (LiveSpriteRef& r : LiveSprites)
		if (r.list == list && r.pos > pos)
			r.pos -= 1;
	for (auto& kv : s_sprRefById)
		if (kv.second.list == list && kv.second.pos > pos)
			kv.second.pos -= 1;
}

// 静默销毁：只置 runner 的实例 destroyed 标记（GMINSTANCE+0x108），等于 instance_destroy 去掉事件。
// 勿用 instance_change：它标记旧实例后新建空壳（新 id，仅拷 x/y），并非就地变形，
// 且对已标记实例再调 instance_destroy 事件照常执行，会触发敌人死亡掉落。
static void SilentDestroyById(int id)
{
	gm::PGMINSTANCE inst = gmapi->GetInstancePtr(id);
	if (inst)
		inst->destroyed = true;
}

static void LiveRoomCleanup()
{
	for (int tile : LiveTiles)
		if (gm::tile_exists(tile))
			gm::tile_delete(tile);

	// 从后往前按记录位置移除；位置内容对不上时跳过，防误删外部条目
	for (int i = (int)LiveSprites.size() - 1; i >= 0; --i)
	{
		int list = LiveSprites[i].list;
		int pos = LiveSprites[i].pos;
		int map = LiveSprites[i].map;
		if (pos < 0 || pos >= gm::ds_list_size(list))
			continue;
		if ((int)gm::ds_list_find_value(list, pos) != map)
			continue;
		gm::ds_list_delete(list, pos);
		gm::ds_map_destroy(map);
	}

	if (!LiveInstances.empty())
	{
		for (int id : LiveInstances)
			SilentDestroyById(id);
	}

	RoomTilesSessionReset();
}

expReal ClearDrawSpritesList()
{
	DrawSpritesList.clear();
	finish;
}

expReal PushDrawSpritesList(GMReal list)
{
	DrawSpritesList.push_back(static_cast<int>(list));
	finish;
}

expReal RoomtilesLiveReset()
{
	RoomTilesSessionReset();
	finish;
}

static void LoadRoomTilesParse(GMReal buffer, GMReal tileLayerList, std::string& err)
{
	UINT version = (UINT)gm::buffer_read_uint8(buffer);

	UINT num;
	if (version == 0)
	{
		num = static_cast<UINT>(gm::buffer_read_uint32(buffer));

		for (UINT i = 0; i < num; ++i)
		{
			gm::buffer_read_int32(buffer);
			gm::buffer_read_string(buffer);
		}
	}
	else if (version >= 2)
	{
		num = static_cast<UINT>(gm::buffer_read_uint16(buffer));
		int layerList = static_cast<int>(tileLayerList);

		gm::ds_list_clear(layerList);
		for (UINT i = 0; i < num; ++i)
			gm::ds_list_add(layerList, gm::buffer_read_int32(buffer));
	}

	std::vector<int> resList;
	std::vector<bool> resExistsList;

	// 增量编号：与编辑器全量快照的编号同规则，按 .bin 条目序从 1 连续递增：
	// tiles → sprites → objects；资源不存在被跳过的条目也占号，否则后续编号整体错位。
	// delta 的删除/更新 op 引用这批编号，全量解析不登记会让全量创建的实体删不掉，
	// 删旧+加新的更新因此在游戏里留下旧副本。
	UINT liveId = 0;

	// Tiles
	num = static_cast<UINT>(gm::buffer_read_uint32(buffer));
	resList.reserve(num);
	resExistsList.reserve(num);

	for (UINT i = 0; i < num; ++i)
	{
		std::string name = gm::buffer_read_string(buffer);
		int back = static_cast<int>(GetResourceCached(name));
		resList.push_back(back);

		if (!gm::background_exists(back))
		{
			err += "在 scrLoadRoomTiles() 中，背景 (" + name + ") 不存在。\n";
			resExistsList.push_back(false);
		}
		else
			resExistsList.push_back(true);
	}

	num = static_cast<UINT>(gm::buffer_read_uint32(buffer));
	for (UINT i = 0; i < num; ++i)
	{
		++liveId;

		int pos = static_cast<int>(gm::buffer_read_int32(buffer));
		if (!resExistsList[pos])
		{
			gm::buffer_jump(buffer, 9 * 4 + 1);
			if (version >= 1)
				gm::buffer_jump(buffer, 4);

			continue;
		}

		int left = static_cast<int>(gm::buffer_read_int32(buffer));
		int top = static_cast<int>(gm::buffer_read_int32(buffer));
		int width = static_cast<int>(gm::buffer_read_int32(buffer));
		int height = static_cast<int>(gm::buffer_read_int32(buffer));
		GMReal x = gm::buffer_read_int32(buffer);
		GMReal y = gm::buffer_read_int32(buffer);
		int depth = static_cast<int>(gm::buffer_read_int32(buffer));
		GMReal xscale = gm::buffer_read_float32(buffer);
		GMReal yscale = gm::buffer_read_float32(buffer);

		int tile = gm::tile_add(resList[pos], left, top, width, height, x, y, depth);
		gm::tile_set_scale(tile, xscale, yscale);
		gm::tile_set_alpha(tile, gm::buffer_read_uint8(buffer) / 255);

		if (version >= 1)
			gm::tile_set_blend(tile, (int)gm::buffer_read_uint32(buffer));

		LiveTiles.push_back(tile);
		s_tileById[liveId] = tile;
	}

	resList.clear();
	resExistsList.clear();

	// Sprites
	num = static_cast<UINT>(gm::buffer_read_uint32(buffer));
	resList.reserve(num);
	resExistsList.reserve(num);

	for (UINT i = 0; i < num; ++i)
	{
		std::string name = gm::buffer_read_string(buffer);
		int spr = static_cast<int>(GetResourceCached(name));
		resList.push_back(spr);

		if (!SpriteExistsDual(spr))
		{
			err += "在 scrLoadRoomTiles() 中，Sprite (" + name + ") 不存在。\n";
			resExistsList.push_back(false);
		}
		else
			resExistsList.push_back(true);
	}

	num = static_cast<UINT>(gm::buffer_read_uint32(buffer));
	for (UINT i = 0; i < num; ++i)
	{
		++liveId;

		int pos = static_cast<int>(gm::buffer_read_int32(buffer));
		if (!resExistsList[pos])
		{
			gm::buffer_jump(buffer, 8 * 4 + 2);
			if (version >= 1)
				gm::buffer_jump(buffer, 4);

			continue;
		}

		int map = gm::ds_map_create();
		gm::ds_map_add(map, "sprite", resList[pos]);
		gm::ds_map_add(map, "scrollX", gm::buffer_read_float32(buffer));
		gm::ds_map_add(map, "scrollY", gm::buffer_read_float32(buffer));
		gm::ds_map_add(map, "curIndex", gm::buffer_read_int32(buffer));
		gm::ds_map_add(map, "x", gm::buffer_read_int32(buffer));
		gm::ds_map_add(map, "y", gm::buffer_read_int32(buffer));
		gm::ds_map_add(map, "xscale", gm::buffer_read_float32(buffer));
		gm::ds_map_add(map, "yscale", gm::buffer_read_float32(buffer));
		gm::ds_map_add(map, "alpha", gm::buffer_read_uint8(buffer) / 255);
		gm::ds_map_add(map, "speed", gm::buffer_read_float32(buffer));

		if (version >= 1)
			gm::ds_map_add(map, "blend", gm::buffer_read_uint32(buffer));

		if (gm::ds_map_find_value(map, "speed") != 0)
			gm::ds_map_replace(map, "curIndex", 0);

		size_t listPos = static_cast<size_t>(gm::buffer_read_uint8(buffer));
		if (listPos >= DrawSpritesList.size())
		{
			err += "在 scrLoadRoomTiles() 中，层 " + std::to_string(listPos) + " 不存在。\n";
			continue;
		}

		gm::ds_list_add(DrawSpritesList[listPos], map);
		LiveSpriteRef ref = { DrawSpritesList[listPos],
			gm::ds_list_size(DrawSpritesList[listPos]) - 1, map };
		LiveSprites.push_back(ref);
		s_sprRefById[liveId] = ref;
	}

	resList.clear();
	resExistsList.clear();

	// Objects
	if (version >= 3)
	{
		num = static_cast<UINT>(gm::buffer_read_uint32(buffer));
		resList.reserve(num);
		resExistsList.reserve(num);

		for (UINT i = 0; i < num; ++i)
		{
			std::string name = gm::buffer_read_string(buffer);
			int obj = static_cast<int>(GetResourceCached(name));
			resList.push_back(obj);

			if (!gm::object_exists(obj))
			{
				err += "在 scrLoadRoomTiles() 中，Object (" + name + ") 不存在。\n";
				resExistsList.push_back(false);
			}
			else
				resExistsList.push_back(true);
		}

		std::vector<std::pair<int, std::string>> iccList;

		num = static_cast<UINT>(gm::buffer_read_uint32(buffer));
		for (UINT i = 0; i < num; ++i)
		{
			++liveId;

			int pos = static_cast<int>(gm::buffer_read_int32(buffer));
			if (!resExistsList[pos])
			{
				gm::buffer_jump(buffer, 4 * 4);
				gm::buffer_read_string(buffer);
				gm::buffer_read_string(buffer);
				continue;
			}

			GMReal x = gm::buffer_read_int32(buffer);
			GMReal y = gm::buffer_read_int32(buffer);
			GMReal xscale = gm::buffer_read_float32(buffer);
			GMReal yscale = gm::buffer_read_float32(buffer);
			std::string uid = gm::buffer_read_string(buffer);
			std::string icc = gm::buffer_read_string(buffer);

			int id = gm::instance_create(x, y, resList[pos]);
			instance_set_scale(id, xscale, yscale);
			LiveInstances.push_back(id);
			PendingRoomStart.push_back(id);
			s_instById[liveId] = id;

			if (!icc.empty())
				iccList.emplace_back(id, icc);
		}

		// ICC 逐条执行：攒成单个代码单元时，任一 ICC 里的 exit 会结束整个单元，
		// 其后所有实例的 ICC 都不再执行。
		for (const auto& it : iccList)
			gm::execute_string("with " + std::to_string(it.first) + " {\n" + it.second + "\n}\n");
	}

	// 摘要记实际创建数：资源不存在被跳过的条目不计数
	s_lastSummary = "tiles=" + std::to_string(LiveTiles.size()) +
		" spr=" + std::to_string(LiveSprites.size()) +
		" obj=" + std::to_string(LiveInstances.size());
}

expReal LoadRoomTiles(GMString path, GMReal tileLayerList)
{
	try
	{
		if (!std::filesystem::exists(path))
			fail;

		RoomTilesSessionReset();

		GMReal buffer = gm::buffer_create();
		gm::buffer_read_from_file(buffer, path);

		std::string err = "";
		LoadRoomTilesParse(buffer, tileLayerList, err);

		gm::buffer_destroy(buffer);

		if (err != "")
			throw std::runtime_error(err);

		DispatchRoomStart();
		finish;
	}
	simplecatch("scrLoadRoomTiles()", 0)
}

// 同房间热重载：清除上次生成的内容后，从内存 buffer 解析整房数据。
// buffer 由游戏侧持有（socket 收到的消息），DLL 不负责销毁。
expReal LoadRoomTilesBuffer(GMReal buffer, GMReal tileLayerList)
{
	try
	{
		LiveRoomCleanup();

		std::string err = "";
		LoadRoomTilesParse(buffer, tileLayerList, err);

		if (err != "")
			throw std::runtime_error(err);

		DispatchRoomStart();
		finish;
	}
	simplecatch("LoadRoomTilesBuffer()", 0)
}

// buffer_read_int32 以 GMReal 返回，直接 to_string(double) 会带 6 位小数
static std::string IntStr(GMReal v)
{
	return std::to_string(static_cast<int>(v));
}

// Live 增量应用：buffer 位置位于 delta 头（游戏侧已读过 type 与房间名）。
// 头 = u32 seq + u32 opCount + ops；op 字段序与编辑器 liveRoom.ts 编码严格一致。
// 返回：1 = 已应用；2 = 序号失步（调用方发请求，编辑器回全量）；0 = 应用出错（同上）。
// 实体更新（编辑器以删+加同 id 表达）：瓦片/精灵定向重建，对象重建会重跑 ICC。
expReal LoadRoomTilesDelta(GMReal buffer, GMReal tileLayerList)
{
	try
	{
		UINT seq = static_cast<UINT>(gm::buffer_read_uint32(buffer));
		if (seq != s_expectedSeq + 1)
			return 2;
		s_expectedSeq = seq;

		std::string err = "";
		std::vector<std::pair<int, std::string>> iccList;
		UINT opCount = static_cast<UINT>(gm::buffer_read_uint32(buffer));

		// 摘要整批成功后才写入 s_lastSummary；批小逐 op 明细，批大聚合计数
		bool recordDetail = opCount <= DeltaDetailMaxOps;
		std::string summary = "seq=" + std::to_string(seq) + " ops=" + std::to_string(opCount) + ":";
		std::string detail;
		UINT addTile = 0, delTile = 0, addSpr = 0, delSpr = 0, addObj = 0, delObj = 0, setLayers = 0;

		for (UINT i = 0; i < opCount; ++i)
		{
			UINT kind = static_cast<UINT>(gm::buffer_read_uint8(buffer));

			if (kind == 0) // addTile
			{
				int id = static_cast<int>(gm::buffer_read_uint32(buffer));
				std::string reso = gm::buffer_read_string(buffer);
				int left = static_cast<int>(gm::buffer_read_int32(buffer));
				int top = static_cast<int>(gm::buffer_read_int32(buffer));
				int width = static_cast<int>(gm::buffer_read_int32(buffer));
				int height = static_cast<int>(gm::buffer_read_int32(buffer));
				GMReal x = gm::buffer_read_int32(buffer);
				GMReal y = gm::buffer_read_int32(buffer);
				int depth = static_cast<int>(gm::buffer_read_int32(buffer));
				GMReal xscale = gm::buffer_read_float32(buffer);
				GMReal yscale = gm::buffer_read_float32(buffer);
				GMReal alpha = gm::buffer_read_uint8(buffer) / 255;
				int blend = static_cast<int>(gm::buffer_read_uint32(buffer));

				++addTile;
				if (recordDetail)
					detail += " +tile " + reso + " (" + IntStr(x) + "," + IntStr(y) + ") d" + std::to_string(depth);

				int back = GetResourceCached(reso);
				if (!gm::background_exists(back))
				{
					err += "delta addTile 背景 (" + reso + ") 不存在。\n";
					continue;
				}
				int tile = gm::tile_add(back, left, top, width, height, x, y, depth);
				gm::tile_set_scale(tile, xscale, yscale);
				gm::tile_set_alpha(tile, alpha);
				gm::tile_set_blend(tile, blend);
				LiveTiles.push_back(tile);
				s_tileById[id] = tile;
			}
			else if (kind == 1) // delTile
			{
				int id = static_cast<int>(gm::buffer_read_uint32(buffer));
				++delTile;
				if (recordDetail)
					detail += " -tile #" + std::to_string(id);

				auto it = s_tileById.find(id);
				if (it != s_tileById.end())
				{
					if (gm::tile_exists(it->second))
						gm::tile_delete(it->second);
					s_tileById.erase(it);
				}
			}
			else if (kind == 2) // addSprite
			{
				int id = static_cast<int>(gm::buffer_read_uint32(buffer));
				std::string reso = gm::buffer_read_string(buffer);
				GMReal scrollX = gm::buffer_read_float32(buffer);
				GMReal scrollY = gm::buffer_read_float32(buffer);
				int curIndex = static_cast<int>(gm::buffer_read_int32(buffer));
				int x = static_cast<int>(gm::buffer_read_int32(buffer));
				int y = static_cast<int>(gm::buffer_read_int32(buffer));
				GMReal xscale = gm::buffer_read_float32(buffer);
				GMReal yscale = gm::buffer_read_float32(buffer);
				GMReal alpha = gm::buffer_read_uint8(buffer) / 255;
				GMReal speed = gm::buffer_read_float32(buffer);
				int blend = static_cast<int>(gm::buffer_read_uint32(buffer));
				size_t listPos = static_cast<size_t>(gm::buffer_read_uint8(buffer));

				++addSpr;
				if (recordDetail)
					detail += " +spr " + reso + " (" + std::to_string(x) + "," + std::to_string(y) + ") L" + std::to_string(listPos);

				int spr = GetResourceCached(reso);
				if (!SpriteExistsDual(spr))
				{
					err += "delta addSprite 精灵 (" + reso + ") 不存在。\n";
					continue;
				}
				if (listPos >= DrawSpritesList.size())
				{
					err += "delta addSprite 层 " + std::to_string(listPos) + " 不存在。\n";
					continue;
				}

				int map = gm::ds_map_create();
				gm::ds_map_add(map, "sprite", spr);
				gm::ds_map_add(map, "scrollX", scrollX);
				gm::ds_map_add(map, "scrollY", scrollY);
				gm::ds_map_add(map, "curIndex", curIndex);
				gm::ds_map_add(map, "x", x);
				gm::ds_map_add(map, "y", y);
				gm::ds_map_add(map, "xscale", xscale);
				gm::ds_map_add(map, "yscale", yscale);
				gm::ds_map_add(map, "alpha", alpha);
				gm::ds_map_add(map, "speed", speed);
				gm::ds_map_add(map, "blend", blend);
				if (speed != 0)
					gm::ds_map_replace(map, "curIndex", 0);

				gm::ds_list_add(DrawSpritesList[listPos], map);
				LiveSpriteRef ref = { DrawSpritesList[listPos],
					gm::ds_list_size(DrawSpritesList[listPos]) - 1, map };
				LiveSprites.push_back(ref);
				s_sprRefById[id] = ref;
			}
			else if (kind == 3) // delSprite
			{
				int id = static_cast<int>(gm::buffer_read_uint32(buffer));
				++delSpr;
				if (recordDetail)
					detail += " -spr #" + std::to_string(id);

				auto it = s_sprRefById.find(id);
				if (it != s_sprRefById.end())
				{
					int list = it->second.list;
					int pos = it->second.pos;
					int map = it->second.map;
					if (pos >= 0 && pos < gm::ds_list_size(list)
						&& (int)gm::ds_list_find_value(list, pos) == map)
					{
						gm::ds_list_delete(list, pos);
						gm::ds_map_destroy(map);
						AdjustSpritePositionsAfterDelete(list, pos);
					}
					// 位置对不上：条目已漂移，放弃定向删除（保留下来的 map 交由下次全量清理）
					s_sprRefById.erase(it);
				}
			}
			else if (kind == 4) // addObject
			{
				int id = static_cast<int>(gm::buffer_read_uint32(buffer));
				std::string reso = gm::buffer_read_string(buffer);
				GMReal x = gm::buffer_read_int32(buffer);
				GMReal y = gm::buffer_read_int32(buffer);
				GMReal xscale = gm::buffer_read_float32(buffer);
				GMReal yscale = gm::buffer_read_float32(buffer);
				std::string uid = gm::buffer_read_string(buffer);
				std::string icc = gm::buffer_read_string(buffer);

				++addObj;
				if (recordDetail)
					detail += " +obj " + reso + " (" + IntStr(x) + "," + IntStr(y) + ")";

				int obj = GetResourceCached(reso);
				if (!gm::object_exists(obj))
				{
					err += "delta addObject 对象 (" + reso + ") 不存在。\n";
					continue;
				}
				int iid = gm::instance_create(x, y, obj);
				instance_set_scale(iid, xscale, yscale);
				LiveInstances.push_back(iid);
				s_instById[id] = iid;
				if (!icc.empty())
					iccList.emplace_back(iid, icc);
			}
			else if (kind == 5) // delObject
			{
				int id = static_cast<int>(gm::buffer_read_uint32(buffer));
				++delObj;
				if (recordDetail)
					detail += " -obj #" + std::to_string(id);

				auto it = s_instById.find(id);
				if (it != s_instById.end())
				{
					SilentDestroyById(it->second);
					s_instById.erase(it);
				}
			}
			else if (kind == 6) // setLayers
			{
				int layerList = static_cast<int>(tileLayerList);
				UINT n = static_cast<UINT>(gm::buffer_read_uint16(buffer));
				++setLayers;
				if (recordDetail)
					detail += " layers " + std::to_string(n);

				gm::ds_list_clear(layerList);
				for (UINT k = 0; k < n; ++k)
					gm::ds_list_add(layerList, gm::buffer_read_int32(buffer));
			}
			else
			{
				err += "delta 未知 op kind " + std::to_string(kind) + "。\n";
			}
		}

		// ICC 逐条执行：攒成单个代码单元时，任一 ICC 里的 exit 会结束整个单元，
		// 其后所有实例的 ICC 都不再执行。
		for (const auto& it : iccList)
			gm::execute_string("with " + std::to_string(it.first) + " {\n" + it.second + "\n}\n");

		if (err != "")
			throw std::runtime_error(err);

		if (recordDetail)
			summary += detail;
		else
		{
			// 聚合只列本批实际出现的 op 类别
			if (addTile > 0) summary += " +tile" + std::to_string(addTile);
			if (delTile > 0) summary += " -tile" + std::to_string(delTile);
			if (addSpr > 0) summary += " +spr" + std::to_string(addSpr);
			if (delSpr > 0) summary += " -spr" + std::to_string(delSpr);
			if (addObj > 0) summary += " +obj" + std::to_string(addObj);
			if (delObj > 0) summary += " -obj" + std::to_string(delObj);
			if (setLayers > 0) summary += " layers" + std::to_string(setLayers);
		}
		s_lastSummary = summary;

		finish;
	}
	simplecatch("LoadRoomTilesDelta()", 0)
}

// 取回最近一次房间操作摘要：全量=创建统计，增量=整批 op 摘要；
// 会话重置（切房/整房重载）后为空串，调用方据此跳过拼接
expString RoomTilesLastSummary()
{
	try
	{
		return string_to_cstr(s_lastSummary);
	}
	simplecatch("RoomTilesLastSummary()", "")
}
