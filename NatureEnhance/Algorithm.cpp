#include "Main.h"
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>
#include <unordered_map>
#include <algorithm>

namespace
{

    // 组常量都在 10000 以下，食材 id 从 30001 起
    constexpr int kGroupIdBound = 10000;

    // 每个可展开组占一位掩码；实际只可能是食材类型常量那么多个
    constexpr std::size_t kMaxExpandableGroups = 62;

    std::vector<int> DSListToVector(GMReal list)
    {
        int listID = static_cast<int>(list);
        int size = gm::ds_list_size(listID);

        std::vector<int> result;
        result.reserve(size);
        for (int i = 0; i < size; ++i)
            result.push_back(static_cast<int>(gm::ds_list_find_value(listID, i).real()));

        return result;
    }

    std::unordered_map<int, int> DSMapToCPPMap(GMReal map)
    {
        int mapID = static_cast<int>(map);
        int size = gm::ds_map_size(mapID);

        std::unordered_map<int, int> result;
        gm::CGMVariable key = gm::ds_map_find_first(mapID);

        for (int i = 0; i < size; ++i)
        {
            result[static_cast<int>(key.real())] =
                static_cast<int>(gm::ds_map_find_value(mapID, key).real());
            key = gm::ds_map_find_next(mapID, key);
        }

        return result;
    }

    // 变体排序用的字符串键：十进制串用 | 拼接，与食材 id 的大小序不同
    std::string JoinItems(const std::vector<int>& items)
    {
        std::string out;
        for (std::size_t i = 0; i < items.size(); ++i)
        {
            if (i > 0)
                out += '|';
            out += std::to_string(items[i]);
        }

        return out;
    }

    struct Variant
    {
        std::vector<int> items;
        int concreteCount = 0;
        std::string key;
    };

} // namespace

expReal ExpandIngredientList(GMReal ingreList, GMReal ingreTypeMap)
{
    try
    {
        std::vector<int> ingredients = DSListToVector(ingreList);
        std::unordered_map<int, int> typeOf = DSMapToCPPMap(ingreTypeMap);

        std::vector<int> groupIds;
        std::vector<int> groupOf(ingredients.size());
        std::vector<char> bare(ingredients.size());
        std::vector<char> hasConcrete;
        std::unordered_map<int, int> groupIndex;

        // 归组：组常量本身成组，登记过的食材归到类型组，未登记的食材自成一组
        for (std::size_t i = 0; i < ingredients.size(); ++i)
        {
            int item = ingredients[i];
            int group = item;

            if (item >= kGroupIdBound)
            {
                auto it = typeOf.find(item);
                if (it != typeOf.end())
                    group = it->second;
            }

            auto it = groupIndex.find(group);
            int index;
            if (it == groupIndex.end())
            {
                index = static_cast<int>(groupIds.size());
                groupIndex[group] = index;
                groupIds.push_back(group);
                hasConcrete.push_back(0);
            }
            else
                index = it->second;

            groupOf[i] = index;
            bare[i] = group == item ? 1 : 0;
            if (group != item)
                hasConcrete[index] = 1;
        }

        // 只有同时出现过裸组与具体食材的组才有展开选择
        std::vector<int> expandable;
        for (std::size_t g = 0; g < groupIds.size(); ++g)
        {
            if (hasConcrete[g])
                expandable.push_back(static_cast<int>(g));
        }

        std::size_t n = expandable.size();
        if (n > kMaxExpandableGroups)
            throw std::runtime_error("ExpandIngredientList 的可展开组过多");

        std::vector<char> keep(groupIds.size());
        std::vector<char> emitted(groupIds.size());

        // 各掩码至少在某个展开组的表示上不同，产出必然互异
        std::uint64_t masks = std::uint64_t{1} << n;
        std::vector<Variant> variants;

        for (std::uint64_t mask = 0; mask < masks; ++mask)
        {
            std::fill(keep.begin(), keep.end(), 0);
            for (std::size_t b = 0; b < n; ++b)
            {
                if ((mask >> b) & 1)
                    keep[expandable[b]] = 1;
            }
            std::fill(emitted.begin(), emitted.end(), 0);

            Variant variant;
            variant.items.reserve(ingredients.size());

            for (std::size_t i = 0; i < ingredients.size(); ++i)
            {
                int g = groupOf[i];
                if (keep[g])
                {
                    if (!bare[i])
                    {
                        variant.items.push_back(ingredients[i]);
                        ++variant.concreteCount;
                    }
                }
                else if (!emitted[g])
                {
                    variant.items.push_back(groupIds[g]);
                    emitted[g] = 1;
                }
            }

            variant.key = JoinItems(variant.items);
            variants.push_back(std::move(variant));
        }

        // 具体食材多的优先，其次组合长的，最后按字符串键升序
        std::sort(variants.begin(), variants.end(),
            [](const Variant& a, const Variant& b)
            {
                if (a.concreteCount != b.concreteCount)
                    return a.concreteCount > b.concreteCount;
                if (a.items.size() != b.items.size())
                    return a.items.size() > b.items.size();
                return a.key < b.key;
            });

        int result = gm::ds_list_create();
        for (const Variant& variant : variants)
        {
            int sublist = gm::ds_list_create();
            for (int item : variant.items)
                gm::ds_list_add(sublist, item);
            gm::ds_list_add(result, sublist);
        }

        return result;
    }
    simplecatch("ExpandIngredientList", gm::noone)
}
