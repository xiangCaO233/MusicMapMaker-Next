#pragma once

#include <mutex>

namespace MMM::Config
{
/// @brief 在后台生成静态画布批次期间固定当前皮肤代际。
/// @details 换肤时先取得此锁，再取得会话锁。导出线程必须先释放会话锁，
/// 再尝试借用皮肤，且在开始逐行编码 PNG 前归还。常规绘制不需要此锁。
/// @warning 仅限换肤发布及后台导出使用，不得在逐帧路径等待。
[[nodiscard]] std::mutex& skinPublicationMutex();
}  // namespace MMM::Config
