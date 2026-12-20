#pragma once

#include <array>
#include <string_view>

namespace MMM::Config
{
/// @brief osu! 采样组按文件格式的 1、2、3 顺序排列。
/// 每组四个槽位与 hitSound 位从低到高一一对应。
/// 皮肤注册、项目查找与导出共用这张表；编号只属于谱面文件。
/// Normal 同时是组名和基础音名，不能用字符串后缀判断所属的组。
/// 名字不含扩展名，允许谱面为同一个槽位提供不同的编码。
/// 第一个槽位通过旧的 hiteffect.note 键登记，避免破坏现有皮肤配置。
inline constexpr std::array<std::string_view, 12> OSU_HIT_NAMES{
    "normal-hitnormal", "normal-hitwhistle", "normal-hitfinish",
    "normal-hitclap",   "soft-hitnormal",    "soft-hitwhistle",
    "soft-hitfinish",   "soft-hitclap",      "drum-hitnormal",
    "drum-hitwhistle",  "drum-hitfinish",    "drum-hitclap"
};
}  // namespace MMM::Config
