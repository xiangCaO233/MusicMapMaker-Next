#pragma once

#include "config/AppConfig.h"
#include "config/skin/translation/Translation.h"

namespace MMM::UI
{
/// @brief 翻译资源独立于移动端二进制更新，首次安装和旧资源包可显示默认文案。
/// @param key 正常生效的语言字典键，皮肤仍可覆盖其值。
/// @param zh 简体中文默认文案，随二进制提供。
/// @param en 英文默认文案，用于英文与其他尚缺少该键的语言。
/// @return 指向翻译器的稳定文本或者静态默认字符串。
/// @warning 游玩 HUD 每帧读取，只查询翻译缓存，不访问资源文件。
inline const char* mobilePlayText(const char* key, const char* zh,
                                  const char* en)
{
    // 用默认文案作为 translate 的回退；旧资源文件中的其他内容继续由皮肤管理。
    const auto& settings = Config::AppConfig::instance().getEditorSettings();
    return Translation::getActiveTranslator()
        .translate(Hash::hashString(key),
                   settings.language == "zh_cn" ? zh : en)
        .data();
}
}  // namespace MMM::UI
