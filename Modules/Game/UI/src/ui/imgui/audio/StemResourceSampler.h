#pragma once

#include <cstdint>
#include <memory>

namespace MMM::UI
{
/// @brief 整机资源占用百分比。负值表示平台未提供有效测量。
struct StemResourceSample {
    /// @brief 所有逻辑处理器的忙碌比例。
    float cpu = -1.0F;
    /// @brief 物理内存已用比例，扣除可供系统重新分配的部分。
    float memory = -1.0F;
    /// @brief 可以采集的显卡或引擎中的最高忙碌比例。
    float gpu = -1.0F;
};

/// @brief 分离文件线程持有的系统采样器，界面只接收轻量测量值。
class StemResourceSampler
{
public:
    /// @brief 初始化可选 GPU 计数器并建立首个 CPU 差分基线。
    StemResourceSampler();
    /// @brief 释放系统计数器和可选驱动句柄。
    ~StemResourceSampler();
    /// @brief 按调用间隔测量整机负载。不支持的计数器返回负值。
    /// @warning 仅后台线程调用，可访问系统计数器或文件。
    StemResourceSample sample();

private:
    /// @brief 不向分离作业的公共头传播平台 API 类型。
    struct Platform;
    /// @brief 平台提供的计数器和采样缓存。
    std::unique_ptr<Platform> m_platform;
};
}  // namespace MMM::UI
