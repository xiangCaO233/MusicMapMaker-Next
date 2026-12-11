#include "logic/ProjectController.h"
#include "ArchiveReadLocale.h"
#include "ProjectControllerState.h"
#include "common/LogicCommands.h"
#include "common/platform/DocumentStorage.h"
#include "config/AppConfig.h"
#include "config/AppPaths.h"
#include "config/CreatorIdentity.h"
#include "config/EditorSettings.h"
#include "config/Utf8Path.h"
#include "event/core/EventBus.h"
#include "event/project/ProjectEvents.h"
#include "event/ui/menu/OpenProjectEvent.h"
#include "log/colorful-log.h"
#include "logic/EditorEngine.h"
#include "logic/ProjectStorage.h"
#include "mmm/project/PackageFileTypes.h"

#include <archive.h>
#include <archive_entry.h>
#include <fmt/format.h>
#include <miniz.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <memory>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace MMM::Logic
{

namespace
{
/// @brief 将新建项目初始设置写入项目实例。
/// @param project 要初始化的项目。
/// @param options 新项目初始设置。
/// @param fallbackTitle 标题为空时使用的回退名称。
/// @note 本次选项按值写入项目，不保留对创建对话框数据的引用。
/// @details 只用于没有既有配置的新项目；已有项目的恢复不经过此默认值入口。
/// 初始侧栏使用内部页签标识，不能用本地化后的显示名称代替。
/// @note 只设置创建选项涉及的字段，其他项目设置继续保留类型默认值。
void applyProjectCreationOptions(
    Project& project, const ProjectController::ProjectCreationOptions& options,
    const std::string& fallbackTitle)
{
    // 标题和曲师允许省略；创建时补齐展示值，避免后续界面各自选择默认文案。
    project.m_metadata.m_title =
        options.m_title.empty() ? fallbackTitle : options.m_title;
    project.m_metadata.m_artist =
        options.m_artist.empty() ? "Unknown" : options.m_artist;
    // 显式项目署名不受登录状态影响，也不经过本地默认身份的规范化。
    if ( !options.m_mapper.empty() ) {
        project.m_metadata.m_mapper = options.m_mapper;
    } else {
        // 此处来自低频创建入口。复制账号名，避免在写项目时借用会改变的身份。
        const auto& appConfig      = Config::AppConfig::instance();
        auto        defaultCreator = appConfig.getAccountCreator();
        if ( defaultCreator.empty() ) {
            // 未登录才回退到软件设置，保留既有的本地身份及占位规则。
            defaultCreator = Config::normalizeCreatorIdentity(
                appConfig.getEditorSettings().defaultCreator);
        }
        // 项目持有独立署名。此后切换账号或重置配置都不会改写现有项目。
        // 两层默认值均为空时，继续使用原有的新项目占位。
        project.m_metadata.m_mapper =
            defaultCreator.empty() ? "Unknown" : std::move(defaultCreator);
    }
    // 配色方案的空值保留给配置继承逻辑，不在创建阶段固定为某个全局方案。
    // 侧栏则需要可定位的页签标识，以便首次进入项目时恢复到文件浏览。
    project.m_settings.m_colorPaletteSchemeName =
        options.m_colorPaletteSchemeName;
    project.m_settings.m_workspace.m_sidebarActiveTab =
        options.m_sidebarActiveTab.empty() ? std::string{ "FileExplorer" }
                                           : options.m_sidebarActiveTab;
}

/// @brief 将 ASCII 扩展名转换为小写。
/// @param value 输入扩展名。
/// @return 小写后的扩展名。
/// @note 仅服务后缀匹配，不承担完整文件名的 Unicode 大小写折叠。
std::string toLowerAscii(std::string value)
{
    // cctype 接收 unsigned char 可表示的值，避免扩展名字节被解释为负数。
    std::transform(
        value.begin(), value.end(), value.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
    return value;
}

/// @brief 判断文件扩展名是否是可作为临时项目读取的归档。
/// @param path 待检查路径。
/// @return 扩展名受支持时返回 true。
/// @note 所有入口共用归档后缀表，内容和压缩算法由读取器验证。
bool isTemporaryPackagePath(const std::filesystem::path& path)
{
    // 这里只按后缀分派打开流程；是否确实可解码仍由后续归档读取判定。
    const auto extension = toLowerAscii(Config::pathToUtf8(path.extension()));
    return MMM::isProjectArchiveExtension(extension);
}

/// @brief 将文件名片段净化为临时目录名可用的 ASCII 字符串。
/// @param name 原始 UTF-8 名称。
/// @return 净化后的目录名片段。
/// @note 返回值不是唯一标识；调用方还需添加时间及重试后缀。
/// 名称净化也不进行文件系统保留名检查，不能单独当成任意文件的可写性验证。
/// 净化不保留 Unicode 原名，只服务内部目录选名，界面仍应显示源包路径。
std::string sanitizeTemporaryFolderName(std::string name)
{
    // 此名称只用于缓存目录，不用于还原原始包名；按字节替换也适用于 UTF-8 输入。
    // 保留的 ASCII 集合不含路径分隔符，因此不会由包名引入额外目录层级。
    for ( char& ch : name ) {
        const unsigned char byte = static_cast<unsigned char>(ch);
        const bool ok = (byte >= 'a' && byte <= 'z') ||
                        (byte >= 'A' && byte <= 'Z') ||
                        (byte >= '0' && byte <= '9') || ch == '-' || ch == '_';
        if ( !ok ) ch = '_';
    }
    // 剥掉替换形成的首尾占位符；全中文等名称可能因此变空，统一使用回退前缀。
    while ( !name.empty() && name.front() == '_' ) {
        name.erase(name.begin());
    }
    while ( !name.empty() && name.back() == '_' ) {
        name.pop_back();
    }
    if ( name.empty() ) return "package";
    // 不把净化结果用作资源 ID，它可能与另一个原始包名得到相同字符串。
    return name;
}

/// @brief 读取文件全部字节。
/// @param path 文件路径。
/// @param outBytes 成功时接收完整文件；任何失败均清空。
/// @return 读取成功返回 true。
/// @pre 文件长度可由 size_t 和 streamsize 表达，读取期间源文件应保持稳定。
/// @warning 低频文件操作，内存占用随整个输入文件大小增长，不用于流式预览。
bool readFileBytes(const std::filesystem::path& path,
                   std::vector<std::uint8_t>&   outBytes)
{
    // 调用方可能复用缓冲区；打开失败也不能留下上一份谱包的字节。
    outBytes.clear();

    // 先定位末尾取得大小，再一次性分配；归档解析需要完整且连续的输入缓冲。
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if ( !file ) return false;

    const std::ifstream::pos_type endPos = file.tellg();
    // 空文件不构成可打开的谱包，与获取长度失败一样交给上层报告读取失败。
    if ( endPos <= 0 ) return false;

    outBytes.resize(static_cast<std::size_t>(endPos));
    // 输出长度由文件长度决定，不在尾部附加零字节；ZIP 读取使用显式缓冲大小。
    file.seekg(0, std::ios::beg);
    // 读取起点必须回到文件头，ate 只用于取得长度而非从尾部读取归档。
    if ( !file.read(reinterpret_cast<char*>(outBytes.data()),
                    static_cast<std::streamsize>(outBytes.size())) ) {
        // 短读不交付部分数据，避免后续把不完整缓冲当成完整归档。
        outBytes.clear();
        return false;
    }
    return true;
}

/// @brief 写入文件字节并创建父目录。
/// @param path 输出文件路径。
/// @param data 文件字节指针。
/// @param size 文件字节数。
/// @return 写入成功返回 true。
/// @pre 路径已由调用方检查，data 在 size 非零时必须覆盖对应字节数。
/// @note 写入会截断已有文件，失败不回滚已写字节；临时目录清理由上层负责。
/// @warning 同步写入解压内容，不能用于渲染或逻辑每帧回调。
/// 返回前只检查流状态，析构关闭时的延迟错误不由这个返回值额外报告。
bool writeBytesToFile(const std::filesystem::path& path, const void* data,
                      std::size_t size)
{
    // 条目可以位于尚未创建的多层子目录中，写文件前先准备其父路径。
    std::error_code filesystemError;
    const auto      parentPath = path.parent_path();
    if ( !parentPath.empty() ) {
        std::filesystem::create_directories(parentPath, filesystemError);
        if ( filesystemError ) return false;
    }

    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    // 采用字节模式，不能让平台文本换行转换改变归档中的音频或图片内容。
    if ( !file ) return false;
    // 零字节条目也必须创建文件，但不要求 data 指向可读内存。
    if ( size > 0 ) {
        // 文件字节不是文本字符串，必须使用 size 而不是搜索零结尾决定写出长度。
        file.write(reinterpret_cast<const char*>(data),
                   static_cast<std::streamsize>(size));
    }
    return static_cast<bool>(file);
}

/// @brief 将 zip 包内路径归一化为通用分隔符。
/// @param archiveName 原始包内路径。
/// @return 归一化后的包内路径。
/// @note 不解析点路径或拒绝绝对路径，结果仍须经过名称范围检查。
/// 不按文件扩展名决定目录属性，去掉尾斜杠后仍需读取归档元数据。
std::string normalizeArchiveName(std::string archiveName)
{
    // 将 Windows 打包器的分隔符统一后再做相对路径检查。
    // 目录条目尾部的斜杠不属于名称；是否为目录由归档条目的元数据决定。
    std::replace(archiveName.begin(), archiveName.end(), '\\', '/');
    while ( !archiveName.empty() && archiveName.back() == '/' ) {
        archiveName.pop_back();
    }
    return archiveName;
}

/// @brief ZIP 中央目录固定头长度。
constexpr std::size_t ZIP_CENTRAL_DIRECTORY_HEADER_SIZE = 46U;

/// @brief ZIP 中央目录文件名长度字段偏移。
constexpr std::size_t ZIP_FILENAME_LENGTH_OFFSET = 28U;

/// @brief ZIP 中央目录扩展字段长度字段偏移。
constexpr std::size_t ZIP_EXTRA_FIELD_LENGTH_OFFSET = 30U;

/// @brief ZIP 中央目录头签名。
constexpr std::uint32_t ZIP_CENTRAL_DIRECTORY_SIGNATURE = 0x02014B50U;

/// @brief Info-ZIP Unicode Path 扩展字段标识。
constexpr std::uint16_t ZIP_UNICODE_PATH_EXTRA_FIELD_ID = 0x7075U;

/// @brief 从 ZIP 小端字节中读取 16 位无符号整数。
/// @param data 至少包含两个字节的输入位置。
/// @return 读取出的整数。
/// @pre 调用方先验证字段边界，本助手本身没有长度参数可检查越界。
std::uint16_t readZipLittleEndian16(const std::uint8_t* data)
{
    // 逐字节组装，不要求 ZIP 字段地址按整数对齐，也不依赖主机字节序。
    return static_cast<std::uint16_t>(data[0]) |
           (static_cast<std::uint16_t>(data[1]) << 8U);
}

/// @brief 从 ZIP 小端字节中读取 32 位无符号整数。
/// @param data 至少包含四个字节的输入位置。
/// @return 读取出的整数。
/// @note 仅解码整数，不验证中央目录签名或字段含义。
std::uint32_t readZipLittleEndian32(const std::uint8_t* data)
{
    // 移位前扩大到无符号 32 位，最高字节不经有符号整数左移。
    return static_cast<std::uint32_t>(data[0]) |
           (static_cast<std::uint32_t>(data[1]) << 8U) |
           (static_cast<std::uint32_t>(data[2]) << 16U) |
           (static_cast<std::uint32_t>(data[3]) << 24U);
}

/// @brief 检查字符串是否是结构合法且不含 NUL 的 UTF-8。
/// @param value 待检查字节串。
/// @return 编码合法且不含 NUL 时返回 true；路径范围另行检查。
/// @note 只验证字节结构，不做 Unicode 规范化，也不限制系统保留文件名。
/// 空字符串通过编码检查，是否允许空路径由后续名称检查决定。
/// @note 检查不分配码点数组，单次遍历只移动字节偏移。
bool isValidArchiveUtf8(std::string_view value)
{
    std::size_t index = 0U;
    while ( index < value.size() ) {
        const auto first = static_cast<std::uint8_t>(value[index]);
        // 拒绝内嵌 NUL，避免按长度保存的名字和底层零结尾路径出现不同解释。
        if ( first == 0U ) return false;
        if ( first <= 0x7FU ) {
            // 非零 ASCII 不需要续字节，路径控制字符的限制留给名称规则处理。
            ++index;
            continue;
        }

        // 首字节决定序列长度；第二字节的特殊边界进一步排除过长编码、
        // UTF-16 代理区以及超出 U+10FFFF 的码点，其余续字节使用统一范围。
        std::size_t  continuationCount = 0U;
        std::uint8_t secondMinimum     = 0x80U;
        std::uint8_t secondMaximum     = 0xBFU;
        if ( first >= 0xC2U && first <= 0xDFU ) {
            continuationCount = 1U;
        } else if ( first >= 0xE0U && first <= 0xEFU ) {
            continuationCount = 2U;
            if ( first == 0xE0U ) secondMinimum = 0xA0U;
            // E0 的较小第二字节会把可用更短序列表示的码点编码为三字节。
            if ( first == 0xEDU ) secondMaximum = 0x9FU;
        } else if ( first >= 0xF0U && first <= 0xF4U ) {
            continuationCount = 3U;
            if ( first == 0xF0U ) secondMinimum = 0x90U;
            if ( first == 0xF4U ) secondMaximum = 0x8FU;
            // F4 后超过该上界就不再是 Unicode 标量值，不能作为路径编码接收。
        } else {
            // 独立续字节、过长编码首字节及超出四字节编码范围的首字节均拒绝。
            return false;
        }

        // 在访问第二字节前验证完整序列仍在输入内，末尾截断不能作为有效名称。
        if ( continuationCount > value.size() - index - 1U ) return false;
        const auto second = static_cast<std::uint8_t>(value[index + 1U]);
        if ( second < secondMinimum || second > secondMaximum ) return false;
        for ( std::size_t continuationIndex = 2U;
              continuationIndex <= continuationCount;
              ++continuationIndex ) {
            const auto continuation =
                static_cast<std::uint8_t>(value[index + continuationIndex]);
            if ( continuation < 0x80U || continuation > 0xBFU ) return false;
        }
        index += continuationCount + 1U;
        // 完整码点通过后一次跨过全部字节，不把续字节再次当成首字节解析。
    }
    return true;
}

/// @brief 按 ZIP 中央目录和 Info-ZIP Unicode Path 扩展解析条目路径。
/// @param packageBytes 完整谱面包字节。
/// @param zipArchive 已由 miniz 初始化的 ZIP 读取器。
/// @param fileStat 当前中央目录条目信息。
/// @param archiveName 接收 UTF-8 条目路径。
/// @param errorMessage 接收解析失败原因。
/// @note 成功不清空旧错误文本，调用方应以返回值而非错误字符串判断本次结果。
/// @return 得到编码合法的 UTF-8 名称时返回 true；调用方仍需检查路径范围。
/// @pre fileStat 与 zipArchive 来自同一份 packageBytes，读取器仍然有效。
/// @details 匹配的 Unicode Path 优先于原始名字；不匹配的扩展被跳过。
/// 对匹配但编码损坏的扩展报告失败，不静默改用可能指向另一文件的原始名称。
/// @note 读取中央目录原字节，避免固定长度展示字段截断文件名后产生错误路径。
bool resolveZipArchiveName(const std::vector<std::uint8_t>& packageBytes,
                           const mz_zip_archive&            zipArchive,
                           const mz_zip_archive_file_stat&  fileStat,
                           std::string& archiveName, std::string& errorMessage)
{
    // 只有完成解析才发布名称；失败时不让调用方沿用上一条目的路径。
    archiveName.clear();
    // 输入缓冲只读，得到的名称独立持有字节，不把指向归档内部的视图交给调用方。

    // 条目偏移相对中央目录起点。先验证各自剩余长度，再求绝对位置，
    // 避免先相加后才发现位置已越过整个谱包缓冲。
    const auto centralDirectoryOffset = zipArchive.m_central_directory_file_ofs;
    if ( centralDirectoryOffset > packageBytes.size() ||
         fileStat.m_central_dir_ofs >
             packageBytes.size() - centralDirectoryOffset ) {
        errorMessage = "谱面包中央目录偏移无效";
        return false;
    }

    const auto headerOffset = static_cast<std::size_t>(
        centralDirectoryOffset + fileStat.m_central_dir_ofs);
    if ( headerOffset > packageBytes.size() ||
         ZIP_CENTRAL_DIRECTORY_HEADER_SIZE >
             packageBytes.size() - headerOffset ) {
        errorMessage = "谱面包中央目录条目不完整";
        return false;
    }

    // 固定头完整不代表它就是目录条目，还需用签名确认字段解释的起点。
    const auto* header = packageBytes.data() + headerOffset;
    // 指针只在完整固定头已验证后形成，后续字段读取仍受各自长度检查约束。
    if ( readZipLittleEndian32(header) != ZIP_CENTRAL_DIRECTORY_SIGNATURE ) {
        errorMessage = "谱面包中央目录条目签名无效";
        return false;
    }

    // 文件名和扩展字段是固定头后连续的变长区域，逐段扣除长度后才允许读取。
    const auto filenameLength = static_cast<std::size_t>(
        readZipLittleEndian16(header + ZIP_FILENAME_LENGTH_OFFSET));
    const auto extraFieldLength = static_cast<std::size_t>(
        readZipLittleEndian16(header + ZIP_EXTRA_FIELD_LENGTH_OFFSET));
    const auto payloadOffset = headerOffset + ZIP_CENTRAL_DIRECTORY_HEADER_SIZE;
    // 使用剩余长度检查变长字段，不能先计算所有长度之和再判断整数是否越界。
    if ( filenameLength > packageBytes.size() - payloadOffset ||
         extraFieldLength >
             packageBytes.size() - payloadOffset - filenameLength ) {
        errorMessage = "谱面包中央目录文件名或扩展字段不完整";
        return false;
    }

    const auto*       rawFilenameBytes = packageBytes.data() + payloadOffset;
    const std::string rawFilename(
        reinterpret_cast<const char*>(rawFilenameBytes), filenameLength);
    // 名称长度来自中央目录字段，不使用 strlen，内嵌 NUL 会在编码检查中被拒绝。
    // Unicode 扩展绑定的是原始名字字节；CRC 不能对归一化后的名字计算。
    const auto rawFilenameCrc = static_cast<std::uint32_t>(
        mz_crc32(0U, rawFilenameBytes, filenameLength));

    const auto* extraField                = rawFilenameBytes + filenameLength;
    std::size_t remainingExtraFieldLength = extraFieldLength;
    // 遍历只限本条目声明的扩展区，不能把下一条目录记录当成附加字段。
    // 扩展区由多个带长度的字段组成；不认识的字段只跳过其负载，不按内容猜测。
    while ( remainingExtraFieldLength > 0U ) {
        if ( remainingExtraFieldLength < 4U ) {
            errorMessage = "谱面包中央目录扩展字段不完整";
            return false;
        }

        const auto fieldId = readZipLittleEndian16(extraField);
        // 小端读取助手不做边界检查，此时扩展区已确认至少剩余四字节字段头。
        const auto fieldSize =
            static_cast<std::size_t>(readZipLittleEndian16(extraField + 2U));
        extraField += 4U;
        remainingExtraFieldLength -= 4U;
        // 字段头与负载分别消耗，未知字段也必须有完整声明长度才能安全跳过。
        if ( fieldSize > remainingExtraFieldLength ) {
            errorMessage = "谱面包中央目录扩展字段长度无效";
            return false;
        }

        // 只接受版本 1 且 CRC 匹配的 Unicode
        // Path，避免使用不属于当前名称的扩展。 五字节前缀由版本和 CRC
        // 构成，其后的全部字节才是 UTF-8 文件名。
        if ( fieldId == ZIP_UNICODE_PATH_EXTRA_FIELD_ID && fieldSize >= 5U &&
             extraField[0] == 1U &&
             readZipLittleEndian32(extraField + 1U) == rawFilenameCrc ) {
            const std::string unicodeFilename(
                reinterpret_cast<const char*>(extraField + 5U), fieldSize - 5U);
            // CRC 校验绑定原始名字，不是对 Unicode 名称内容做完整性校验的替代。
            if ( !isValidArchiveUtf8(unicodeFilename) ) {
                errorMessage = "谱面包 Unicode 路径不是合法 UTF-8";
                return false;
            }
            archiveName = normalizeArchiveName(unicodeFilename);
            // 首个版本和 CRC 均匹配的扩展即决定名称，不继续拼接其他扩展内容。
            return true;
        }

        extraField += fieldSize;
        // 不适用的 Unicode 字段也按声明长度跳过，再尝试后续字段或原始名称。
        remainingExtraFieldLength -= fieldSize;
    }

    // 没有可用扩展时只接受原始
    // UTF-8，不猜测本机代码页，以免解包后资源引用失配。
    if ( !isValidArchiveUtf8(rawFilename) ) {
        // 原始名称解析失败则停止解包，不按替换字符生成无法匹配谱面引用的文件。
        errorMessage = "谱面包条目文件名不是 UTF-8，且缺少有效的 Unicode 路径";
        return false;
    }
    archiveName = normalizeArchiveName(rawFilename);
    // 编码成功只交付文本，绝对路径、上级目录和设备名仍需另行拒绝。
    return true;
}

/// @brief 判断 Windows 文件名片段是否包含不兼容字符或形式。
/// @param name 单个文件名片段，不包含路径分隔符。
/// @return 不兼容时返回原因，否则返回空。
/// @note 此函数检查单个片段，不负责分隔符、根路径或父目录跳转。
/// @note 返回首个发现的问题，不对名称进行替换修复，以免解压后谱面引用失配。
std::optional<std::string> describeWindowsIncompatibleFileName(
    const std::string& name)
{
    if ( name.empty() ) return "空文件名片段";
    // 控制字节逐个检查，非 ASCII 字节的编码合法性已由上一阶段统一验证。

    for ( const unsigned char ch : name ) {
        if ( ch < 32 ) return "控制字符";
        switch ( ch ) {
        case '<':
        case '>':
        case ':':
        case '"':
        case '|':
        case '?':
        case '*':
            return std::string("Windows 不支持的字符 '") +
                   static_cast<char>(ch) + "'";
        default: break;
        }
    }

    if ( name.back() == ' ' || name.back() == '.' ) {
        // 不自动裁掉末尾字符，避免两个不同归档名称在落盘时合并成同一文件。
        return "文件名不能以空格或点结尾";
    }

    // 设备名即使带扩展名仍受限制，因此先取首个点之前的部分，再忽略大小写比较。
    std::string baseName = name;
    // 原名称用于落盘和错误展示，设备名比较副本的大小写折叠不修改它。
    if ( const auto dotPos = baseName.find('.'); dotPos != std::string::npos ) {
        baseName.resize(dotPos);
    }
    std::transform(
        baseName.begin(),
        baseName.end(),
        baseName.begin(),
        [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });

    if ( baseName == "CON" || baseName == "PRN" || baseName == "AUX" ||
         baseName == "NUL" ) {
        return "Windows 保留设备名";
    }
    // 这里只匹配单个设备序号，不把普通的较长前缀名称一并拒绝。
    if ( baseName.size() == 4 &&
         (baseName.starts_with("COM") || baseName.starts_with("LPT")) &&
         baseName[3] >= '1' && baseName[3] <= '9' ) {
        return "Windows 保留设备名";
    }

    return std::nullopt;
}

/// @brief 检查 zip 包内路径是否安全且可在 Windows 上落盘。
/// @param archiveName 归一化后的包内路径。
/// @return 不安全或不兼容时返回原因，否则返回空。
/// @pre archiveName 已统一使用正斜杠，且已通过 UTF-8 字节校验。
/// @note 这是词法名称检查，不查询目标目录中的符号链接或文件权限。
/// 检查采用 Windows 命名约束，即使当前运行在其他平台也不放宽谱包名称。
std::optional<std::string> describeUnsafeArchiveName(
    const std::string& archiveName)
{
    if ( archiveName.empty() ) {
        return "谱面包包含空路径";
    }
    if ( archiveName.front() == '/' ) {
        // 显式排除通用绝对路径，不能仅依赖宿主平台对另一平台路径格式的解释。
        return "谱面包包含绝对路径";
    }

    const auto path = Config::utf8ToPath(archiveName);
    // 名称校验使用归一化后的所有片段，不以目标目录是否已经创建为前提。
    if ( path.empty() || path.is_absolute() ) {
        return "谱面包包含绝对路径";
    }
    // 检查词法归一化后仍残留的上级目录，不以目标文件是否已经存在为前提。
    // 每个实际名称片段还要遵循 Windows 限制，保持谱包跨平台落盘的一致性。
    for ( const auto& part : path.lexically_normal() ) {
        if ( part == ".." ) {
            return "谱面包路径越出目标目录";
        }
        if ( part == "." ) {
            // 点片段不代表实际文件名，但不能因此跳过其他仍存在的目录片段检查。
            continue;
        }
        const auto partText = Config::pathToUtf8(part);
        if ( auto reason = describeWindowsIncompatibleFileName(partText) ) {
            return *reason;
        }
    }

    return std::nullopt;
}

/// @brief 发布项目或谱面包打开失败事件。
/// @param path 尝试打开的路径。
/// @param message 失败原因。
/// @param isPackage 是否为谱面包打开失败。
/// @note 此事件只承载失败展示信息，不改变当前项目或待处理请求。
/// @note 发布失败不负责删除临时目录，缓存拥有者仍需执行对应清理。
void publishProjectOpenFailed(const std::filesystem::path& path,
                              const std::string& message, bool isPackage)
{
    Event::ProjectOpenFailedEvent event;
    event.m_projectPath  = Config::pathToUtf8(path);
    event.m_errorMessage = message;
    event.m_isPackage    = isPackage;
    // 保留来源类型，使界面能区分普通项目和临时谱包失败，不从扩展名再次猜测。
    Event::EventBus::instance().publish(event);
}

/// @brief 发布协作访客在线期间的本机项目打开拦截事件。
void publishCollaborationProjectOpenBlocked()
{
    // 只通知界面显示拦截原因，不在事件发布器里断开协作或自动切换项目。
    Event::EventBus::instance().publish(
        Event::CollaborationProjectOpenBlockedEvent{});
}

/// @brief 取得适合状态栏展示的项目加载路径名称。
/// @param path 项目、谱面包或资源路径。
/// @return 优先返回文件名，无法取得时返回完整路径。
/// @note 仅缩短展示文字，不改变实际项目定位路径，也不访问磁盘。
std::string projectOpenProgressPathDetail(const std::filesystem::path& path)
{
    const auto fileName = path.filename();
    // 根目录或尾部无文件名的路径仍返回完整表示，避免进度详情变成空文字。
    return Config::pathToUtf8(fileName.empty() ? path : fileName);
}

/// @brief 发布项目打开流程的分阶段进度。
/// @param stage 当前加载阶段。
/// @param fraction 当前总进度，范围为 0 到 1。
/// @param detail 当前处理对象名称。
/// @note 进度值由各阶段调用方给出，不在此根据文件数量重新推算。
/// 不在此钳制进度或保证单调性；阶段调用方负责提供与流程一致的数值。
void publishProjectOpenProgress(Event::ProjectOpenProgressStage stage,
                                float fraction, std::string detail)
{
    Event::ProjectOpenProgressEvent event;
    event.m_stage = stage;
    // 阶段与进度一起发布，接收方无需根据数值区间反推当前工作类型。
    event.m_fraction = fraction;
    event.m_detail   = std::move(detail);
    // 事件拥有详情文本，调用方的局部字符串结束后仍不依赖其内存。
    Event::EventBus::instance().publish(event);
}

/// @brief 尽量取得路径的绝对规范形式。
/// @param path 待规范化路径。
/// @return 成功时返回 weakly_canonical/absolute
/// 路径，失败时退回词法规范化路径。
/// @note 非空结果不保证目录存在、权限可用或全部符号链接已解析。
std::filesystem::path makeAbsoluteNormalizedPath(
    const std::filesystem::path& path)
{
    if ( path.empty() ) return {};

    // 优先消除已存在路径中的符号链接；目标尚未建立时也保留可规范化的前缀。
    std::error_code filesystemError;
    auto normalized = std::filesystem::weakly_canonical(path, filesystemError);
    if ( !filesystemError ) return normalized.lexically_normal();

    // 文件系统规范化失败不直接丢弃用户输入，仍尝试消除相对工作目录的歧义。
    filesystemError.clear();
    normalized = std::filesystem::absolute(path, filesystemError);
    if ( !filesystemError ) return normalized.lexically_normal();

    // 最后只折叠词法片段，是否存在及能否访问仍由打开流程判定。
    return path.lexically_normal();
}

/// @brief 将 受支持的归档谱面包安全解压到目标目录。
/// @param packagePath 谱面包路径。
/// @param destinationRoot 解压目标目录。
/// @note 目标根由准备阶段创建；此函数不能用于向已有正式项目合并任意谱包。
/// @param errorMessage 失败时写入错误信息。
/// @return 解压成功返回 true。
/// @pre destinationRoot 是本次准备流程专用的目标根，不与正式项目混用。
/// @details 按归档顺序解压并在首个失败处停止；此前写入的条目可能仍存在。
/// 调用方必须依据返回值决定保留或清理整个目标目录，不能只清理最后一个条目。
/// @warning 内存同时持有压缩包和当前条目的完整解压结果，仅用于低频打开流程。
bool extractZipPackageToDirectory(const std::filesystem::path& packagePath,
                                  const std::filesystem::path& destinationRoot,
                                  std::string&                 errorMessage)
{
    errorMessage.clear();

    std::vector<std::uint8_t> packageBytes;
    // 错误由当前准备尝试重新生成，不让复用的错误字符串残留上次失败信息。
    if ( !readFileBytes(packagePath, packageBytes) ) {
        // 尚未初始化归档读取器，此分支无库内状态需要 reader_end 清理。
        errorMessage = "无法读取谱面包文件";
        return false;
    }

    // 读取器引用 packageBytes 的内存；该缓冲必须存活到 reader_end 之后。
    mz_zip_archive zipArchive{};
    if ( !mz_zip_reader_init_mem(
             &zipArchive, packageBytes.data(), packageBytes.size(), 0) ) {
        errorMessage = "谱面包不是可读取的 zip 兼容格式";
        return false;
    }

    // 初始化成功后的所有条目失败都汇合到循环后释放读取器，不在循环中提前返回。
    bool success = true;
    // 条目失败通过 success 汇合到统一释放点，不能在库状态有效时直接 return。
    const mz_uint fileCount = mz_zip_reader_get_num_files(&zipArchive);
    // 空归档可成功解压，是否含可阅览谱面由项目打开阶段继续判断。
    for ( mz_uint index = 0; index < fileCount; ++index ) {
        mz_zip_archive_file_stat fileStat{};
        if ( !mz_zip_reader_file_stat(&zipArchive, index, &fileStat) ) {
            errorMessage = "读取谱面包条目失败";
            success      = false;
            break;
        }

        std::string archiveName;
        if ( !resolveZipArchiveName(packageBytes,
                                    zipArchive,
                                    fileStat,
                                    archiveName,
                                    errorMessage) ) {
            success = false;
            break;
        }
        // 归一化后的空名称没有落盘对象；其余名称必须先通过路径检查再拼接目标。
        if ( archiveName.empty() ) continue;
        // 名称检查在创建文件和目录之前进行，不能写出后才拒绝越界名称。
        if ( auto unsafeReason = describeUnsafeArchiveName(archiveName) ) {
            errorMessage = fmt::format("{}：{}", *unsafeReason, archiveName);
            success      = false;
            break;
        }

        const auto destinationPath =
            (destinationRoot / Config::utf8ToPath(archiveName))
                .lexically_normal();

        // 目录条目只创建结构，不送入文件解压；这样空目录也能保留下来。
        if ( mz_zip_reader_is_file_a_directory(&zipArchive, index) ) {
            // 目录条目不能进入堆解压路径，否则会混淆空目录与空文件的落盘语义。
            std::error_code filesystemError;
            std::filesystem::create_directories(destinationPath,
                                                filesystemError);
            if ( filesystemError ) {
                errorMessage = filesystemError.message();
                success      = false;
                break;
            }
            continue;
        }

        std::size_t extractedSize = 0;
        // 按条目释放解压缓冲，不累计所有已解压文件的内存副本。
        void* extractedData = mz_zip_reader_extract_to_heap(
            &zipArchive, index, &extractedSize, 0);
        if ( !extractedData ) {
            // 此分支没有可写入缓冲，不将解压失败替换成一个空文件继续打开。
            errorMessage = "解压谱面包条目失败：" + archiveName;
            success      = false;
            break;
        }

        // 解压内存由 miniz 分配，写入是否成功都需配对释放。
        // 此处只返回失败原因，部分落盘内容由拥有临时根目录的上层清理。
        success =
            writeBytesToFile(destinationPath, extractedData, extractedSize);
        // 单个文件写出失败即停止整包，不把部分可读谱面当成完整解包成功。
        mz_free(extractedData);
        // 释放完成后才处理写入错误分支，避免失败路径漏掉本条目的归档分配。
        if ( !success ) {
            errorMessage = "写入临时项目文件失败：" + archiveName;
            break;
        }
    }

    mz_zip_reader_end(&zipArchive);
    // 读取器结束后 packageBytes 才可随函数退出释放，库不能继续借用输入缓冲。
    return success;
}

/// @brief 流式解压通用归档，只接受普通文件和目录。
/// @param packagePath 源归档；不会修改原文件。
/// @param destinationRoot 本次专用的空临时目录。
/// @param errorMessage 失败原因；上层负责清理部分写入。
/// @return 所有条目及归档尾部检查均成功时返回 true。
/// @warning 仅用于低频项目打开，文件 IO 不得进入逐帧路径。
bool extractArchivePackageToDirectory(
    const std::filesystem::path& packagePath,
    const std::filesystem::path& destinationRoot, std::string& errorMessage)
{
    // ZIP 家族保留 Unicode Path extra field 与旧谱包的既有处理规则。
    // 容器后缀只选择兼容读取路径，不作为文件内容可信的证据。
    // ZIP 导出、旧 MCZ 路径额外字段和 Unicode 回归均不受新解码器影响。
    const auto extension =
        toLowerAscii(Config::pathToUtf8(packagePath.extension()));
    if ( extension == ".zip" || extension == ".mcz" || extension == ".osz" ||
         extension == ".mpk" ) {
        return extractZipPackageToDirectory(
            packagePath, destinationRoot, errorMessage);
    }
    // 转换表作用域必须覆盖整个读取器生命周期，且不能改动其他线程的 locale。
    // locale 对象先于读取器创建，逆序析构确保转换上下文最后释放。
    // 路径解码需要的线程状态不进入 ProjectController 的持久化配置。
    MMM::Logic::ArchiveReadLocale locale;
    // 环境失败时不创建任何文件，避免保存无法重新引用的乱码名称。
    if ( !locale.ready() ) {
        errorMessage = "无法为归档文件名建立 UTF-8 字符环境";
        return false;
    }
    // deleter 管理库句柄，任何失败分支都无需手工释放或异常处理。
    // 采用库专属释放函数，不能用普通智能指针默认删除器。
    // archive_read_free 同时结束尚未显式关闭的读取过程。
    std::unique_ptr<archive, decltype(&archive_read_free)> reader(
        archive_read_new(), archive_read_free);
    if ( !reader ) {
        errorMessage = "无法创建归档读取器";
        return false;
    }
    /// @brief 把库错误保留在用户可见的失败消息中。
    // 库错误字符串的生命周期属于句柄，这里复制后再交给上层。
    // 不得把返回的原始指针保存到异步 UI 事件。
    const auto fail = [&]() {
        const char* detail = archive_error_string(reader.get());
        errorMessage =
            std::string("无法解压谱面包（文件损坏、加密或缺少分卷）：") +
            (detail ? detail : "归档读取失败");
        return false;
    };
    // 仅注册内置过滤器，不能使用 filter_all 的外部命令回退。
    // 缺少编译期解码能力时直接失败，避免不同机器静默获得不同能力。
    // 过滤器集合与源码构建启用项一致；可选外部程序不参与格式探测。
    for ( const auto setup : { archive_read_support_filter_none,
                               archive_read_support_filter_gzip,
                               archive_read_support_filter_bzip2,
                               archive_read_support_filter_xz,
                               archive_read_support_filter_lzma,
                               archive_read_support_filter_lzip,
                               archive_read_support_filter_zstd,
                               archive_read_support_filter_compress } ) {
        if ( setup(reader.get()) != ARCHIVE_OK ) return fail();
    }
    // 同时避免读取器根据文本指令引用源归档之外的宿主文件。
    // 不注册 mtree/raw：前者可能读取外部文件，后者会把任意数据当作单文件归档。
    for ( const auto setup : { archive_read_support_format_7zip,
                               archive_read_support_format_rar,
                               archive_read_support_format_rar5,
                               archive_read_support_format_tar,
                               archive_read_support_format_zip,
                               archive_read_support_format_cab,
                               archive_read_support_format_iso9660,
                               archive_read_support_format_cpio,
                               archive_read_support_format_lha } ) {
        if ( setup(reader.get()) != ARCHIVE_OK ) return fail();
    }
    // Windows 使用原生宽字符路径，避免系统代码页破坏中文包名。
#ifdef _WIN32
    const int openResult =
        archive_read_open_filename_w(reader.get(), packagePath.c_str(), 65536);
#else
    const int openResult =
        archive_read_open_filename(reader.get(), packagePath.c_str(), 65536);
#endif
    // 打开失败尚未产生输出，上层仍会回收刚分配的空缓存目录。
    // 只读取一个指定文件；缺少分卷时不会自动搜索用户其他目录。
    if ( openResult != ARCHIVE_OK ) return fail();

    // 限制总输出和条目数；流式读取本身不能防止压缩炸弹耗尽磁盘。
    // 总量使用无符号 64 位计数，后续以剩余容量比较以避免加法溢出。
    // 上限统计实际解压字节，不能使用压缩文件大小代替。
    constexpr std::uint64_t MAX_BYTES   = 32ULL * 1024 * 1024 * 1024;
    constexpr std::size_t   MAX_ENTRIES = 100000;
    std::uint64_t           written     = 0;
    std::size_t             count       = 0;
    // 固定缓冲使峰值工作内存不随单个音频文件大小增长。
    // 读取器内部仍可能为 solid 归档分配算法需要的缓冲。
    std::array<char, 65536> buffer{};
    // entry 由 reader 持有，每次读取下一个头都会使旧观察指针失效。
    archive_entry* entry = nullptr;
    for ( ;; ) {
        const int status = archive_read_next_header(reader.get(), &entry);
        // 只有容器声明的正常结尾才结束，截断与算法错误必须进入失败路径。
        if ( status == ARCHIVE_EOF ) break;
        // WARN 也可能表示校验失败，不能笼统当作成功跳过。
        if ( status != ARCHIVE_OK ) return fail();
        // 大量空文件同样会耗尽文件系统资源，因此计数不依赖条目大小。
        if ( ++count > MAX_ENTRIES ) {
            errorMessage = "谱面包条目数量超过限制（100000）";
            return false;
        }
        // 链接与特殊设备不属于谱面资源；禁止借助链接逃出新建的临时根目录。
        // 普通目录和文件的允许列表不包含 FIFO、socket 或设备节点。
        const auto type = archive_entry_filetype(entry);
        // 即使链接目标看似留在根内，也不接受依赖后续条目顺序的链接。
        if ( archive_entry_symlink(entry) || archive_entry_hardlink(entry) ||
             (type != AE_IFREG && type != AE_IFDIR) ) {
            errorMessage = "谱面包包含不支持的链接或特殊文件";
            return false;
        }
        // 不弹出密码输入循环，也不把密文读取失败写成零字节资源。
        if ( archive_entry_is_encrypted(entry) ) {
            errorMessage = "暂不支持加密谱面包，请先解密后打开";
            return false;
        }
        // UTF-8 访问器按容器编码解码；无法转换时不猜测乱码路径。
        // 归档编码由库按格式处理，后续路径检查只接收统一的 UTF-8。
        const char* name = archive_entry_pathname_utf8(entry);
        if ( !name || !isValidArchiveUtf8(name) ) {
            errorMessage = "谱面包路径无法转换为有效 UTF-8";
            return false;
        }
        // Windows 打包器的反斜杠在 POSIX 也应作为路径分隔符处理。
        // 先统一分隔符再校验，避免反斜杠绕过父路径判断。
        const auto normalized = normalizeArchiveName(name);
        // 所有路径检查均发生在 create_directories 和文件打开之前。
        // 保留 Windows 设备名限制，让不同平台对同一包给出一致结果。
        if ( auto reason = describeUnsafeArchiveName(normalized) ) {
            errorMessage = *reason + "：" + normalized;
            return false;
        }
        // 已拒绝绝对路径和父路径，此处规范化只消除普通路径中的冗余分隔。
        const auto destination =
            (destinationRoot / Config::utf8ToPath(normalized))
                .lexically_normal();
        // 新缓存目录由本次准备过程独占；不在已有用户项目中覆盖解包。
        std::error_code ec;
        std::filesystem::create_directories(
            type == AE_IFDIR ? destination : destination.parent_path(), ec);
        if ( ec ) {
            errorMessage = "创建临时项目目录失败：" + ec.message();
            return false;
        }
        // 目录条目不创建普通文件，空目录仍能被保留。
        // 不恢复目录时间戳和权限，临时项目采用应用默认权限。
        if ( type == AE_IFDIR ) continue;
        // 检查声明大小，也在实际读取中再次累计，防止伪造头部绕过上限。
        // 头部可能未知或恶意伪造，实际读取累计是第二道独立检查。
        // 本入口不提供稀疏文件恢复；读取的数据按连续资源字节保存。
        const auto size = archive_entry_size(entry);
        if ( size < 0 ||
             static_cast<std::uint64_t>(size) > MAX_BYTES - written ) {
            errorMessage = "谱面包解压大小超过限制（32 GiB）";
            return false;
        }
        // 普通资源按二进制写出，不进行换行、字符集或权限转换。
        std::ofstream output(destination, std::ios::binary | std::ios::trunc);
        if ( !output ) {
            errorMessage = "无法写入临时项目文件：" + normalized;
            return false;
        }
        // 条目数据必须消费到结束，才能触发读取器的完整性校验。
        for ( ;; ) {
            const auto bytes =
                archive_read_data(reader.get(), buffer.data(), buffer.size());
            // 负数携带解码或校验错误，不可转换为无符号字节数。
            if ( bytes < 0 ) return fail();
            // 零表示当前条目结束，不代表整个归档结束。
            if ( bytes == 0 ) break;
            if ( static_cast<std::uint64_t>(bytes) > MAX_BYTES - written ) {
                errorMessage = "谱面包解压大小超过限制（32 GiB）";
                return false;
            }
            // 计数先通过容量比较再增加，始终维持 written 不超过上限。
            written += static_cast<std::uint64_t>(bytes);
            // 输出失败立即停止，后续条目不能掩盖前一文件的不完整状态。
            output.write(buffer.data(), static_cast<std::streamsize>(bytes));
            if ( !output ) {
                errorMessage = "写入临时项目失败：" + normalized;
                return false;
            }
        }
        // 显式检查 close 才能发现延迟写入错误，不能把磁盘满误报为成功。
        output.close();
        if ( !output ) {
            errorMessage = "保存临时项目失败：" + normalized;
            return false;
        }
    }
    // 显式关闭结果也属于成功条件，不能只因为读到了 EOF 就交付项目。
    if ( archive_read_close(reader.get()) != ARCHIVE_OK ) return fail();
    return true;
}

/// @brief 创建唯一的临时项目目录。
/// @note 通过时间和重试后缀避让已存在缓存，不提供跨进程排他占用保证。
/// @param packagePath 原始谱面包路径。
/// @param errorMessage 失败时写入错误信息。
/// @return 成功时返回临时项目目录。
/// @note 目录创建成功即交付给调用方，后续准备失败的清理由调用方执行。
/// 不回收旧批次目录；清理范围只能是本次返回的具体缓存路径。
std::optional<std::filesystem::path> createTemporaryProjectRoot(
    const std::filesystem::path& packagePath, std::string& errorMessage)
{
    std::error_code filesystemError;
    const auto      tempRoot =
        std::filesystem::temp_directory_path(filesystemError) /
        "MusicMapMaker-Next" / "temporary_projects";
    if ( filesystemError ) {
        errorMessage = filesystemError.message();
        return std::nullopt;
    }

    std::filesystem::create_directories(tempRoot, filesystemError);
    // 共享缓存父目录可已存在；失败只返回原因，不清理其他项目的临时数据。
    if ( filesystemError ) {
        errorMessage = filesystemError.message();
        return std::nullopt;
    }

    // 时间戳区分不同批次，重试后缀处理同一批次或已有缓存的名称冲突。
    // 原始包名只参与可读前缀，不直接用作整个临时路径。
    const auto tick = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
    const std::string baseName =
        sanitizeTemporaryFolderName(Config::pathToUtf8(packagePath.stem()));
    // 时间戳只用于区分名称，不记录项目的逻辑创建时间，也不影响谱面时间轴。

    for ( int attempt = 0; attempt < 64; ++attempt ) {
        // 重试只是尝试其他目录名，不 sleep 等待时钟变化或阻塞等待旧缓存消失。
        const auto candidate =
            tempRoot / fmt::format("{}_{}_{}", baseName, tick, attempt);
        if ( std::filesystem::exists(candidate, filesystemError) &&
             !filesystemError ) {
            continue;
        }
        filesystemError.clear();
        std::filesystem::create_directories(candidate, filesystemError);
        if ( !filesystemError ) return candidate;
    }

    errorMessage = "无法创建唯一的临时项目目录";
    // 达到重试上限后交还失败，不无限阻塞等待某个候选目录变得可用。
    return std::nullopt;
}

/// @brief 判断目录是否为空。
/// @param path 待检查目录。
/// @return 空目录返回 true。
/// @note 此处不判断目录是否属于本程序，空目录不是删除或覆盖授权。
/// @note 只判断是否有首个条目，隐藏文件同样使目录非空；不递归统计文件数量。
bool isDirectoryEmpty(const std::filesystem::path& path)
{
    // 无法枚举不能视为空目录，避免另存为把权限错误误判为可直接写入。
    std::error_code                     filesystemError;
    std::filesystem::directory_iterator iterator(path, filesystemError);
    if ( filesystemError ) return false;
    const std::filesystem::directory_iterator endIterator;
    return iterator == endIterator;
}

/// @brief 为保存临时项目选择不会覆盖用户文件的最终目录。
/// @param selectedPath 用户选择的路径。
/// @param project 当前临时项目。
/// @return 实际用于保存的项目目录。
/// @note 空返回值表示无法选择目标；非空返回值仍需由复制操作验证可写性。
/// 名称选择不是目录占用锁，选择与复制之间的文件系统变化不由此函数阻止。
std::filesystem::path resolveTemporaryProjectSaveRoot(
    const std::filesystem::path& selectedPath, const Project& project)
{
    std::error_code filesystemError;
    if ( selectedPath.empty() ) return {};
    if ( !std::filesystem::exists(selectedPath, filesystemError) ||
         filesystemError ) {
        // 未存在或查询失败均交给后续创建验证，不在此声明路径一定可写。
        return selectedPath;
    }
    filesystemError.clear();
    if ( !std::filesystem::is_directory(selectedPath, filesystemError) ||
         filesystemError ) {
        return {};
    }
    // 用户指定的空目录直接使用；非空目录仅作父目录，另选子目录隔离导出内容。
    if ( isDirectoryEmpty(selectedPath) ) return selectedPath;
    // 非空父目录原有内容保留，仅在它下方选择本项目专用的新子目录。

    std::string baseName =
        Config::pathToUtf8(project.m_temporarySourcePackagePath.stem());
    if ( baseName.empty() ) {
        // 来源包缺少名称时才使用项目标题，目录净化不反向修改项目展示标题。
        baseName = project.m_metadata.m_title;
    }
    baseName = sanitizeTemporaryFolderName(baseName);
    // 正式目录候选也限制名称字符，不把项目标题中的分隔符变成额外路径层级。

    // 这里只选择尚不存在的名称，不创建目录；后续复制步骤负责实际落盘。
    for ( int attempt = 0; attempt < 128; ++attempt ) {
        const auto candidate =
            selectedPath /
            (attempt == 0 ? baseName : fmt::format("{}_{}", baseName, attempt));
        if ( !std::filesystem::exists(candidate, filesystemError) &&
             !filesystemError ) {
            // 后缀只避让已发现的候选，不覆盖非空父目录里任何已有同名项目。
            return candidate;
        }
        filesystemError.clear();
    }
    return {};
}

/// @brief 递归复制目录内容。
/// @param sourceRoot 源目录。
/// @pre 目标不能是源目录的后代，避免递归枚举把本次输出再次当成输入。
/// @param destinationRoot 目标目录。
/// @param errorMessage 失败时写入错误信息。
/// @return 复制成功返回 true。
/// @pre 目标由另存为目录选择逻辑确定，不应指向正在使用的源缓存。
/// @details 复制普通文件与目录结构，不处理其他文件类型；失败保留已复制部分。
/// 此函数不修改项目根和临时标志，内存状态只在后续配置保存成功后切换。
/// @warning 同步递归枚举和文件复制，只用于显式另存为，不能用于每帧资源同步。
/// @note 枚举启用
/// skip_permission_denied，成功不证明权限拒绝的子目录内容已复制。
/// 复制选项允许覆盖目标同名文件，目标隔离必须由调用方保证。
bool copyDirectoryContents(const std::filesystem::path& sourceRoot,
                           const std::filesystem::path& destinationRoot,
                           std::string&                 errorMessage)
{
    std::error_code filesystemError;
    std::filesystem::create_directories(destinationRoot, filesystemError);
    // 先建立根目录，即使源目录为空也可以得到可保存项目配置的目标位置。
    if ( filesystemError ) {
        errorMessage = filesystemError.message();
        return false;
    }

    constexpr auto directoryOptions =
        std::filesystem::directory_options::skip_permission_denied;
    // 没有启用 follow_directory_symlink，不把符号链接目录作为普通子树递归枚举。
    std::filesystem::recursive_directory_iterator iterator(
        sourceRoot, directoryOptions, filesystemError);
    const std::filesystem::recursive_directory_iterator endIterator;
    // 目标已创建后枚举仍可能失败；返回失败不自动删除这个目标目录。
    if ( filesystemError ) {
        errorMessage = filesystemError.message();
        return false;
    }

#ifdef __ANDROID__
    // 两种配置路径由存储模块提供，复制时保留本地版本但推迟对外发布。
    const auto metadataDirectory = ProjectStorage::storageDirectory({});
    const auto legacyMetadata    = ProjectStorage::legacyProjectFilePath({});
#endif
    while ( iterator != endIterator ) {
        const auto entryPath = iterator->path();
        auto       relativePath =
            std::filesystem::relative(entryPath, sourceRoot, filesystemError);
        if ( filesystemError ) {
            errorMessage = filesystemError.message();
            return false;
        }

        // 保持相对层级，谱面内对音频和图片的相对引用无需在复制时重写。
        const auto destinationPath =
            (destinationRoot / relativePath).lexically_normal();
        filesystemError.clear();
        if ( iterator->is_directory(filesystemError) && !filesystemError ) {
            // 目录先创建可保留空目录，同时为后续子项提供父路径。
            std::filesystem::create_directories(destinationPath,
                                                filesystemError);
        } else if ( iterator->is_regular_file(filesystemError) &&
                    !filesystemError ) {
            std::filesystem::create_directories(destinationPath.parent_path(),
                                                filesystemError);
            if ( !filesystemError ) {
                // 按字节复制资源，不重编码图片、音频或谱面，不修改源缓存内容。
                std::filesystem::copy_file(
                    entryPath,
                    destinationPath,
                    std::filesystem::copy_options::overwrite_existing,
                    filesystemError);
#ifdef __ANDROID__
                // SAF 的目标路径是授权目录的本地镜像。谱面和媒体也要写回，
                // 否则外部目录只有项目清单，重新打开时会缺少引用的文件。
                // 分片配置和旧清单交给随后保存正式项目的流程，避免发布旧配置。
                const auto rootEntry = *relativePath.begin();
                if ( !filesystemError && rootEntry != metadataDirectory &&
                     relativePath != legacyMetadata &&
                     !Common::publishDocument(destinationPath, errorMessage) )
                    return false;
#endif
            }
        }
        if ( filesystemError ) {
            errorMessage = filesystemError.message();
            return false;
        }

        // 类型检查未归为普通文件或目录且无错误时跳过，不在此转换特殊文件。
        // 枚举途中也可能失败，不能只检查初始化便把部分复制报告成成功。
        iterator.increment(filesystemError);
        if ( filesystemError ) {
            errorMessage = filesystemError.message();
            return false;
        }
    }
    return true;
}

}  // namespace

/// @brief 获取项目控制器全局实例。
/// @return 项目控制器全局实例引用。
/// @note 静态实例的创建不等于已打开项目；当前项目仍可能为空。
/// 静态初始化安全不替代当前项目读写和请求队列各自的同步要求。
ProjectController& ProjectController::instance()
{
    static ProjectController instance;
    return instance;
}

/// @brief 构造项目控制器并订阅项目请求事件。
/// @note 订阅句柄由析构函数逐项解除，事件回调不拥有控制器实例。
/// 构造不打开默认项目，启动时是否发起打开请求由调用方决定。
ProjectController::ProjectController()
    : m_state(std::make_unique<PrivateState>())
{
    // 私有状态在订阅之前构造完成，回调从首次调用起即可使用同一请求锁。
    // 后续打开、关闭和取消操作只清理字段，不替换状态或改变回调捕获的 this。
    // 状态分配只发生在单例初始化，不进入逻辑循环或目录变更消费路径。
    // 事件入口只排入请求，不在回调里直接切换项目或销毁旧画布。
    // 保存确认和画布关闭完成后，再由逻辑线程消费可执行动作。
    /// @brief 项目控制器订阅项目事件使用的全局事件总线。
    auto& eventBus = Event::EventBus::instance();
    // 每种事件单独保存订阅句柄，析构时可以精确解除本控制器注册的回调。
    m_state->m_openProjectSubscription =
        eventBus.subscribe<Event::OpenProjectEvent>(
            [this](const Event::OpenProjectEvent& event) {
                requestOpenProject(event.m_projectPath, event.m_origin);
            });
    m_state->m_openTemporaryProjectSubscription =
        eventBus.subscribe<Event::OpenTemporaryProjectPackageEvent>(
            [this](const Event::OpenTemporaryProjectPackageEvent& event) {
                requestOpenTemporaryProjectPackage(event.m_packagePath,
                                                   event.m_origin);
            });
    m_state->m_closeProjectSubscription =
        eventBus.subscribe<Event::ProjectCloseRequestedEvent>(
            [this](const Event::ProjectCloseRequestedEvent&) {
                requestCloseProject();
            });
    m_state->m_createProjectSubscription =
        eventBus.subscribe<Event::ProjectCreateRequestedEvent>(
            [this](const Event::ProjectCreateRequestedEvent& event) {
                // 复制必要创建参数再排队，不保留可能在发布结束后失效的事件引用。
                ProjectCreationOptions options;
                options.m_title  = event.m_title;
                options.m_artist = event.m_artist;
                options.m_mapper = event.m_mapper;
                options.m_colorPaletteSchemeName =
                    event.m_colorPaletteSchemeName;
                options.m_sidebarActiveTab = event.m_sidebarActiveTab;
                requestCreateProject(
                    event.m_projectPath, options, event.m_origin);
            });
    // 完成与取消只推进请求状态，不在回调中重复执行目录复制或项目存储。
    m_state->m_projectSwitchCompletedSubscription =
        eventBus.subscribe<Event::ProjectSwitchCompletedEvent>(
            [this](const Event::ProjectSwitchCompletedEvent&) {
                completePendingProjectSwitch();
            });
    m_state->m_projectSwitchCancelledSubscription =
        eventBus.subscribe<Event::ProjectSwitchCancelledEvent>(
            [this](const Event::ProjectSwitchCancelledEvent&) {
                cancelPendingProjectSwitch();
            });
}

/// @brief 析构项目控制器并取消项目事件订阅。
/// @pre 应在外部停止发起新的项目操作后销毁，退订不能替代调用方的退出协调。
ProjectController::~ProjectController()
{
    // 析构体执行期间私有状态仍完整存活，退订需要其中保存的原订阅 ID。
    // 停止监听后才进行成员析构，请求锁不会在后台监听任务退出前销毁。
    // 监听器只访问自身状态；直接持有的当前项目在监听器销毁之后释放。
    // 回调捕获 this，先解除所有订阅再停止监听，避免控制器析构后被事件访问。
    /// @brief 项目控制器取消项目事件订阅使用的全局事件总线。
    auto& eventBus = Event::EventBus::instance();
    if ( m_state->m_openProjectSubscription != 0 ) {
        eventBus.unsubscribe<Event::OpenProjectEvent>(
            m_state->m_openProjectSubscription);
    }
    if ( m_state->m_openTemporaryProjectSubscription != 0 ) {
        eventBus.unsubscribe<Event::OpenTemporaryProjectPackageEvent>(
            m_state->m_openTemporaryProjectSubscription);
    }
    if ( m_state->m_closeProjectSubscription != 0 ) {
        eventBus.unsubscribe<Event::ProjectCloseRequestedEvent>(
            m_state->m_closeProjectSubscription);
    }
    if ( m_state->m_createProjectSubscription != 0 ) {
        eventBus.unsubscribe<Event::ProjectCreateRequestedEvent>(
            m_state->m_createProjectSubscription);
    }
    if ( m_state->m_projectSwitchCompletedSubscription != 0 ) {
        eventBus.unsubscribe<Event::ProjectSwitchCompletedEvent>(
            m_state->m_projectSwitchCompletedSubscription);
    }
    if ( m_state->m_projectSwitchCancelledSubscription != 0 ) {
        eventBus.unsubscribe<Event::ProjectSwitchCancelledEvent>(
            m_state->m_projectSwitchCancelledSubscription);
    }
    stopDirectoryWatcher();
}

/// @brief 发布项目切换需要关闭旧画布的事件。
/// @param projectPathToOpen 旧画布关闭后需要打开的项目路径。
/// @param closeOnly 是否只关闭当前项目而不打开新项目。
/// @note 空目标配合 closeOnly 表达单纯关闭；不能只靠路径是否为空推断事件用途。
void ProjectController::publishProjectSwitchNeedsCanvasClose(
    const std::filesystem::path& projectPathToOpen, bool closeOnly) const
{
    /// @brief 项目切换等待旧画布关闭的事件载荷。
    Event::ProjectSwitchNeedsCanvasCloseEvent event;
    event.m_projectPathToOpen = projectPathToOpen;
    // 载荷路径是后继目标，关闭的仍是当前旧画布，不是该路径下的新谱面。
    event.m_closeOnly = closeOnly;
    Event::EventBus::instance().publish(event);
}

/// @brief 获取当前项目。
/// @return 当前项目指针；未打开项目时返回 nullptr。
/// @note 返回非拥有观察指针，项目切换后应重新取得，不跨切换保存。
/// @pre 调用方与项目替换、关闭串行访问，不能依赖此 getter 延长对象生命期。
Project* ProjectController::currentProject()
{
    return m_currentProject.get();
}

/// @brief 获取当前项目。
/// @return 当前项目只读指针；未打开项目时返回 nullptr。
/// @note const 只限制本次访问，不为项目生命周期或并发访问额外加锁。
/// @pre 不与 openProject、closeProject 或正式目录接管并发读取项目字段。
const Project* ProjectController::currentProject() const
{
    return m_currentProject.get();
}

/// @brief 读取项目 UI 快照，供设置绘制和新建向导稳定读取。
/// @return 当前已发布的不可变项目视图，关闭完成后为 nullptr。
/// @details 工程接管和存储逻辑写入发布槽，UI 持有结果直到绘制完成；
/// 原工程及时释放，旧帧的设置写入由代次检查拒绝。
/// @warning 每个可见帧最多取得一次共享所有权；兼容路径只同步句柄复制，
/// 不等待工程切换、快照构造或旧快照回收。
std::shared_ptr<const ProjectUiState> ProjectController::uiSnapshot() const
{
    // 关闭只替换发布槽；正在使用这个不可变版本的控件仍持有原始值。
    return m_uiSnapshot.load();
}

/// @brief 用已接管的项目值构建独立读模型；无项目时撤下快照。
/// @pre 调用方串行化工程所有权、资源表与设置变更。
/// @details 每次保存都从实际内存状态读取，保证重新命名后的资源 ID、
/// 画布新增入口及项目配置在一个结果中同时可见。发布前不对读者暴露可变对象。
/// @warning 项目接管、关闭或保存低频路径；持有会话锁时只复制所需字段。
void ProjectController::publishUiSnapshot()
{
    std::shared_ptr<ProjectUiState> state;
    if ( m_currentProject ) {
        const auto& project = *m_currentProject;
        // 使用独立结果承载显示值，不能用项目指针的地址代替稳定身份。
        state = std::make_shared<ProjectUiState>();
        // 代次随投影一起发布，不从可复用的堆地址或目录名推导身份。
        state->m_generation         = m_projectGeneration;
        state->m_projectRoot        = project.m_projectRoot;
        state->m_isTemporaryProject = project.m_isTemporaryProject;
        state->m_title              = project.m_metadata.m_title;
        state->m_artist             = project.m_metadata.m_artist;
        state->m_mapper             = project.m_metadata.m_mapper;
        state->m_settings = { project.m_settings.m_colorPaletteSchemeName,
                              project.m_settings.m_autoBackupOverride };
        // 投影沿用 Project 的只读资源解析接口，但不保活逻辑侧的可变工程。
        // 显示投影仅填充已声明的字段。草稿对象、运行时句柄、工具历史由工程独占。
        // 资源路径解析复用 Project 的数据表示，读者不能用投影执行写入操作。
        // 根、条目与工作区来自锁定的同一瞬间，避免文件元数据跨两个项目拼接。
        // 持有结果的 UI 可以跨关闭完成一次目录请求或图集准备。
        auto details                  = std::make_shared<Project>();
        details->m_projectRoot        = project.m_projectRoot;
        details->m_metadata           = project.m_metadata;
        details->m_isTemporaryProject = project.m_isTemporaryProject;
        // 工具试听依赖资源 ID、路径及增益等字段，独立副本不能只复制显示名称。
        details->m_audioResources = project.m_audioResources;
        details->m_beatmaps       = project.m_beatmaps;
        // 只复制音频工具消费的工作区字段，避免复制其它画布及插件的持久状态。
        const auto& sourceWorkspace = project.m_settings.m_workspace;
        auto&       workspace       = details->m_settings.m_workspace;
        workspace.m_projectAudioToolSelectedResourceId =
            sourceWorkspace.m_projectAudioToolSelectedResourceId;
        workspace.m_projectAudioToolBrushVolume =
            sourceWorkspace.m_projectAudioToolBrushVolume;
        // 保持方块顺序和按资源保存的倍率；视图依此恢复 Z 序以及默认尺寸。
        workspace.m_projectAudioToolPlacements =
            sourceWorkspace.m_projectAudioToolPlacements;
        // 三个布尔值都来自同一版设置，避免裁剪路径采用不同的吸附状态。
        workspace.m_projectAudioToolPreviewEffectOnSelection =
            sourceWorkspace.m_projectAudioToolPreviewEffectOnSelection;
        workspace.m_projectAudioToolSnapEnabled =
            sourceWorkspace.m_projectAudioToolSnapEnabled;
        workspace.m_projectAudioToolShowVolume =
            sourceWorkspace.m_projectAudioToolShowVolume;
        // 只有填充完毕后才转成 const 类型，发布后不存在可变别名。
        state->m_details = std::move(details);
        // 只复制向导需要的标识与路径，避开草稿轨节点和音频效果配置。
        for ( const auto& audio : project.m_audioResources )
            if ( audio.m_type == AudioTrackType::Main )
                state->m_audioResources.push_back({ audio.m_id, audio.m_path });
        // 向导只提示重名，不参与打开、重命名或持久化文件入口。
        // 保持原表的精确显示名称，别名路径与文件大小写规则在此无关。
        state->m_beatmapNames.reserve(project.m_beatmaps.size());
        for ( const auto& beatmap : project.m_beatmaps )
            state->m_beatmapNames.push_back(beatmap.m_name);
    }
    // nullptr 与已完成的投影走同一发布边界，界面无需另读工程存在标志。
    // 先在发布槽外完成资源、设置和代次的投影，再一次交换整个句柄。
    m_uiSnapshot.store(std::move(state));
}

/// @brief 合并同代次的字段修改；更晚到达的同字段值优先。
/// @param edit UI 在完成操作后提交的设置差量。
/// @details 外层 optional 标记字段参与修改，内层空备份覆盖表示恢复继承。
/// 请求锁只保护槽与脏位，不等待当前工程关闭，不执行保存。
/// @warning 仅用户修改服从请求锁，页面静置不进入。
void ProjectController::queueUiSettingsEdit(ProjectUiSettingsEdit edit)
{
    std::lock_guard lock(m_uiSettingsMutex);
    // 陈旧的绘制结果不能覆盖刚在新工程提交的设置。
    if ( m_pendingUiSettingsEdit &&
         m_pendingUiSettingsEdit->m_generation > edit.m_generation )
        return;
    if ( !m_pendingUiSettingsEdit ||
         m_pendingUiSettingsEdit->m_generation != edit.m_generation ) {
        m_pendingUiSettingsEdit = std::move(edit);
    } else {
        // 同帧的另一控件可能只修改备份；合并时保留未被覆盖的调色板字段。
        if ( edit.m_colorPaletteSchemeName )
            m_pendingUiSettingsEdit->m_colorPaletteSchemeName =
                std::move(edit.m_colorPaletteSchemeName);
        if ( edit.m_autoBackupOverride )
            m_pendingUiSettingsEdit->m_autoBackupOverride =
                edit.m_autoBackupOverride;
        // 页签不替换整个工作区，另一个请求的工具布局仍在槽内。
        if ( edit.m_sidebarActiveTab )
            m_pendingUiSettingsEdit->m_sidebarActiveTab =
                std::move(edit.m_sidebarActiveTab);
        // optional 的存在性与内部 bool 值不同，关闭开关也必须保存。
        if ( edit.m_audioToolPreview )
            m_pendingUiSettingsEdit->m_audioToolPreview =
                edit.m_audioToolPreview;
        if ( edit.m_audioToolSnap )
            m_pendingUiSettingsEdit->m_audioToolSnap = edit.m_audioToolSnap;
        if ( edit.m_audioToolShowVolume )
            m_pendingUiSettingsEdit->m_audioToolShowVolume =
                edit.m_audioToolShowVolume;
        // 布局按一次手势保存整组位置和画笔状态，不能混用两份手势结果。
        if ( edit.m_audioToolLayout )
            m_pendingUiSettingsEdit->m_audioToolLayout =
                std::move(edit.m_audioToolLayout);
    }
    // 设置槽已在短锁内填好，布尔值只提示下轮是否需取锁。
    m_hasPendingUiSettingsEdit.store(true, std::memory_order_relaxed);
}

/// @brief 检查是否有配置改动等待逻辑线程处理。
bool ProjectController::hasPendingUiSettingsEdit() const
{
    return m_hasPendingUiSettingsEdit.load(std::memory_order_relaxed);
}

/// @brief 在已串行化的业务阶段应用设置，拒绝跨工程周期的旧帧请求。
/// @return 已修改的工程，空槽、只读或代次无效时返回 nullptr。
/// @pre 逻辑线程已持有会话锁，调用返回后同锁同步备份运行状态以及保存。
/// @details 先从槽中移出请求再读取工程字段，允许 UI 同时排入下一份草稿。
const Project* ProjectController::applyPendingUiSettingsEdit()
{
    std::optional<ProjectUiSettingsEdit> edit;
    {
        std::lock_guard lock(m_uiSettingsMutex);
        edit.swap(m_pendingUiSettingsEdit);
        m_hasPendingUiSettingsEdit.store(false, std::memory_order_relaxed);
    }
    // 根目录相同也可能是另一次打开；临时只读工程无权写入。
    if ( !edit || !m_currentProject || m_currentProject->m_isTemporaryProject ||
         edit->m_generation != m_projectGeneration )
        return nullptr;
    // 字段级提交避免替换项目其他设置及工作区现场。
    // 接管时才读取当前值，排队前的 UI 副本不可以替代直接由逻辑更新的字段。
    auto& settings = m_currentProject->m_settings;
    if ( edit->m_colorPaletteSchemeName )
        settings.m_colorPaletteSchemeName =
            std::move(*edit->m_colorPaletteSchemeName);
    if ( edit->m_autoBackupOverride )
        settings.m_autoBackupOverride = *edit->m_autoBackupOverride;
    // 只有通过身份与只读门禁才取得工作区引用，由后续生产保存步骤发布。
    auto& workspace = settings.m_workspace;
    // 页签使用项目文件中的稳定名称，跟随界面语言变化时也能恢复。
    if ( edit->m_sidebarActiveTab )
        workspace.m_sidebarActiveTab = std::move(*edit->m_sidebarActiveTab);
    // 从一次请求中逐个消费开关字段，缺省保留所有者最新值。
    if ( edit->m_audioToolPreview )
        workspace.m_projectAudioToolPreviewEffectOnSelection =
            *edit->m_audioToolPreview;
    if ( edit->m_audioToolSnap )
        workspace.m_projectAudioToolSnapEnabled = *edit->m_audioToolSnap;
    if ( edit->m_audioToolShowVolume )
        workspace.m_projectAudioToolShowVolume = *edit->m_audioToolShowVolume;
    // 画笔状态和位置共用一次更新边界，旧版快照一直保持原值。
    if ( auto& layout = edit->m_audioToolLayout ) {
        // 一次替换同一交互结束时的选择及布局，其它视图字段不参与覆盖。
        workspace.m_projectAudioToolSelectedResourceId =
            std::move(layout->m_selectedResourceId);
        workspace.m_projectAudioToolBrushVolume = layout->m_brushVolume;
        // 直接接管已提交的部署数组，避免持有会话锁期间复制全部条目。
        workspace.m_projectAudioToolPlacements =
            std::move(layout->m_placements);
    }
    // 返回值仅供本轮所有者同步运行设置，界面仍通过不可变发布入口读取。
    return m_currentProject.get();
}

/// @brief 请求打开项目，必要时等待 UI 完成旧画布关闭。
/// @param projectPath 要打开的项目目录或谱面文件路径。
/// @param origin 本次入口来源，随延迟请求保留给演练等结果消费者。
/// @details 空路径忽略；协作限制开启时发布拦截事件，不覆盖已存的请求状态。
/// 成功排入请求不代表项目已打开，实际结果由后续消费与打开流程决定。
/// @note 请求槽不是 FIFO，多次打开保留最新目标；来源信息与路径一起替换。
/// 请求不会立即清理当前项目，UI 仍可在保存确认中取消切换。
void ProjectController::requestOpenProject(
    const std::filesystem::path& projectPath, Event::ProjectOpenOrigin origin)
{
    enqueueOpenProjectPath(projectPath, origin, ProjectOpenMode::Normal, {});
}

/// @brief 请求打开谱面包为临时只读项目。
/// @param packagePath 后续逻辑线程解压的原始谱面包。
/// @param origin 保留到异步打开结果的用户入口。
void ProjectController::requestOpenTemporaryProjectPackage(
    const std::filesystem::path& packagePath, Event::ProjectOpenOrigin origin)
{
    enqueueOpenProjectPath(
        packagePath, origin, ProjectOpenMode::TemporaryPackage, {});
}

/// @brief 删除本次展览资源的独占目录。
/// @details 普通持久资产缓存不在这里；目录只能来源于准备阶段创建的专用根。
StagedGalleryProject::~StagedGalleryProject()
{
    if ( m_root.empty() ) return;
    // 按整份清单的暂存根清理，谱面之外的兄弟子目录也属于此会话。
    // 资产缓存由网络模块单独持有和裁剪，关闭展览不触及缓存内容。
    std::error_code error;
    std::filesystem::remove_all(m_root, error);
    if ( error ) {
        XWARN("Failed to remove staged gallery project: {}", error.message());
    }
}

/// @brief 将已准备的展览谱面交给项目的保存确认和切换事务。
/// @param stagedBeatmapPath 文件准备任务创建的私有目录内的入口谱面。
/// @param stagedRoot 展览清单下载后还原到的独占项目根。
/// @param postId 与该资源清单对应的展览编号。
/// @return 接管前拒绝返回 false；接管后无论取消或关闭都由本控制器清理。
bool ProjectController::requestOpenGalleryProject(
    const std::filesystem::path& stagedBeatmapPath,
    const std::filesystem::path& stagedRoot, std::int64_t postId)
{
    if ( postId <= 0 || !stagedBeatmapPath.is_absolute() ||
         !stagedRoot.is_absolute() )
        return false;
    // 只接管预览目录的直接子级。判断用规范路径，以免清理范围受 .. 影响。
    const auto previewRoot =
        (Config::AppPaths::configRootPath() / "gallery-preview")
            .lexically_normal();
    const auto root  = stagedRoot.lexically_normal();
    const auto chart = stagedBeatmapPath.lexically_normal();
    if ( root.parent_path() != previewRoot ) return false;
    const auto relative = chart.lexically_relative(root);
    // 同时拒绝暂存根本身和根外的入口；允许资源清单包含多层子目录。
    if ( relative.empty() || relative == "." || *relative.begin() == ".." )
        return false;
    if ( isLocalProjectOpeningBlockedByCollaboration() ) {
        // 调用方还保留目录所有权，可立即回收失败请求留下的准备文件。
        publishCollaborationProjectOpenBlocked();
        return false;
    }
    // 从接管开始，经请求、确认、已开启三个阶段持有同一份所有权。
    // 在保存提示内取消时，只回收候选目录，原有工作区和文件仍归原项目管理。
    auto gallery         = std::make_unique<StagedGalleryProject>();
    gallery->m_chartPath = chart;
    gallery->m_root      = root;
    gallery->m_postId    = postId;
    enqueueOpenProjectPath(chart,
                           Event::ProjectOpenOrigin::Unknown,
                           ProjectOpenMode::Normal,
                           std::move(gallery));
    return true;
}

/// @brief 把完整打开请求排入现有项目切换槽。
/// @details
/// 覆盖前一个事务时清掉其独占暂存所有权。实质性文件验证仍在线程外完成；
/// 旧画布关闭期间更新目标只替换新项目，不重新关闭旧画布。
/// @warning 仅显式打开调用。仅持请求锁交换状态，不在锁内释放旧暂存目录。
void ProjectController::enqueueOpenProjectPath(
    const std::filesystem::path& path, Event::ProjectOpenOrigin origin,
    ProjectOpenMode mode, std::unique_ptr<StagedGalleryProject> gallery)
{
    if ( path.empty() ) return;
    if ( isLocalProjectOpeningBlockedByCollaboration() ) {
        publishCollaborationProjectOpenBlocked();
        return;
    }
    // 局部销毁顺序先释放请求锁，再回收可能被取代的展览目录。
    std::unique_ptr<StagedGalleryProject> oldReady, oldRequested, oldSwitch;
    std::lock_guard                       lock(m_pendingMutex);
    oldReady     = std::move(m_state->m_readyGallery);
    oldRequested = std::move(m_state->m_requestedGallery);
    oldSwitch    = std::move(m_state->m_switchGallery);
    m_state->m_pendingProjectPath.clear();
    m_state->m_pendingProjectOpenMode = ProjectOpenMode::Normal;
    m_state->m_pendingProjectCreationOptions.reset();
    m_state->m_requestedProjectCreationOptions.reset();
    m_state->m_requestedProjectClose = false;
    m_pendingProjectClose            = false;
    m_state->m_projectCloseReady     = false;
    if ( !m_pendingProjectSwitchPath.empty() ) {
        // 已发出的关闭提示仍作用于同一批旧画布，目标更新无需重复弹出提示。
        // 展览目录的所有权随新目标移动，必须和目标路径在同一个锁内发布。
        m_state->m_requestedProjectPath.clear();
        m_state->m_switchOrigin                 = origin;
        m_pendingProjectSwitchPath              = path;
        m_state->m_pendingProjectSwitchOpenMode = mode;
        m_state->m_pendingProjectSwitchCreationOptions.reset();
        m_state->m_switchGallery = std::move(gallery);
    } else {
        m_state->m_requestedOrigin          = origin;
        m_state->m_requestedProjectPath     = path;
        m_state->m_requestedProjectOpenMode = mode;
        m_state->m_requestedGallery         = std::move(gallery);
    }
    m_hasPendingProjectAction.store(true, std::memory_order_release);
}

/// @brief 请求创建并打开项目，必要时等待 UI 完成旧画布关闭。
/// @param projectPath 要创建的项目根目录。
/// @param options 新项目初始设置。
/// @param origin 唤出新建向导的用户入口，成功后用于交互结果归因。
/// @note 创建与普通打开共用模式，通过独立的可选创建参数区分；不立即创建目录。
void ProjectController::requestCreateProject(
    const std::filesystem::path&  projectPath,
    const ProjectCreationOptions& options, Event::ProjectOpenOrigin origin)
{
    if ( projectPath.empty() ) {
        return;
    }
    if ( isLocalProjectOpeningBlockedByCollaboration() ) {
        publishCollaborationProjectOpenBlocked();
        return;
    }

    // 创建选项与目标路径一起排队，避免等待保存确认时被后续界面编辑影响。
    /// @brief 保护本次新建项目请求状态写入的锁。
    std::unique_ptr<StagedGalleryProject> oldReady, oldRequested, oldSwitch;
    std::lock_guard<std::mutex>           lock(m_pendingMutex);
    oldReady     = std::move(m_state->m_readyGallery);
    oldRequested = std::move(m_state->m_requestedGallery);
    oldSwitch    = std::move(m_state->m_switchGallery);
    m_state->m_pendingProjectPath.clear();
    m_state->m_pendingProjectOpenMode = ProjectOpenMode::Normal;
    m_state->m_pendingProjectCreationOptions.reset();
    m_state->m_requestedProjectClose = false;
    m_pendingProjectClose            = false;
    m_state->m_projectCloseReady     = false;
    if ( !m_pendingProjectSwitchPath.empty() ) {
        m_state->m_requestedProjectPath.clear();
        m_state->m_requestedProjectOpenMode = ProjectOpenMode::Normal;
        m_state->m_requestedProjectCreationOptions.reset();
        m_state->m_switchOrigin                 = origin;
        m_pendingProjectSwitchPath              = projectPath;
        m_state->m_pendingProjectSwitchOpenMode = ProjectOpenMode::Normal;
        m_state->m_pendingProjectSwitchCreationOptions = options;
    } else {
        m_state->m_requestedOrigin                 = origin;
        m_state->m_requestedProjectPath            = projectPath;
        m_state->m_requestedProjectOpenMode        = ProjectOpenMode::Normal;
        m_state->m_requestedProjectCreationOptions = options;
    }
    m_hasPendingProjectAction.store(true, std::memory_order_release);
}

/// @brief 请求关闭当前项目，必要时等待 UI 完成旧画布关闭。
/// @details 请求只是最新的关闭意图，不在调用线程保存或释放项目。
/// 等待 UI 期间仍可取消，完成通知之后才会产生实际关闭动作。
/// 关闭请求不经过本机打开限制检查，限制本机打开不应阻止退出当前项目。
void ProjectController::requestCloseProject()
{
    // 显式关闭取代所有尚未执行的打开请求，包括等待旧画布关闭的目标。
    /// @brief 保护本次关闭请求状态写入的锁。
    std::unique_ptr<StagedGalleryProject> oldReady, oldRequested, oldSwitch;
    std::lock_guard<std::mutex>           lock(m_pendingMutex);
    oldReady     = std::move(m_state->m_readyGallery);
    oldRequested = std::move(m_state->m_requestedGallery);
    oldSwitch    = std::move(m_state->m_switchGallery);
    m_state->m_pendingProjectPath.clear();
    m_state->m_pendingProjectOpenMode = ProjectOpenMode::Normal;
    m_state->m_pendingProjectCreationOptions.reset();
    m_state->m_requestedProjectPath.clear();
    m_state->m_requestedProjectOpenMode = ProjectOpenMode::Normal;
    m_state->m_requestedProjectCreationOptions.reset();
    m_pendingProjectSwitchPath.clear();
    m_state->m_pendingProjectSwitchOpenMode = ProjectOpenMode::Normal;
    m_state->m_pendingProjectSwitchCreationOptions.reset();
    // 路径已清空时残留来源枚举不构成有效动作，关闭动作无需伪造打开来源。
    m_state->m_requestedProjectClose = true;
    m_pendingProjectClose            = false;
    m_state->m_projectCloseReady     = false;
    m_hasPendingProjectAction.store(true, std::memory_order_release);
}

/// @brief 更新协作期间本机项目打开限制，并在首次进入限制时取消待处理切换。
/// @param blocked 是否禁止打开本机项目。
/// @note 禁止打开不会强制关闭当前项目，也不撤销已经消费到局部快照中的动作。
void ProjectController::setLocalProjectOpeningBlockedByCollaboration(
    bool blocked)
{
    const bool previous = m_localProjectOpeningBlockedByCollaboration.exchange(
        blocked, std::memory_order_acq_rel);
    // 只处理未限制到限制的边沿；重复通知和解除限制都不应取消新排入的请求。
    if ( previous == blocked || !blocked ) return;
    // 解禁只允许未来请求，不自动重放进入协作时已经取消的本机目标。
    cancelPendingProjectSwitch();
}

/// @brief 读取协作层发布的项目打开限制。
/// @return 当前禁止本机项目打开时返回 true。
/// @note 只读取限制状态，不消费该标志；重复读取不能解除协作层发布的限制。
bool ProjectController::isLocalProjectOpeningBlockedByCollaboration() const
{
    return m_localProjectOpeningBlockedByCollaboration.load(
        std::memory_order_acquire);
}

/// @brief 是否存在等待旧谱面画布关闭后的项目打开或关闭流程。
/// @return 有挂起项目切换流程时返回 true。
/// @note 不包含刚排入的请求或已经就绪的动作；不能替代待处理门闩查询。
/// 挂起关闭没有项目路径，必须同时检查 m_pendingProjectClose。
bool ProjectController::hasPendingProjectSwitch() const
{
    /// @brief 保护挂起项目切换状态读取的锁。
    std::lock_guard<std::mutex> lock(m_pendingMutex);
    return !m_pendingProjectSwitchPath.empty() || m_pendingProjectClose;
}

/// @brief 完成 UI 侧逐个关闭旧谱面画布后的项目切换流程。
/// @pre 调用方已完成旧画布关闭及其保存确认；本函数不重复验证画布状态。
/// @note 没有挂起切换时忽略通知，不能凭完成事件创建新的项目请求。
/// @note 只推进等待阶段；真正打开或关闭仍由逻辑线程消费动作后执行。
void ProjectController::completePendingProjectSwitch()
{
    // UI 完成通知仅推进待处理状态，不在事件回调中执行文件读取或目录扫描。
    /// @brief 保护挂起项目切换状态推进的锁。
    std::lock_guard<std::mutex> lock(m_pendingMutex);
    if ( m_pendingProjectClose ) {
        // 仅关闭没有后继路径，用独立 ready 标记而非空路径表示其可执行状态。
        m_pendingProjectClose        = false;
        m_state->m_projectCloseReady = true;
        m_hasPendingProjectAction.store(true, std::memory_order_release);
        return;
    }

    if ( m_pendingProjectSwitchPath.empty() ) return;
    // 重复完成通知没有对应挂起路径时无效，防止已交付目标再次进入就绪槽。

    // 将等待 UI 的槽转交给逻辑线程就绪槽，并清空前者，防止重复完成通知重放。
    m_state->m_pendingProjectPath     = m_pendingProjectSwitchPath;
    m_state->m_pendingOrigin          = m_state->m_switchOrigin;
    m_state->m_pendingProjectOpenMode = m_state->m_pendingProjectSwitchOpenMode;
    m_state->m_readyGallery           = std::move(m_state->m_switchGallery);
    m_state->m_pendingProjectCreationOptions =
        m_state->m_pendingProjectSwitchCreationOptions;
    // 路径、模式、创建参数和来源属于同一请求，不能只转移路径留下旧选项。
    m_pendingProjectSwitchPath.clear();
    m_state->m_pendingProjectSwitchOpenMode = ProjectOpenMode::Normal;
    m_state->m_pendingProjectSwitchCreationOptions.reset();
    m_hasPendingProjectAction.store(true, std::memory_order_release);
}

/// @brief 取消所有挂起项目切换流程。
/// @note 只撤销尚未消费的请求，不撤销已经执行的文件写入或已交接的项目。
/// 请求门闩清零不是取消正在执行的 I/O；本控制器没有在此中断文件读写。
/// 取消不会恢复 UI 已经关闭的画布，也不重建其编辑会话。
void ProjectController::cancelPendingProjectSwitch()
{
    // 取消涵盖请求、等待 UI 和已就绪三个阶段，不能只清掉当前对话框对应的路径。
    /// @brief 保护挂起项目切换状态清理的锁。
    std::unique_ptr<StagedGalleryProject> oldReady, oldRequested, oldSwitch;
    std::lock_guard<std::mutex>           lock(m_pendingMutex);
    oldReady     = std::move(m_state->m_readyGallery);
    oldRequested = std::move(m_state->m_requestedGallery);
    oldSwitch    = std::move(m_state->m_switchGallery);
    m_state->m_pendingProjectPath.clear();
    m_state->m_pendingProjectOpenMode = ProjectOpenMode::Normal;
    m_state->m_pendingProjectCreationOptions.reset();
    m_state->m_requestedProjectPath.clear();
    m_state->m_requestedProjectOpenMode = ProjectOpenMode::Normal;
    m_state->m_requestedProjectCreationOptions.reset();
    m_pendingProjectSwitchPath.clear();
    m_state->m_pendingProjectSwitchOpenMode = ProjectOpenMode::Normal;
    m_state->m_pendingProjectSwitchCreationOptions.reset();
    m_state->m_requestedProjectClose = false;
    m_pendingProjectClose            = false;
    m_state->m_projectCloseReady     = false;
    m_hasPendingProjectAction.store(false, std::memory_order_release);
    // 清门闩与清槽都在同一锁内，后续新请求可重新置位，不永久禁用消费入口。
}

/// @brief 消费逻辑线程本轮需要处理的项目切换动作。
/// @param needsCanvasClose 当前是否需要先关闭旧谱面画布。
/// @note 参数描述消费时的会话状态，不由待处理请求的路径是否存在决定。
/// @return 本轮需要执行的关闭或打开动作。
/// @details 返回值是动作快照，文件操作由逻辑线程调用方执行。
/// @pre 只由逻辑侧单一消费者调用，不能让多个线程竞争执行取出的项目动作。
/// 等待 UI 时允许返回空动作，空动作不等同于用户已经取消请求。
/// @pre needsCanvasClose 来自当前旧会话状态，而不是待打开项目的谱面数量。
/// @warning 逻辑轮询入口；无动作时走原子门闩快路，不在此扫描目录或等待 UI。
/// @note UI/事件线程写请求和完成状态，逻辑线程消费；原子位只提供快速通知。
/// 路径和选项仍由互斥锁保护，不能把 acquire 当成无锁读取复杂状态的许可。
ProjectController::PendingProjectAction
ProjectController::consumePendingProjectAction(bool needsCanvasClose)
{
    // 门闩只表示状态可能需要处理，不代替互斥锁对路径及选项的成组保护。
    // exchange 清掉本轮通知；后续请求仍可再次置位，交由后续轮次消费。
    if ( !m_hasPendingProjectAction.exchange(false,
                                             std::memory_order_acq_rel) ) {
        return {};
    }

    /// @brief 本轮要返回给逻辑线程的项目动作。
    PendingProjectAction action;
    // 返回值可同时携带关闭和打开意图，调用方须按关闭旧项目再打开目标的顺序处理。
    /// @brief 本轮消费到的项目打开请求。
    std::filesystem::path requestedPath;
    /// @brief 本轮消费到的项目打开模式。
    ProjectOpenMode requestedOpenMode = ProjectOpenMode::Normal;
    /// @brief 本轮请求的用户入口，不受后续请求覆盖。
    Event::ProjectOpenOrigin requestedOrigin{
        Event::ProjectOpenOrigin::Unknown
    };
    /// @brief 本轮消费到的项目创建初始设置。
    std::optional<ProjectCreationOptions> requestedCreationOptions;
    /// @brief 展览暂存跨此轮等待状态或直接交给打开事务。
    std::unique_ptr<StagedGalleryProject> requestedGallery;
    /// @brief 本轮是否消费到项目关闭请求。
    bool requestedClose = false;
    /// @brief 本轮是否需要通知 UI 先关闭旧画布。
    bool shouldPublishCanvasClose = false;
    /// @brief 通知 UI 关闭旧画布后要打开的项目路径。
    std::filesystem::path canvasCloseProjectPath;
    /// @brief 通知 UI 关闭旧画布后是否只关闭项目。
    bool canvasCloseOnly = false;
    // 发布载荷先在局部准备，持锁状态只管理请求，不直接调用外部事件处理者。

    {
        /// @brief 保护从待处理请求队列取出请求的锁。
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        if ( m_state->m_requestedProjectClose ) {
            // 取出后立即清请求位，等待关闭由另外的 pending 状态接续。
            requestedClose                   = true;
            m_state->m_requestedProjectClose = false;
        }
        if ( !m_state->m_requestedProjectPath.empty() ) {
            requestedPath     = m_state->m_requestedProjectPath;
            requestedOrigin   = m_state->m_requestedOrigin;
            requestedOpenMode = m_state->m_requestedProjectOpenMode;
            // 取走独占租用后，即使另一请求接管待处理槽也不会删除本轮目录。
            requestedGallery = std::move(m_state->m_requestedGallery);
            requestedCreationOptions =
                m_state->m_requestedProjectCreationOptions;
            // 局部值副本在解锁后继续使用，不借用可能被新请求替换的字符串与选项。
            m_state->m_requestedProjectPath.clear();
            m_state->m_requestedProjectOpenMode = ProjectOpenMode::Normal;
            m_state->m_requestedProjectCreationOptions.reset();
        }
    }

    // 将请求快照转换为立即动作或等待 UI 的动作；此处不实际释放当前项目。
    if ( requestedClose ) {
        if ( needsCanvasClose ) {
            // 延迟阶段不返回实际关闭动作，UI 仍有机会保存或取消旧会话。
            /// @brief 保护关闭请求转入 UI 等待状态的锁。
            std::lock_guard<std::mutex> lock(m_pendingMutex);
            m_state->m_pendingProjectPath.clear();
            m_state->m_pendingProjectOpenMode = ProjectOpenMode::Normal;
            m_state->m_pendingProjectCreationOptions.reset();
            m_pendingProjectSwitchPath.clear();
            m_state->m_pendingProjectSwitchOpenMode = ProjectOpenMode::Normal;
            m_state->m_pendingProjectSwitchCreationOptions.reset();
            m_pendingProjectClose    = true;
            shouldPublishCanvasClose = true;
            canvasCloseOnly          = true;
            XINFO(
                "Project close deferred until current beatmap canvases close.");
        } else {
            action.m_closeProject = true;
            // 无画布需要确认时直接交付动作，不额外发布一轮 UI 关闭事件。
        }
    }

    if ( !requestedPath.empty() ) {
        if ( needsCanvasClose ) {
            /// @brief 保护打开请求转入 UI 等待状态的锁。
            std::lock_guard<std::mutex> lock(m_pendingMutex);
            m_state->m_pendingProjectPath.clear();
            m_state->m_pendingProjectOpenMode = ProjectOpenMode::Normal;
            m_state->m_pendingProjectCreationOptions.reset();
            m_pendingProjectClose                   = false;
            m_pendingProjectSwitchPath              = requestedPath;
            m_state->m_switchOrigin                 = requestedOrigin;
            m_state->m_pendingProjectSwitchOpenMode = requestedOpenMode;
            // 保存询问由 UI 异步处理，确认前要保活用于下一步打开的下载文件。
            m_state->m_switchGallery = std::move(requestedGallery);
            m_state->m_pendingProjectSwitchCreationOptions =
                requestedCreationOptions;
            // 挂起请求等待完成事件；不在此重新置门闩形成逐帧重复关闭通知。
            shouldPublishCanvasClose = true;
            canvasCloseProjectPath   = requestedPath;
            canvasCloseOnly          = false;
            XINFO(
                "Project open deferred until current beatmap canvases close: "
                "{}",
                Config::pathToUtf8(requestedPath));
        } else {
            action.m_projectPathToOpen = requestedPath;
            // 这里只交付打开意图，不在消费函数中校验目录或执行谱包解压。
            action.m_origin                 = requestedOrigin;
            action.m_projectCreationOptions = requestedCreationOptions;
            action.m_projectOpenMode        = requestedOpenMode;
            action.m_gallery                = std::move(requestedGallery);
        }
    }

    // 发布事件放在状态锁之外，允许事件消费者回调完成/取消接口而不重入持锁区。
    if ( shouldPublishCanvasClose ) {
        // 事件载荷按本轮快照构造，发布期间发生的新请求由其各自的槽和门闩接续。
        publishProjectSwitchNeedsCanvasClose(canvasCloseProjectPath,
                                             canvasCloseOnly);
    }

    {
        // 事件消费者可能已同步完成关闭；同轮检查就绪槽，避免额外等待一轮。
        /// @brief 保护 UI 完成后的延迟动作消费锁。
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        if ( m_state->m_projectCloseReady ) {
            // 消费完成标志后清空，避免后一轮重复关闭已经释放的项目。
            action.m_closeProject        = true;
            m_state->m_projectCloseReady = false;
        }
        // 已选定的立即打开动作优先，不让旧的就绪路径覆盖本轮目标。
        if ( action.m_projectPathToOpen.empty() &&
             !m_state->m_pendingProjectPath.empty() ) {
            action.m_projectPathToOpen = m_state->m_pendingProjectPath;
            action.m_origin            = m_state->m_pendingOrigin;
            action.m_projectOpenMode   = m_state->m_pendingProjectOpenMode;
            action.m_gallery           = std::move(m_state->m_readyGallery);
            action.m_projectCreationOptions =
                m_state->m_pendingProjectCreationOptions;
            m_state->m_pendingProjectPath.clear();
            m_state->m_pendingProjectOpenMode = ProjectOpenMode::Normal;
            m_state->m_pendingProjectCreationOptions.reset();
            // 就绪动作被取走后清空参数，下一次普通打开不会继承旧创建设置。
        }
    }

    return action;
}

/// @brief 判断是否存在待逻辑线程消费的项目切换动作。
/// @return 存在待检查的状态更新时返回 true，不承诺立即得到非空动作。
/// @note 等待 UI 时可能为 false；应使用挂起切换查询区分“等待中”与“无请求”。
/// @warning 每 update 的只读快路；不应为查询请求状态引入项目扫描或磁盘访问。
bool ProjectController::hasPendingProjectAction() const
{
    return m_hasPendingProjectAction.load(std::memory_order_acquire);
}

/// @brief 打开项目并启动项目目录监听。
/// @param projectPath 要打开的项目目录或谱面文件路径。
/// @param creationOptions 有值时允许创建目录，仅无既有配置时应用初始设置。
/// @param temporaryInfo 临时项目的源谱包信息；projectPath 此时指向解压缓存。
/// @note 临时来源只改变项目属性与显示来源，不把文件读写重定向到压缩包内部。
/// @details 成功结果包含目标谱面与音效注册请求，调用方仍需完成会话和音频接入。
/// 配置读取或回写失败可退化为扫描结果；路径无效及空临时谱包则返回未打开。
/// @note 进度事件标示处理阶段，不是磁盘写入成功或项目切换完成的独立凭证。
/// @pre 旧画布关闭和旧项目副作用清理由调用方协调，本函数不弹出保存确认。
/// @return 打开项目后的结果信息。
/// @warning
/// 低频项目切换入口，包含目录扫描、配置读写和监听器启动，不用于逐帧调用。
ProjectController::OpenProjectResult ProjectController::openProject(
    const std::filesystem::path&                 projectPath,
    const std::optional<ProjectCreationOptions>& creationOptions,
    const std::optional<TemporaryProjectInfo>&   temporaryInfo,
    std::unique_ptr<StagedGalleryProject>        gallery)
{
    /// @brief 本次打开项目的返回结果。
    OpenProjectResult result;
    // 请求排队后协作状态仍可能变化，真正执行时再次检查，而非只信任入口校验。
    if ( isLocalProjectOpeningBlockedByCollaboration() ) {
        publishCollaborationProjectOpenBlocked();
        return result;
    }
    /// @brief 调用方传入路径的绝对规范形式。
    const std::filesystem::path requestedProjectPath =
        makeAbsoluteNormalizedPath(projectPath);
    // 拖入文件时实际项目根将另行改为父目录，不改变保存的目标谱面路径。
    /// @brief 实际打开的项目目录路径。
    std::filesystem::path actualProjectPath = requestedProjectPath;
    /// @brief 若传入谱面文件，则记录需要自动打开的谱面路径。
    std::filesystem::path targetBeatmapPath;
    /// @brief 本次打开是否来自临时谱面包。
    const bool isPackageOpen = temporaryInfo && temporaryInfo->m_isTemporary;
    // 展览入口与本地文件入口共用目录扫描，写入与清理仍由展览身份管控。
    const bool galleryOpen = gallery != nullptr;
    // 临时缓存是实际读取位置，源谱包是诊断展示位置，两者不能混用作写入目标。
    /// @brief 失败提示中展示给用户的源路径。
    const std::filesystem::path failureDisplayPath =
        isPackageOpen ? temporaryInfo->m_sourcePackagePath : projectPath;
    publishProjectOpenProgress(
        Event::ProjectOpenProgressStage::Validating,
        0.10F,
        projectOpenProgressPathDetail(failureDisplayPath));

    // 创建和打开共享资源恢复流程，区别在于创建允许建立尚不存在的目录。
    if ( creationOptions ) {
        // 新建选项也允许用于已有目录，不在这里清空该目录的既有资源。
        std::error_code filesystemError;
        if ( !std::filesystem::exists(actualProjectPath, filesystemError) ) {
            std::filesystem::create_directories(actualProjectPath,
                                                filesystemError);
            if ( filesystemError ) {
                const std::string message =
                    "无法创建项目目录：" +
                    Config::pathToUtf8(actualProjectPath);
                XERROR("Failed to create project directory: {}",
                       Config::pathToUtf8(actualProjectPath));
                publishProjectOpenFailed(
                    failureDisplayPath, message, isPackageOpen);
                return result;
            }
        }

        filesystemError.clear();
        if ( !std::filesystem::is_directory(actualProjectPath,
                                            filesystemError) ||
             filesystemError ) {
            const std::string message = "创建项目失败，目标不是文件夹：" +
                                        Config::pathToUtf8(actualProjectPath);
            XERROR("Failed to create project: Target is not a directory: {}",
                   Config::pathToUtf8(actualProjectPath));
            publishProjectOpenFailed(
                failureDisplayPath, message, isPackageOpen);
            return result;
        }
        actualProjectPath = makeAbsoluteNormalizedPath(actualProjectPath);
    } else {
        std::error_code requestedPathError;
        const bool      requestedPathIsFile =
            std::filesystem::exists(requestedProjectPath, requestedPathError) &&
            !requestedPathError &&
            std::filesystem::is_regular_file(requestedProjectPath,
                                             requestedPathError) &&
            !requestedPathError;
        if ( requestedPathIsFile ) {
            // 普通文件以父目录为项目根。展览按清单的共同根扫描，
            // 保证入口在子目录时也能解析放在其它目录的配套资产。
            targetBeatmapPath = requestedProjectPath;
            actualProjectPath = galleryOpen
                                    ? gallery->m_root
                                    : makeAbsoluteNormalizedPath(
                                          requestedProjectPath.parent_path());
        }
    }

    std::error_code actualPathError;
    const bool      actualProjectPathIsDirectory =
        std::filesystem::exists(actualProjectPath, actualPathError) &&
        !actualPathError &&
        std::filesystem::is_directory(actualProjectPath, actualPathError) &&
        !actualPathError;
    if ( !actualProjectPathIsDirectory ) {
        // 无效项目根在候选对象分配前拒绝，不把当前项目换成一个空对象。
        const std::string message =
            "路径不存在或不是文件夹：" + Config::pathToUtf8(actualProjectPath);
        XERROR(
            "Failed to open project: Path does not exist or is not a "
            "directory: {}",
            Config::pathToUtf8(actualProjectPath));
        publishProjectOpenFailed(failureDisplayPath, message, isPackageOpen);
        return result;
    }

    XINFO("Opening project at: {}", Config::pathToUtf8(actualProjectPath));

    // 候选项目先局部组装，前置校验失败不会把当前项目替换成半成品。
    /// @brief 新创建并等待接管为当前项目的项目实例。
    auto newProject = std::make_unique<Project>();
    // 当前项目的所有权暂不变更，后面的目录和临时谱包检查仍可能提前返回。
    newProject->m_projectRoot = actualProjectPath;
    if ( galleryOpen ) {
        // 展览和临时谱包共用编辑权限，但没有可另存的源谱包。
        // 该标志随着项目快照传给资源和谱面管理器，前端可用同一权限口径。
        newProject->m_isTemporaryProject = true;
    } else if ( isPackageOpen ) {
        newProject->m_isTemporaryProject = true;
        newProject->m_temporarySourcePackagePath =
            temporaryInfo->m_sourcePackagePath;
    }
    newProject->m_metadata.m_title =
        Config::pathToUtf8(actualProjectPath.filename());
    // 目录名只是初始展示值，成功读取的项目配置稍后可以恢复用户标题。

    publishProjectOpenProgress(
        Event::ProjectOpenProgressStage::ScanningDirectory,
        0.18F,
        projectOpenProgressPathDetail(actualProjectPath));
    /// @brief 当前项目目录扫描结果。
    auto directoryScan =
        m_state->m_projectDirectoryScanner.scan(actualProjectPath);
    if ( !directoryScan.m_success ) {
        // 当前实现记录扫描失败后仍继续恢复配置，不将其视为整个打开操作立即失败。
        XERROR("Error while scanning project directory: {}",
               Config::pathToUtf8(actualProjectPath));
    }

    publishProjectOpenProgress(
        Event::ProjectOpenProgressStage::BuildingResources,
        0.34F,
        projectOpenProgressPathDetail(actualProjectPath));
    // 文件系统扫描提供当前资源基线，持久化配置随后只恢复其设置与引用信息。
    m_state->m_projectResourceService.buildInitialResources(*newProject,
                                                            directoryScan);
    // 资源基线来自扫描，不直接信任描述文件中可能已失效的文件清单。

    publishProjectOpenProgress(
        Event::ProjectOpenProgressStage::LoadingConfiguration, 0.46F, ".mmm");
    /// @brief 是否存在新分片或旧单文件项目配置。
    const bool projectConfigurationExists =
        !galleryOpen &&
        ProjectStorage::hasProjectConfiguration(actualProjectPath);
    // 保留打开时的存在性快照，后面首次保存创建配置不能改变默认值应用判断。
    /// @brief 从分片或旧单文件读取出的持久化项目配置。
    auto persistedProject = [&] {
        // 展览从服务清单建立临时项目。附件中的配置不能恢复其他项目的
        // 工作区、资源引用或本机持久化设置。
        if ( galleryOpen ) return ProjectStorage::LoadResult{};
        // 同路径重开时先作废旧后台请求；若它已经开始则在本次读取前完成。
        // 先读后合并才能还原资源的显式设置，不能与旧后台分片替换交错。
        // 读取只在这个作用域排他，后续音频探测及事件派发不占用分片写锁。
        const auto& order = m_state->m_directorySaveOrder;
        order->m_latest.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard diskLock(order->m_diskMutex);
        return m_state->m_projectStorage.load(actualProjectPath);
    }();
    // 配置是否存在与读取是否成功分别保留，创建默认值不能掩盖已存在但损坏的配置。
    // 先恢复排除列表及工作区等用户状态，再合并音频配置；不直接用旧列表替代扫描。
    if ( persistedProject.m_success ) {
        auto& loadedProject = persistedProject.m_project;
        /// @brief 需要从旧版 m_volume 迁移且不信任持久化类型的资源。
        const auto legacyAudioResourceKeys =
            ProjectResourceService::collectLegacyAudioResourceKeys(
                persistedProject.m_serializedProject);
        newProject->m_metadata = loadedProject.m_metadata;
        // 只迁移用户状态，项目根与临时来源继续由本次实际打开位置决定。
        newProject->m_settings        = loadedProject.m_settings;
        newProject->m_draftLaneGroups = loadedProject.m_draftLaneGroups;
        newProject->m_excludedBeatmapPaths =
            loadedProject.m_excludedBeatmapPaths;
        newProject->m_excludedAudioPaths = loadedProject.m_excludedAudioPaths;

        m_state->m_projectResourceService.mergePersistedAudioResources(
            *newProject, loadedProject, legacyAudioResourceKeys);
        if ( !legacyAudioResourceKeys.empty() ) {
            XINFO("Migrated {} legacy audio resource configurations.",
                  legacyAudioResourceKeys.size());
        }

        // 旧音频引用迁移按谱面记录结果，单个失败仅记录，不阻止其余资源恢复。
        // 迁移可能写回谱面文件，不是单纯恢复项目描述的内存操作。
        const auto legacyBeatmapAudioMigration =
            m_state->m_projectResourceService.migrateLegacyBeatmapAudioTracks(
                *newProject, loadedProject);
        if ( legacyBeatmapAudioMigration.m_migratedBeatmapCount > 0 ) {
            XINFO(
                "Migrated {} legacy beatmap audio track references to MMM v2 "
                "samples.",
                legacyBeatmapAudioMigration.m_migratedBeatmapCount);
        }
        for ( const auto& failedBeatmapPath :
              legacyBeatmapAudioMigration.m_failedBeatmapPaths ) {
            XWARN("Failed to migrate legacy beatmap audio reference: {}",
                  failedBeatmapPath);
        }

        XINFO("Project configuration loaded from {} storage.",
              persistedProject.m_source == ProjectStorage::Source::Split
                  ? "split"
                  : "legacy");
    } else if ( projectConfigurationExists ) {
        XWARN("Failed to load project configuration, using scanned results: {}",
              persistedProject.m_errorMessage);
    }

    publishProjectOpenProgress(
        Event::ProjectOpenProgressStage::MigratingConfiguration,
        0.58F,
        projectOpenProgressPathDetail(actualProjectPath));
    // 以配置是否存在而非加载成功判定新建，避免配置损坏时套用创建参数覆盖用户信息。
    if ( creationOptions && !projectConfigurationExists ) {
        // 即使本次请求称为创建，已存在配置的目录仍按恢复项目处理。
        applyProjectCreationOptions(
            *newProject,
            *creationOptions,
            Config::pathToUtf8(actualProjectPath.filename()));
    }
    if ( temporaryInfo && temporaryInfo->m_isTemporary ) {
        // 标题采用包名而非带时间后缀的缓存目录名，保持只读阅览的来源可辨识。
        const auto packageTitle =
            Config::pathToUtf8(temporaryInfo->m_sourcePackagePath.stem());
        if ( !packageTitle.empty() ) {
            newProject->m_metadata.m_title = packageTitle;
        }
    }

    // 恢复后的排除项作用于合并结果，防止扫描把用户移除但仍在磁盘上的资源重新加入。
    m_state->m_projectResourceService.applyExcludedResources(*newProject);
    // 排除过滤发生在配置合并和旧音轨迁移之后，不能假定前面的探测已跳过排除项。

    // 普通项目允许为空；临时谱包必须含可阅览谱面，否则不交付一个空的只读项目。
    if ( galleryOpen && targetBeatmapPath.empty() ) {
        publishProjectOpenFailed(projectPath, "展览入口谱面已不存在", true);
        return result;
    }
    if ( isPackageOpen && newProject->m_beatmaps.empty() ) {
        // 这里检查收录列表非空，不承诺列表中每份谱面都已成功加载成编辑会话。
        const std::string message = "谱面包内没有可打开的谱面文件";
        XERROR("Temporary project package contains no supported beatmaps: {}",
               Config::pathToUtf8(temporaryInfo->m_sourcePackagePath));
        publishProjectOpenFailed(
            temporaryInfo->m_sourcePackagePath, message, true);
        return result;
    }

    // 谱包入口没有指定单个谱面时默认打开资源列表首项，不覆盖已有的明确目标。
    if ( temporaryInfo && temporaryInfo->m_isTemporary &&
         targetBeatmapPath.empty() && !newProject->m_beatmaps.empty() ) {
        targetBeatmapPath =
            actualProjectPath /
            Config::utf8ToPath(newProject->m_beatmaps.front().m_filePath);
    }

    publishProjectOpenProgress(
        Event::ProjectOpenProgressStage::SavingConfiguration, 0.68F, ".mmm");
    std::string storageError;
    // 存储错误独立于扫描结果，写回失败不会撤销已恢复的候选内存内容。
    // 新分片成功写入后才清理旧配置；写入失败仍允许阅览已恢复到内存的项目。
    if ( !galleryOpen ) {
        // 展览保持资源只读，不生成本地项目设置分片。
        // 写回完整候选时再次推进保存序号，避免旧监视通知随后覆盖已恢复配置。
        // 正式接管工程和发布进度均在写锁外，回调无需等待此锁。
        const auto& order = m_state->m_directorySaveOrder;
        order->m_latest.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard diskLock(order->m_diskMutex);
        if ( m_state->m_projectStorage.save(
                 *newProject, actualProjectPath, storageError) ) {
            // 打开临时谱包时同样保存描述文件，但写入目录是缓存，不是原始谱包。
            if ( persistedProject.m_success &&
                 !m_state->m_projectStorage.removeLegacyProjectFile(
                     actualProjectPath, storageError) ) {
                XWARN(
                    "Project split storage saved but legacy file could not be "
                    "removed: {}",
                    storageError);
            } else if ( persistedProject.m_source ==
                        ProjectStorage::Source::Legacy ) {
                XINFO(
                    "Legacy mmm_project.json migrated to split .mmm storage.");
            }
        } else {
            XWARN(
                "Failed to save split project storage while opening project: "
                "{}",
                storageError);
        }
    }

    publishProjectOpenProgress(Event::ProjectOpenProgressStage::PreparingAudio,
                               0.76F,
                               newProject->m_metadata.m_title);
    std::size_t audioResourceIndex = 0;
    // 进度按全部资源位置推进，仅 Effect 产生注册事件；这不是已解码字节比例。
    const std::size_t audioResourceCount = newProject->m_audioResources.size();
    // 分母在遍历前固定，注册请求列表增长不改变本阶段的进度基准。
    for ( const auto& resource : newProject->m_audioResources ) {
        const float resourceProgress =
            audioResourceCount == 0
                ? 0.80F
                : 0.76F + 0.04F * static_cast<float>(audioResourceIndex + 1) /
                              static_cast<float>(audioResourceCount);
        ++audioResourceIndex;
        // 此处只汇集音效注册请求，主音轨由后续会话加载；不在控制器里解码全部音频。
        if ( resource.m_type != AudioTrackType::Effect ) {
            continue;
        }

        publishProjectOpenProgress(
            Event::ProjectOpenProgressStage::PreparingAudio,
            resourceProgress,
            resource.m_id);

        /// @brief 音效资源在项目目录中的绝对路径。
        auto absolutePath =
            actualProjectPath / Config::utf8ToPath(resource.m_path);
        std::error_code resourcePathError;
        if ( !std::filesystem::exists(absolutePath, resourcePathError) ||
             resourcePathError ) {
            // 缺失音效不阻止项目打开，只是不向后续加载器交付不可定位的登记请求。
            continue;
        }

        /// @brief 需要调用方登记的按需加载音效请求。
        AudioRegistrationRequest registrationRequest;
        registrationRequest.m_resource     = resource;
        registrationRequest.m_absolutePath = absolutePath;
        result.m_effectRegistrations.push_back(registrationRequest);
        // 返回值拥有资源配置副本，不借用即将接管为当前项目的列表元素。
    }

    // 候选状态完整后才交接所有权并启动监听；临时缓存路径不写入最近项目。
    {
        // 生命周期交接与仍需要即时结果的向导确认入口串行化；目录准备和监听都在锁外。
        std::lock_guard lock(EditorEngine::instance().getSessionMutex());
        m_currentProject = std::move(newProject);
        // UI 只用编号判断讨论栏等视图是否可用，不需等待会话注册表锁。
        // 实际资源读取仍经过原有项目快照的发布机制，不能借编号读取可变项目。
        m_currentGalleryPostId.store(galleryOpen ? gallery->m_postId : 0,
                                     std::memory_order_relaxed);
        m_state->m_activeGallery = std::move(gallery);
        ++m_projectGeneration;
        publishUiSnapshot();
    }
    // 交接后旧的 currentProject 观察地址不再有效，上层不能跨打开流程缓存它。
    // 展览由远端管理；文件管理器不把本机暂存变动当作展览修订。
    if ( !galleryOpen ) m_projectDirectoryWatcher.start(actualProjectPath);
    // 监听器启停不作为 m_opened 的独立验收条件；结果表示项目已接管到控制器。
    if ( !galleryOpen && !isPackageOpen ) {
        Config::AppConfig::instance().addRecentProject(
            Config::pathToUtf8(actualProjectPath));
    }

    result.m_opened            = true;
    result.m_actualProjectPath = actualProjectPath;
    result.m_targetBeatmapPath = targetBeatmapPath;
    // 目标路径供上层继续打开谱面；项目打开成功与目标谱面加载成功是两个事件。
    result.m_projectTitle = m_currentProject->m_metadata.m_title;
    result.m_beatmapCount = m_currentProject->m_beatmaps.size();
    // 这是项目入口数量，不是已成功加载到画布的谱面数量。

    return result;
}

/// @brief 解压谱面包并作为临时只读项目打开。
/// @details
/// 准备与打开是两个失败边界：前者失败无可用项目根，后者失败清理已备缓存。
/// 原谱包只作为输入，项目配置写入发生在解压缓存中，不重写源包。
/// @param packagePath 要打开的谱面包路径。
/// @return 打开项目后的结果信息。
ProjectController::OpenProjectResult
ProjectController::openTemporaryProjectPackage(
    const std::filesystem::path& packagePath)
{
    OpenProjectResult result;
    auto              prepared = prepareTemporaryProjectPackage(packagePath);
    // 先取得独立缓存再进入通用打开流程，避免把压缩文件本身当作项目目录扫描。
    if ( !prepared.m_success ) {
        XERROR("Temporary package open failed: {}", prepared.m_errorMessage);
        publishProjectOpenFailed(packagePath, prepared.m_errorMessage, true);
        return result;
    }

    result = openProject(prepared.m_temporaryInfo.m_cacheProjectPath,
                         std::nullopt,
                         prepared.m_temporaryInfo);
    // 准备阶段成功后由本层接管缓存清理责任，项目打开失败不能遗留这次解压目录。
    if ( !result.m_opened ) {
        // 清理只针对本次准备结果，不删除源谱包；删除错误不改变已经失败的打开结果。
        std::error_code filesystemError;
        std::filesystem::remove_all(prepared.m_temporaryInfo.m_cacheProjectPath,
                                    filesystemError);
    }
    return result;
}

/// @brief 仅解压谱面包并准备临时项目目录，不切换当前项目。
/// @param packagePath 要准备的谱面包路径。
/// @return 临时项目准备结果。
/// @details
/// 成功只说明解压完成，不保证内部已有受支持谱面；内容判定留给打开阶段。
/// @note 成功结果交付缓存目录，调用方若不再打开，需负责后续缓存生命周期。
/// 准备结果不包含项目资源列表或编辑会话，不能直接用于替换当前工作区。
/// @warning
/// 同步读取与解压整包，调用方应安排在低频项目准备流程，不用于逐帧更新。
ProjectController::PreparedTemporaryProjectResult
ProjectController::prepareTemporaryProjectPackage(
    const std::filesystem::path& packagePath) const
{
    PreparedTemporaryProjectResult result;
    // 默认失败状态，只有完整解压后才交付可使用的缓存信息。
    std::error_code filesystemError;
    if ( packagePath.empty() ||
         !std::filesystem::is_regular_file(packagePath, filesystemError) ||
         filesystemError ) {
        result.m_errorMessage = "谱面包文件不存在";
        return result;
    }
    if ( !isTemporaryPackagePath(packagePath) ) {
        // 后缀通过只是进入归档读取的条件，不能作为 ZIP 内容有效性的证明。
        result.m_errorMessage = "不支持的谱面包扩展名";
        return result;
    }

    std::string errorMessage;
    auto        tempProjectRoot =
        createTemporaryProjectRoot(packagePath, errorMessage);
    if ( !tempProjectRoot ) {
        // 未取得目录前没有本批解压内容，不扫描或清理共享缓存根。
        result.m_errorMessage = errorMessage;
        return result;
    }

    // 提前准备不替换当前项目；解压途中失败只清理本次创建的缓存根。
    if ( !extractArchivePackageToDirectory(
             packagePath, *tempProjectRoot, errorMessage) ) {
        std::filesystem::remove_all(*tempProjectRoot, filesystemError);
        result.m_errorMessage = errorMessage;
        return result;
    }

    result.m_success = true;
    // 来源路径与缓存路径分别返回，提示来源和访问解压内容应使用不同字段。
    result.m_temporaryInfo.m_isTemporary       = true;
    result.m_temporaryInfo.m_sourcePackagePath = packagePath;
    result.m_temporaryInfo.m_cacheProjectPath  = *tempProjectRoot;
    return result;
}

/// @brief 当前是否打开了临时项目。
/// @return 当前项目是临时项目时返回 true。
/// @note 读取项目状态位，不检测文件系统只读权限；编辑入口仍需按业务规则拦截。
bool ProjectController::isCurrentProjectTemporary() const
{
    return m_currentProject && m_currentProject->m_isTemporaryProject;
}

/// @brief 读取已发布的展览身份，供 UI 控制讨论入口。
/// @return 展览帖子编号，其他项目为零。
/// @warning 每帧只读单一标量，不借此读取当前项目对象。
std::int64_t ProjectController::currentGalleryPostId() const
{
    return m_currentGalleryPostId.load(std::memory_order_relaxed);
}

/// @brief 获取当前临时项目信息。
/// @return 当前临时项目源文件与缓存路径；非临时项目时返回默认值。
/// @note 返回值按值复制路径，不延长当前项目生命周期，也不保留临时目录的所有权。
/// 非临时状态返回默认结果，调用方先检查标志再使用缓存路径。
ProjectController::TemporaryProjectInfo
ProjectController::currentTemporaryProjectInfo() const
{
    TemporaryProjectInfo info;
    // 快照反映查询时状态，转为正式项目不会自动更新已经返回的副本。
    if ( !m_currentProject || !m_currentProject->m_isTemporaryProject ) {
        return info;
    }

    info.m_galleryPostId     = currentGalleryPostId();
    info.m_isTemporary       = true;
    info.m_sourcePackagePath = m_currentProject->m_temporarySourcePackagePath;
    info.m_cacheProjectPath  = m_currentProject->m_projectRoot;
    return info;
}

/// @brief 将当前临时项目复制保存到正式目录，并原地转为正式项目。
/// @param destinationPath 用户选择的保存目录。
/// @return 保存结果。
/// @details 非空目标目录会选用新子目录，结果路径可能不同于用户选择的父目录。
/// 复制或配置写入失败时保持当前临时项目不变，但目标上可能已留下部分文件。
/// @note 不重新解压源谱包，而是复制当前缓存，因此保留缓存中已有的项目配置。
/// @warning 完整目录复制和配置写入均为同步操作，只用于显式另存为流程。
/// @pre 项目状态在复制与接管期间稳定，上层负责暂停会改变待保存内容的操作。
ProjectController::SaveTemporaryProjectResult
ProjectController::saveTemporaryProjectTo(
    const std::filesystem::path& destinationPath)
{
    SaveTemporaryProjectResult result;
    // 非临时项目不走这一整目录复制入口，普通保存使用配置保存流程。
    if ( !m_currentProject || !m_currentProject->m_isTemporaryProject ) {
        result.m_errorMessage = "当前没有临时项目";
        return result;
    }

    if ( currentGalleryPostId() > 0 ) {
        result.m_errorMessage = "不能将展览会话另存为可编辑项目";
        return result;
    }
    const auto saveRoot =
        resolveTemporaryProjectSaveRoot(destinationPath, *m_currentProject);
    // 使用解析后的实际目录作为后续所有写入基准，不能再用用户选择的父目录。
    if ( saveRoot.empty() ) {
        // 目标选择失败时尚未复制文件，当前缓存与项目根保持原位置。
        result.m_errorMessage = "保存目录不可用";
        return result;
    }

    // 转正也会复制内部配置文件。正在写入的旧配置先完成，已排队但未写入
    // 的内容由下面的完整新快照取代。
    // 同一锁串行化源目录复制与监视保存，随后新目录仍由独立候选工程写入。
    const auto& order = m_state->m_directorySaveOrder;
    order->m_latest.fetch_add(1, std::memory_order_relaxed);
    std::unique_lock diskLock(order->m_diskMutex);
    std::string      errorMessage;
    if ( !copyDirectoryContents(
             m_currentProject->m_projectRoot, saveRoot, errorMessage) ) {
        result.m_errorMessage = errorMessage;
        return result;
    }

    // 先修改副本并写入正式目录，失败时当前项目仍保持临时状态和原缓存根。
    Project savedProject = *m_currentProject;
    // 清除临时标记只作用于候选，失败时不能提前把当前缓存暴露成可编辑正式项目。
    savedProject.m_isTemporaryProject = false;
    savedProject.m_temporarySourcePackagePath.clear();
    // 正式项目不再依赖原谱包位置，之后源谱包移动不应改变已保存项目身份。
    savedProject.m_projectRoot = saveRoot;
    // 配置必须按新根保存，不能复制完成后仍把清单写回临时缓存目录。
    if ( !m_state->m_projectStorage.save(
             savedProject, saveRoot, errorMessage) ||
         !m_state->m_projectStorage.removeLegacyProjectFile(saveRoot,
                                                            errorMessage) ) {
        // 新配置成功但旧格式清理失败也返回失败；目标副本并不因此自动删除。
        result.m_errorMessage = errorMessage;
        return result;
    }

    // 原地更新保留 Project
    // 对象地址；监听根与最近项目记录在持久化成功后一起切换。
    // 锁只约束文件副本和配置分片，后续身份更新、目录监听和设置更新不得占用它。
    diskLock.unlock();
    *m_currentProject = savedProject;
    // 另存转正会更换资源解析根，旧向导的写请求不能落到正式工程。
    ++m_projectGeneration;
    publishUiSnapshot();
    // Project
    // 地址不变不代表其内部容器元素地址不变，观察资源的调用方需要重新取得。
    m_projectDirectoryWatcher.start(saveRoot);
    // 从此监听正式目录，旧缓存的文件变化不应继续驱动当前项目同步。
    Config::AppConfig::instance().addRecentProject(
        Config::pathToUtf8(saveRoot));

    result.m_success          = true;
    result.m_savedProjectPath = saveRoot;
    // 调用方用实际返回目录更新会话路径，而非最初选中的非空父目录。
    // 返回正式根目录，原缓存不在此删除，不能把成功理解成缓存已自动回收。
    return result;
}

/// @brief 关闭当前项目并停止项目目录监听。
/// @return 被关闭项目的信息。
/// @details
/// 返回结果接管项目所有权；控制器不再提供该项目，但调用方仍可读取它完成清理。
/// @note 不隐式保存、不删除临时缓存，相关动作由上层关闭流程决定。
/// 没有当前项目时返回未关闭结果，不重复发布 ProjectClosedEvent。
/// @warning 停止目录监听可能等待后台任务退出，仅用于低频关闭阶段。
ProjectController::CloseProjectResult ProjectController::closeProject()
{
    /// @brief 本次关闭项目的返回结果。
    CloseProjectResult    result;
    std::filesystem::path projectPath;
    {
        // 只串行化所有权转移，不持锁停止监听或派发关闭事件。
        std::lock_guard lock(EditorEngine::instance().getSessionMutex());
        if ( !m_currentProject ) return result;
        result.m_projectTitle = m_currentProject->m_metadata.m_title;
        projectPath           = m_currentProject->m_projectRoot;
        // 迟到的保存结果失去当前工程身份。常规关闭前已显式保存最终状态。
        m_state->m_directorySaveOrder->m_latest.fetch_add(
            1, std::memory_order_relaxed);
        // 所有权转移时仅让待写序号失效，不等待后台目录枚举返回。
        // 保存清理归逻辑收尾路径，而纯关闭接口不重新生成旧工程的磁盘快照。
        // 结果消费还会核对工程版本，因此同根重开也不会接管关闭前的资源列表。
        result.m_project = std::move(m_currentProject);
        // 返回值持有目录直至引擎卸载项目音频，避免 Windows 仍占用临时文件。
        result.m_gallery = std::move(m_state->m_activeGallery);
        m_currentGalleryPostId.store(0, std::memory_order_relaxed);
        publishUiSnapshot();
    }
    // unique_ptr 转移不拷贝项目资源，返回结果成为后续释放项目的所有者。
    result.m_closed = true;
    // 先从控制器脱离再通知外部，关闭事件处理者查询 currentProject 将得到空值。
    m_projectDirectoryWatcher.stop();

    /// @brief 项目关闭完成后向 UI 和其它监听者发布的生命周期事件。
    Event::ProjectClosedEvent closedEvent;
    closedEvent.m_projectTitle = result.m_projectTitle;
    closedEvent.m_projectPath  = projectPath;
    Event::EventBus::instance().publish(closedEvent);
    // 事件只携带身份信息，项目所有权仍由返回结果持有，不通过总线转移。

    return result;
}

/// @brief 停止项目目录监听。
/// @note 只停止变更来源，不关闭当前项目，也不触发资源列表重建。
/// @warning 用于项目切换和退出等低频路径，不用作每帧状态探测。
void ProjectController::stopDirectoryWatcher()
{
    m_projectDirectoryWatcher.stop();
}

/// @brief 消费项目目录监听器捕获到的变更标记。
/// @return 有待处理目录变更时返回 true。
/// @note 返回聚合标记而非变更文件清单，调用方自行安排低频扫描。
/// 消费只取得本次待处理状态，不代表目录已扫描或资源列表已更新。
bool ProjectController::consumeDirectoryChangePending()
{
    if ( !m_projectDirectoryWatcher.consumeChangePending() ) return false;
    // 路径状态即使在资源表没有增删时也需要失效，例如外部替换背景。
    ++m_directoryRevision;
    return true;
}

/// @brief 读取逻辑线程已接收的目录通知代次，无需等待目录扫描。
std::uint64_t ProjectController::directoryRevision() const
{
    return m_directoryRevision;
}

/// @brief 创建谱面文件并登记到当前项目。
/// @param cmd 新建谱面命令。
/// @return 新建谱面的处理结果。
/// @note 控制器仅选择当前项目上下文；创建文件和资源登记由命令服务负责。
/// @pre 上层已检查临时只读及编辑权限；本转发入口只检查当前项目存在性。
CreateBeatmapResult ProjectController::createBeatmap(
    const CmdCreateBeatmap& cmd)
{
    if ( !m_currentProject ) {
        XERROR("Cannot create beatmap: No project opened.");
        return {};
    }
    return m_state->m_projectCommandService.createBeatmap(*m_currentProject,
                                                          cmd);
}

/// @brief 导入音频文件并登记到当前项目。
/// @param cmd 导入音频命令。
/// @return 导入音频的处理结果。
/// @note 返回命令服务的副作用请求供调用方接入音频系统，此处不直接操作播放器。
/// @note 导入返回不自动保存项目配置，列表变更后的持久化由上层协调。
/// @pre 音轨类型与源路径来自已确认命令，导入权限和临时只读限制由上层检查。
ImportAudioResult ProjectController::importAudio(const CmdImportAudio& cmd)
{
    if ( !m_currentProject ) {
        XERROR("Cannot import audio: No project opened.");
        return {};
    }
    return m_state->m_projectCommandService.importAudio(*m_currentProject, cmd);
}

/// @brief 将单个谱面文件同步到当前项目谱面列表。
/// @param mapPath 需要同步的谱面文件路径。
/// @return 当前项目是否发生变化。
/// @note 不切换项目；没有当前项目时返回默认未变化结果，不按文件路径自动开项目。
/// 变化可能只来自排除项撤销，不必然表示新增了谱面入口。
ProjectMutationResult ProjectController::syncProjectWithFile(
    const std::filesystem::path& mapPath)
{
    if ( !m_currentProject ) return {};
    return m_state->m_projectCommandService.syncProjectWithFile(
        *m_currentProject, mapPath);
}

/// @brief 更新当前项目内谱面条目的文件路径关联。
/// @param oldPath 旧谱面路径。
/// @param newPath 新谱面路径。
/// @return 当前项目是否发生变化。
/// @pre 实际文件移动由上层完成，此入口只更新已有项目的路径关联。
/// 结果不代表打开会话的文件路径也已同步，需由会话层继续协调。
ProjectMutationResult ProjectController::updateBeatmapFilePath(
    const std::filesystem::path& oldPath, const std::filesystem::path& newPath)
{
    if ( !m_currentProject ) return {};
    return m_state->m_projectCommandService.updateBeatmapFilePath(
        *m_currentProject, oldPath, newPath);
}

/// @brief 更新当前项目的音频资源类型。
/// @param cmd 更新音频资源命令。
/// @param openBeatmapReferences 已同步的打开会话内存谱面引用。
/// @return 更新音频资源的处理结果。
/// @note 转交调用方提供的引用快照，不在控制器里遍历会话获取另一份状态。
/// @note 返回的加载或卸载请求仍需调用方执行，类型更新不代表引擎状态已同步。
/// @pre 引用快照应覆盖未保存会话，空快照并不表示磁盘之外没有任何资源依赖。
/// 同类型请求可能仍返回音效登记信息，不能仅凭类型相同忽略处理结果。
UpdateAudioResourceResult ProjectController::updateAudioResource(
    const CmdUpdateAudioResource&             cmd,
    const std::vector<BeatmapAudioReference>& openBeatmapReferences)
{
    if ( !m_currentProject ) return {};
    return m_state->m_projectCommandService.updateAudioResource(
        *m_currentProject, cmd, openBeatmapReferences);
}

/// @brief 从当前项目中删除音频资源。
/// @param cmd 删除音频资源命令。
/// @param openBeatmapReferences 已同步的打开会话内存谱面引用。
/// @return 删除音频资源的处理结果。
/// @note 内存引用快照与磁盘处理均交给命令服务，控制器不自行判断删除是否可行。
/// @pre 上层负责源文件删除确认，调用方不能将此转发视为只读引用检查。
/// 返回未移除时应继续查看阻止谱面列表及错误信息，不能仅靠一个布尔值选择提示。
/// 成功移除也不代表项目配置已保存，持久化与音频卸载仍是后续步骤。
RemoveAudioResourceResult ProjectController::removeAudioResource(
    const CmdRemoveAudioResource&             cmd,
    const std::vector<BeatmapAudioReference>& openBeatmapReferences)
{
    if ( !m_currentProject ) return {};
    return m_state->m_projectCommandService.removeAudioResource(
        *m_currentProject, cmd, openBeatmapReferences);
}

/// @brief 从当前项目谱面列表中删除谱面。
/// @note 只移除项目入口，不在这里关闭会话或删除谱面文件。
/// 排除列表也属于项目状态，入口已不存在时仍可能报告配置变化。
/// @param cmd 删除谱面命令。
/// @return 当前项目是否发生变化。
ProjectMutationResult ProjectController::removeBeatmap(
    const CmdRemoveBeatmap& cmd)
{
    if ( !m_currentProject ) return {};
    return m_state->m_projectCommandService.removeBeatmap(*m_currentProject,
                                                          cmd);
}

}  // namespace MMM::Logic
