#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace MMM
{
class BeatMap;
class NoteMetadata;
class Project;
struct AudioSampleBinding;
enum class NoteType;
}  // namespace MMM

namespace MMM::Logic
{
/// @brief 物件上尚未继承时间点的 osu! 音效参数。
/// @details 事件移动后才按新的演奏位置查询继承值，避免绑定旧时间点。
struct OsuHitSample {
    /// @brief 自定义编号，零表示继承时间点。
    int m_index{};
    /// @brief 基础音和三个附加音的位图，零表示非 osu! 物件。
    std::uint8_t m_mask{};
    /// @brief 基础音组，零继承当前时间点。
    std::uint8_t m_normal{};
    /// @brief 附加音组，零跟随已解析的基础音组。
    std::uint8_t m_addition{};
    /// @brief 物件百分比，零继承时间点音量。
    std::uint8_t m_volume{};
    /// @brief 差分撤销需区分几何相同但声音不同的物件。
    bool operator==(const OsuHitSample&) const = default;
};

/// @brief 单个声音层的短期视图，不能超过事件或会话索引的生命周期。
struct OsuHitLayer {
    /// @brief 显式键音或谱面音效的资源 ID，空指针表示直接使用内置采样。
    const std::string* m_resource{};
    /// @brief 缺失时使用的常驻音效键，空指针表示该层未启用。
    const std::string* m_builtin{};
    /// @brief 物件继承后音量与显式绑定增益之积。
    float m_gain{};
};

/// @brief 会话私有索引，播放与收集资产复用同一套选择规则。
class OsuHitSounds
{
public:
    /// @brief 将新放置物件的采样组和单选音色写入可往返的谱面字段。
    /// @param metadata 新物件的扩展信息，保留其它编辑器属性。
    /// @param type 仅处理普通 Note 和独立 Hold，滑键沿用专用打击音。
    /// @param bank 组序号，零表示继承。
    /// @param sound 音色序号，零表示使用默认基础音。
    static void applyPlacement(NoteMetadata& metadata, NoteType type, int bank,
                               int sound);

    /// @brief 读取物件显式指定的组和音色，零代表未指定，负值代表多组或多层。
    /// @warning 属性窗口逐帧借用选中物件，不构造文件路径或查询时间线。
    [[nodiscard]] static std::pair<int, int> selection(
        const NoteMetadata& metadata, NoteType type);

    /// @brief 只更新用户提交的列，保留编号、音量、长条终点和其它来源属性。
    /// @param bank 空值保留原组号，零清除显式组。
    /// @param sound 空值保留原位图，零清除显式音色。
    static void editSelection(NoteMetadata& metadata, NoteType type,
                              std::optional<int> bank,
                              std::optional<int> sound);

    /// @brief 事件建立时解析一次，新增物件沿用当前谱面上下文。
    OsuHitSample parse(const NoteMetadata& metadata, NoteType type) const;
    /// @brief 从已登记的项目资源建立索引，不在播放时枚举目录。
    void load(const BeatMap& map, const Project* project);
    /// @brief 时间轴写回后重建继承数据，保留项目资源身份。
    void updateTimings(const BeatMap& map);
    /// @brief 按演奏时间（秒）返回基础、口哨、镲和拍手四个槽位。
    /// @warning 预读与预约热路径，只做二分定位和有界查找，不访问磁盘。
    std::array<OsuHitLayer, 4> resolve(OsuHitSample sample, double seconds,
                                       const AudioSampleBinding* binding) const;
    /// @brief 打包或发布时仅收集被引用且确实存在的相邻文件。
    /// @warning 文件线程低频调用，目录读取不得移入播放、绘制循环。
    static std::vector<std::string> collectFiles(
        const BeatMap& map, const std::filesystem::path& chart);

private:
    /// @brief 红线和绿线均可改变后续采样。
    struct Point {
        /// @brief 毫秒位置，与来源模型保持一致。
        double m_time;
        /// @brief 已应用谱面默认值的音效组。
        int m_bank;
        /// @brief 零跳过谱面，编号一匹配无数字后缀的文件。
        int m_index;
        /// @brief 时间点自身的零音量表示静音。
        int m_volume;
        /// @brief 同时出现的绿线采样设置优先于红线。
        bool m_inherited{};
    };
    /// @brief 同名资源按扩展名优先级选择，保留原始大小写。
    void addFile(const std::string& filename, const std::string& id);
    /// @brief 是否使用 osu! 默认音效，包括该谱中尚无来源字段的新音符。
    bool m_osu{};
    /// @brief 原生 mania 的附加音不会隐式叠加基础音。
    bool m_mania{};
    /// @brief 没有有效时间点时使用的谱面级默认值。
    Point m_default{ 0, 1, 0, 100 };
    /// @brief 相同时间点保留原始顺序，最后一个生效。
    std::vector<Point> m_points;
    /// @brief 按编号与槽位检索扩展名优先级和资源 ID。
    std::map<std::pair<int, int>, std::pair<int, std::string>> m_files;
};
}  // namespace MMM::Logic
