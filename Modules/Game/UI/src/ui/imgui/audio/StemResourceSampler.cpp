#include "StemResourceSampler.h"

#ifndef __ANDROID__

#    include <SDL3/SDL_loadso.h>

#    include <algorithm>
#    include <array>
#    include <cmath>
#    include <cstddef>
#    include <filesystem>
#    include <fstream>
#    include <iterator>
#    include <numeric>
#    include <optional>
#    include <string>
#    include <string_view>
#    include <unordered_map>
#    include <vector>

// 平台头只用于采样器实现，部署和绘图层不依赖系统计数器类型。
#    if defined(_WIN32)
#        include <pdh.h>
#        include <pdhmsg.h>
#        include <windows.h>
#    elif defined(__APPLE__)
#        include <mach/mach.h>
#        include <sys/sysctl.h>
#    endif

namespace MMM::UI
{
namespace
{
/// @brief 空闲和总 CPU 累计计数。在采样间隔内做差得到占用率。
/// @details 平台计数单位各不相同，但同次测量的两个计数单位一致。
/// 不读取瞬时频率，因此超频、降频和逻辑核数量不改变百分比的定义。
struct CpuTicks {
    /// @brief 调度器未执行应用工作的累计时间。
    std::uint64_t idle;
    /// @brief 所有逻辑处理器的累计时间。
    std::uint64_t total;
};

/// @brief 无效或已重置的计数器没有百分比；有效数据收敛到显示范围。
float percent(std::uint64_t used, std::uint64_t total)
{
    // 计数重置或读到不一致的快照时保留空值，以免显示一次假的尖峰。
    // 零占用是有效数据，只把无分母或超出容量的结果判成不可用。
    if ( total == 0 || used > total ) return -1.0F;
    return 100.0F * static_cast<float>(used) / static_cast<float>(total);
}

#    if defined(_WIN32)
/// @brief FILETIME 的两个字段按无符号计数拼接，避免符号扩展。
/// @details 系统 API 以两个 32 位字段交付 100 ns 累计计数。
/// 先提升高位再移位，32 位构建也按同样精度计算。
std::uint64_t ticks(FILETIME value)
{
    return (static_cast<std::uint64_t>(value.dwHighDateTime) << 32) |
           value.dwLowDateTime;
}
#    endif

/// @brief 获取整机 CPU 累计值。平台取数失败时不重用旧采样点。
/// @return 逻辑 CPU 聚合计数，失败时留空并由下一次测量重建基线。
/// @warning 后台线程读取系统数据，Linux 需要访问 procfs。
std::optional<CpuTicks> cpuTicks()
{
#    if defined(_WIN32)
    // 三项来自同一次调用，避免跨调用采样导致时间边界不一致。
    FILETIME idle{}, kernel{}, user{};
    // GetSystemTimes 的 kernel 已包含 idle，不能再额外将 idle 加入分母。
    if ( GetSystemTimes(&idle, &kernel, &user) )
        return CpuTicks{ ticks(idle), ticks(kernel) + ticks(user) };
#    elif defined(__APPLE__)
    // 宿主统计包含各 CPU 状态，不需要逐个核创建或保存端口。
    host_cpu_load_info_data_t load{};
    mach_msg_type_number_t    count  = HOST_CPU_LOAD_INFO_COUNT;
    const auto                host   = mach_host_self();
    const auto                status = host_statistics(
        host, HOST_CPU_LOAD_INFO, reinterpret_cast<host_info_t>(&load), &count);
    // mach_host_self 返回发送权。每次查询归还，长时间分离也不会积累引用。
    mach_port_deallocate(mach_task_self(), host);
    // CPU 重启或计数器回卷由采样间隔处理。
    // 仅在返回完整计数时使用该次读取，避免以零值覆盖旧基线。
    if ( status == KERN_SUCCESS )
        return CpuTicks{ load.cpu_ticks[CPU_STATE_IDLE],
                         std::accumulate(std::begin(load.cpu_ticks),
                                         std::end(load.cpu_ticks),
                                         std::uint64_t{}) };
#    elif defined(__linux__)
    // cpu 行为所有核的汇总，后续 cpuN 行只用于单核分析。
    std::ifstream                source("/proc/stat");
    std::string                  name;
    std::array<std::uint64_t, 8> fields{};
    // guest 与 guest_nice 已计入 user/nice，读取前八列避免重复。
    // 整份快照只打开一次，避免各列分别读取时跨过一个采样间隔。
    if ( source >> name && name == "cpu" ) {
        for ( auto& tick : fields )
            if ( !(source >> tick) ) return std::nullopt;
        // 宿主等待 I/O 时没有执行用户或内核计算，计入空闲。
        return CpuTicks{ fields[3] + fields[4],
                         std::accumulate(
                             fields.begin(), fields.end(), std::uint64_t{}) };
    }
#    endif
    return std::nullopt;
}

/// @brief 获取整机物理内存占用。Linux 使用 MemAvailable
/// 避免将可回收缓存算作已用。
/// @details Windows 使用系统报告的物理内存；macOS 根据可回收页估计。
/// 各平台以各自的物理页可用口径呈现，均不计文件交换空间。
/// @warning 只在文件线程读取，每秒一次。
float memoryUsage()
{
#    if defined(_WIN32)
    MEMORYSTATUSEX status{};
    // 结构大小由调用方提供，否则系统拒绝填充内存计数。
    status.dwLength = sizeof(status);
    // 一次系统查询同时给出总量和可用量，口径与设备物理 RAM 对齐。
    if ( GlobalMemoryStatusEx(&status) )
        return percent(status.ullTotalPhys - status.ullAvailPhys,
                       status.ullTotalPhys);
#    elif defined(__APPLE__)
    // vm_statistics 的单位是页，hw.memsize 的单位是字节。
    std::uint64_t          total = 0;
    std::size_t            bytes = sizeof(total);
    vm_statistics64_data_t stats{};
    mach_msg_type_number_t count  = HOST_VM_INFO64_COUNT;
    const auto             host   = mach_host_self();
    const auto             status = host_statistics64(
        host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&stats), &count);
    // 即使 VM 查询失败也释放临时发送权。
    mach_port_deallocate(mach_task_self(), host);
    if ( status == KERN_SUCCESS &&
         sysctlbyname("hw.memsize", &total, &bytes, nullptr, 0) == 0 ) {
        // 以空闲与可回收页估计可用内存，比例用于显示趋势。
        // 先提升到 64 位，避免大内存机器转换成字节时溢出。
        const auto available = (static_cast<std::uint64_t>(stats.free_count) +
                                stats.inactive_count) *
                               vm_kernel_page_size;
        if ( available <= total ) return percent(total - available, total);
    }
#    elif defined(__linux__)
    std::ifstream source("/proc/meminfo");
    std::string   line;
    std::uint64_t total = 0;
    // 内核可用内存是估计值，低于总内存才能参与计算。
    std::uint64_t available = 0;
    // 两行的单位均为 KiB。找到 MemAvailable 后不继续扫描后面的统计项。
    std::string key;
    // 逐行只解析两个已知字段，不关联内核输出的其他内存分组。
    while ( source >> key ) {
        if ( key == "MemTotal:" ) source >> total;
        if ( key == "MemAvailable:" ) {
            if ( source >> available && total != 0 && available <= total )
                return percent(total - available, total);
            break;
        }
        // 跳到下一行起点，字段单位及其他计数不会被当成字段名。
        std::getline(source, line);
    }
#    endif
    return -1.0F;
}
}  // namespace

/// @brief 保存差分基线和仅在分离期间打开的可选 GPU 采集器。
/// @details 整个对象由后台任务独占，失败的 GPU 探测不影响 CPU 或内存。
/// GPU 的公开计数器不在所有硬件和驱动上可用，采样用负值表示缺测。
struct StemResourceSampler::Platform {
    // CPU 包含系统其他进程，基线独立于所选模型和推理设备。
    /// @brief 首个样本没有差分，占用暂不可用。
    // 计数器回绕或缺测时替换此项，后续才恢复差分。
    std::optional<CpuTicks> previous = cpuTicks();

#    if defined(_WIN32)
    /// @brief GPU Engine 通配查询的生命周期与任务一致。
    PDH_HQUERY query = nullptr;
    /// @brief WDDM GPU 引擎百分比；没有合适驱动时保持为空。
    // 计数器可缺失，例如只提供软件渲染的虚拟机。
    PDH_HCOUNTER engines = nullptr;
    /// @brief 平台计数器返回的对齐缓冲区，重用容量避免每秒重新分配。
    // 扩容仅在后台查询进行；UI 不持有计数器内存。
    std::vector<std::max_align_t> buffer;

    /// @brief 初始化英文计数器路径，适配本地化 Windows。
    /// @details 旧版驱动和一些虚拟显示设备没有 GPU Engine，对应曲线留空。
    /// 查询对象和计数器一起回收，无需为计数器再维护单独的拥有者。
    Platform()
    {
        // 不连接远程机器、不指定日志文件，只访问 Windows 的实时计数器。
        if ( PdhOpenQueryW(nullptr, 0, &query) == ERROR_SUCCESS ) {
            // 第一次收集提供时间差的起点。后续采样可包含多个进程实例。
            if ( PdhAddEnglishCounterW(
                     query,
                     LR"(\GPU Engine(*)\Utilization Percentage)",
                     0,
                     &engines) == ERROR_SUCCESS )
                PdhCollectQueryData(query);
        }
    }
    /// @brief 关闭查询时一并释放其计数器。
    ~Platform()
    {
        if ( query ) PdhCloseQuery(query);
    }
#    elif defined(__linux__)
    /// @brief GPU 忙碌率 sysfs 文件，仅在构造时枚举显卡目录。
    std::vector<std::filesystem::path> busyPaths;
    /// @brief NVML 符号为可选，普通桌面不需要安装 CUDA 工具或驱动 SDK。
    SDL_SharedObject* nvml = nullptr;
    /// @brief NVML 报告的两个百分比字段，顺序遵循驱动公开 ABI。
    struct Utilization {
        /// @brief GPU 核心在测量周期内的忙碌比例。
        unsigned gpu;
        /// @brief 显存读写忙碌率，当前图表只显示 GPU 核心。
        unsigned memory;
    };
    /// @brief NVIDIA 设备句柄由 NVML 持有，调用关闭后不再使用。
    // 驱动内部拥有设备对象，容器只保存句柄，不进行逐设备销毁。
    std::vector<void*> devices;
    /// @brief 采样时调用驱动取得设备忙碌比例。
    int (*getUsage)(void*, Utilization*) = nullptr;
    /// @brief 成功初始化驱动后应执行的清理函数。
    // 两个任务之间关闭 NVML，显卡驱动按自己的规则管理设备。
    int (*shutdown)() = nullptr;

    /// @brief 初始化可读的 DRM 文件，并在 NVIDIA 驱动存在时初始化 NVML。
    /// @details 启动时探测一次，避免采样中每秒枚举全部 DRM 设备。
    /// 权限不足或驱动卸载时允许部分采样源消失，其他计数仍可使用。
    Platform()
    {
        // 虚拟机、容器或部分显卡可能没有 DRM 忙碌率文件，目录缺失可继续。
        std::error_code error;
        for ( std::filesystem::directory_iterator card("/sys/class/drm", error),
              end;
              !error && card != end;
              card.increment(error) ) {
            // cardN 是设备入口，诸如 card0-DP-1 的连接器不提供独立负载。
            auto name = card->path().filename().string();
            // 文件名过滤先于探测，避免每个输出接口都带来一次无效读取。
            if ( !name.starts_with("card") || name.contains('-') ) continue;
            const auto busy = card->path() / "device" / "gpu_busy_percent";
            // 只把当前驱动确实开放的计数器加入采样列表。
            if ( std::ifstream(busy) ) busyPaths.push_back(busy);
        }
        // 动态加载驱动只尝试一次。缺库时保留 DRM 值或报告不可用。
        nvml = SDL_LoadObject("libnvidia-ml.so.1");
        if ( !nvml ) return;
        // 仅绑定初始化、枚举、读取以及配对的关闭接口。动态库中缺少
        // 任意符号时跳过 NVIDIA 采样，确保没有半初始化的驱动状态。
        const auto init =
            reinterpret_cast<int (*)()>(SDL_LoadFunction(nvml, "nvmlInit_v2"));
        const auto close =
            reinterpret_cast<int (*)()>(SDL_LoadFunction(nvml, "nvmlShutdown"));
        // 采用带版本后缀的设备查询，保证枚举和句柄获取使用同一套 ABI。
        const auto countDevices = reinterpret_cast<int (*)(unsigned*)>(
            SDL_LoadFunction(nvml, "nvmlDeviceGetCount_v2"));
        const auto getDevice = reinterpret_cast<int (*)(unsigned, void**)>(
            SDL_LoadFunction(nvml, "nvmlDeviceGetHandleByIndex_v2"));
        // 利用率由驱动计算，不在编辑器中根据显存大小推断运行负载。
        getUsage = reinterpret_cast<int (*)(void*, Utilization*)>(
            SDL_LoadFunction(nvml, "nvmlDeviceGetUtilizationRates"));
        if ( !init || !close || !countDevices || !getDevice || !getUsage ||
             init() != 0 )
            return;
        // 只有初始化成功才持有一次 NVML 引用；即使枚举失败也要配对释放。
        shutdown       = close;
        unsigned count = 0;
        if ( countDevices(&count) != 0 ) return;
        // 单块卡可能不可访问，不必因此丢弃其他已取得的句柄。
        for ( unsigned index = 0; index < count; ++index ) {
            // 失败时 NVML 不保证填写句柄，本轮初始化为无效。
            void* device = nullptr;
            if ( getDevice(index, &device) == 0 ) devices.push_back(device);
        }
    }
    /// @brief 关闭 NVML，再释放动态库以避免调用已卸载的地址。
    ~Platform()
    {
        if ( shutdown ) shutdown();
        if ( nvml ) SDL_UnloadObject(nvml);
    }
#    endif

    /// @brief 读取活跃 GPU 或引擎中的最高占用。值为空时不画成 0%。
    /// @details 各设备可同时工作，取最大值可在统一百分比轴上看到瓶颈，
    /// 不把并发工作的设备加在一起显示为超过 100%。
    /// @warning 后台取值可能进入驱动或读取 sysfs。
    float gpuUsage()
    {
        // 使用负值起步，驱动有效报告 0% 时仍可绘制空闲曲线。
        float result = -1.0F;
#    if defined(_WIN32)
        // 查询集合未就绪时保留空曲线，不尝试向驱动安装任何组件。
        if ( !engines || PdhCollectQueryData(query) != ERROR_SUCCESS )
            return result;
        // 活跃实例数随系统进程变化。先查询字节数，再按该字节数申请空间。
        DWORD size = 0;
        // 返回的数量只在成功查询后可用于遍历。
        DWORD count = 0;
        if ( PdhGetFormattedCounterArrayW(
                 engines, PDH_FMT_DOUBLE, &size, &count, nullptr) !=
             PDH_MORE_DATA )
            return result;
        // PDH 在同一缓冲区返回结构与名称，缓冲区必须满足结构对齐。
        buffer.resize((size + sizeof(std::max_align_t) - 1) /
                      sizeof(std::max_align_t));
        auto* items =
            reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
        // 读取时保持缓冲区大小不变，返回的结构和字符串引用共享一次查询。
        // 两次调用间实例有可能增加。缓冲区不足时跳过本秒，下次再按新尺寸读取。
        if ( PdhGetFormattedCounterArrayW(
                 engines, PDH_FMT_DOUBLE, &size, &count, items) !=
             ERROR_SUCCESS )
            return result;
        // 同一引擎的多个进程实例合计为设备占用，取最高引擎而非全卡相加。
        // luid 后缀包括显卡、物理节点与引擎标识，不能只用引擎类型聚合。
        // 名称只借用本次查询的内存，不跨越下一次可能移动缓冲区的查询。
        std::unordered_map<std::wstring_view, double> utilization;
        for ( DWORD i = 0; i < count; ++i ) {
            const auto& item  = items[i];
            const auto& value = item.FmtValue;
            // 引擎刚出现或退出时，单个实例可能没有足够的差分数据。
            if ( value.CStatus != PDH_CSTATUS_VALID_DATA &&
                 value.CStatus != PDH_CSTATUS_NEW_DATA )
                continue;
            // 跳过未定义的百分比，防止其覆盖已经测到的有效引擎。
            if ( !item.szName || !std::isfinite(value.doubleValue) ||
                 value.doubleValue < 0.0 )
                continue;
            // GPU Engine 名称含进程前缀，跨进程聚合时只保留设备和引擎部分。
            std::wstring_view key(item.szName);
            const auto        offset = key.find(L"_luid_");
            if ( offset != key.npos ) key.remove_prefix(offset);
            // 驱动会短时报告多个进程的重叠统计，限制到单引擎的表示范围。
            const auto sum = utilization[key] += value.doubleValue;
            result = std::max(result, static_cast<float>(std::min(sum, 100.0)));
        }
#    elif defined(__linux__)
        // 每次重新打开 sysfs 文件可读取最新快照。驱动解绑时丢弃该样本。
        for ( const auto& path : busyPaths ) {
            float busy = 0.0F;
            // DRM 文件可能返回空数据或非数值；只纳入完整的百分比。
            if ( std::ifstream(path) >> busy && busy >= 0.0F && busy <= 100.0F )
                result = std::max(result, busy);
        }
        // NVML 和 sysfs 可以共存，任一来源有效即可显示最高占用。
        for ( auto* device : devices ) {
            // 当前利用率结构的值在单次 NVML 调用内有效。
            Utilization busy{};
            if ( getUsage(device, &busy) == 0 && busy.gpu <= 100 )
                result = std::max(result, static_cast<float>(busy.gpu));
        }
#    endif
        return result;
    }
};

/// @brief 在采样线程启动计数器，并使第一个有效 CPU 样本可与基线比较。
StemResourceSampler::StemResourceSampler()
    : m_platform(std::make_unique<Platform>())
{
}

/// @brief 在工作线程退出前释放采样器持有的驱动资源。
StemResourceSampler::~StemResourceSampler() = default;

/// @brief 组合独立的系统计数，单个来源失败时保留其余曲线。
/// @details 调用者控制频率，采样器不等待下一秒或主动启动线程。
StemResourceSample StemResourceSampler::sample()
{
    // CPU 运算只比较相邻快照，其余量是当前硬件或系统快照。
    StemResourceSample result;
    const auto         current  = cpuTicks();
    const auto         previous = m_platform->previous;
    // 排除计数器重置或聚集间隔太短的情形，避免无符号差分回卷。
    if ( current && previous && current->total >= previous->total &&
         current->idle >= previous->idle ) {
        // 内核只累积调度时钟，百分比与 UI 计时器刷新速率无关。
        const auto elapsed = current->total - previous->total;
        const auto idle    = current->idle - previous->idle;
        // 聚合空闲差分不应超过总差分，异常区间交给下一轮重建。
        if ( idle <= elapsed ) result.cpu = percent(elapsed - idle, elapsed);
    }
    // 失败后清空基线，下一次以新计数开始，避免跨重置区间计算。
    m_platform->previous = current;
    // 任一 CPU 基线异常都不影响同期的内存与 GPU 样本。
    result.memory = memoryUsage();
    result.gpu    = m_platform->gpuUsage();
    return result;
}
}  // namespace MMM::UI
#endif
