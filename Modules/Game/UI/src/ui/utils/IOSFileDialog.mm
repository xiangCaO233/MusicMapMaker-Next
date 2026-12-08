#include "ui/utils/NativeFileDialog.h"

#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <SDL3/SDL.h>
#include <filesystem>
#include <utility>

/// @file IOSFileDialog.mm
/// @brief iOS 文档授权、沙盒副本与系统导出的 UIKit 边界。
/// @details 导入事务由 SDL 主线程发起，文件提供器的读写不在该线程上运行。
/// 目录授权使用一次完整复制，编辑器后续不依赖外部安全域是否仍有效。
/// 打开单文件时只复制所选文件。依赖其他同目录文件的谱面可通过项目目录导入。
/// 工作副本位于应用沙盒，后台操作取消或失败不会删改原文档。
/// 导出先由现有格式 writer 完整写入沙盒目标，才允许 Files 从该文件复制。
/// 调度与结果交付走不同的事件阶段，避免 UIKit 模态栈中重入 ImGui。
/// 文件授权和界面展示仅存在于 iOS 翻译单元，公共接口只接收 UTF-8 路径。
/// 平台窗口指针保持借用关系，主窗口解绑后不再创建新的文件面板。
/// 选择器只处理用户显式打开和导出，正常项目保存不离开应用沙盒。
/// @warning 文件复制可能等待 iCloud 或第三方提供器，帧循环只消费完成结果。

/// @brief 把 UIKit 的异步目录或文件选择转换成编辑器的本地路径。
/// @details 委托由模块持有，因为选择器不会负责维持它的寿命。
/// 每个选择器只产生一个结果，后台复制完成后才交给当前 UI 帧。
@interface MMMDocumentPickerDelegate : NSObject <UIDocumentPickerDelegate>
@end

namespace {
using MMM::UI::NativeFileDialog::DialogCompletion;

/// @brief 回调和结果均限 UIKit 主线程访问；由常规 UI 帧交付业务回调。
/// @brief 应用级回调只在主线程写入，复制线程不借用其捕获的业务对象。
DialogCompletion pendingCompletion;
/// @brief 结果路径来自应用私有目录，生命周期独立于外部授权。
std::string selectedPath;
/// @brief 取消、复制失败和成功分别传回 NFD 兼容状态。
nfdresult_t selectionResult = NFD_ERROR;
/// @brief 空闲帧只读此标志，避免创建临时字符串或等待提供器线程。
bool selectionReady = false;
/// @brief ARC 保留委托直至 UI 消费结果，包括后台复制阶段。
MMMDocumentPickerDelegate *activeDelegate;

/// @brief 只在主窗口生命周期内读取借用句柄，UIKit 原生窗口仍由 SDL 持有。
SDL_Window *documentWindow;
/// @brief 本次启动创建的导出父目录，用于识别应交给 Files 的显式导出。
std::filesystem::path exportRoot;

/// @brief 从当前 SDL 窗口取得 UIKit 的展示控制器，兼容不同场景启动方式。
/// @return 窗口还未绑定或已销毁时返回 nil。
/// @note 绑定发生在编辑器界面初始化，启动同步窗口不会打开项目选择器。
UIViewController *documentPresenter() {
    if (!documentWindow)
        return nil;
    // SDL 属性提供真实 UIWindow，避免从其他场景误取一个同包名窗口。
    const auto properties = SDL_GetWindowProperties(documentWindow);
    auto *window = (__bridge UIWindow *)SDL_GetPointerProperty(
        properties, SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, nullptr);
    // 模态栈由 UIKit 管理，选择器挂在当前展示的视图之上。
    UIViewController *controller = window.rootViewController;
    while (controller.presentedViewController)
        controller = controller.presentedViewController;
    return controller;
}

/// @brief 将系统选择结果写入一次性槽，UIKit 回调不重入 ImGui 更新。
/// @param result 原始选择或沙盒复制的最终状态。
/// @param path 已完成复制的 UTF-8 路径；失败和取消使用空路径。
/// @details 结果与就绪标志同属主线程，发布后可以在下一帧直接搬移。
void finishSelection(nfdresult_t result, std::string path = {}) {
    selectionResult = result;
    selectedPath = std::move(path);
    selectionReady = true;
}

/// @brief 每次导入和导出使用独立目录，避免同名项目彼此覆盖。
/// @param category Documents 下固定的工作副本类别。
/// @return 可写目录 URL，创建失败时为空。
/// @details 工作路径放在持久 Documents 下，重开项目或重启后仍可访问。
/// 导出的留存正本也能通过 iOS Files 查看，外部复制取消不影响内部文件。
NSURL *newDocumentDirectory(NSString *category) {
    NSFileManager *manager = NSFileManager.defaultManager;
    NSURL *documents = [manager URLsForDirectory:NSDocumentDirectory
                                       inDomains:NSUserDomainMask]
                           .firstObject;
    NSURL *directory = [[documents URLByAppendingPathComponent:category
                                                   isDirectory:YES]
        URLByAppendingPathComponent:NSUUID.UUID.UUIDString
                        isDirectory:YES];
    // 目录创建失败不得交付不可写路径，工作副本不依赖系统临时目录寿命。
    if (![manager createDirectoryAtURL:directory
            withIntermediateDirectories:YES
                             attributes:nil
                                  error:nullptr])
        return nil;
    return directory;
}
} // namespace

@implementation MMMDocumentPickerDelegate

/// @brief 将外部授权文档复制到应用工作区，文件提供器 I/O 在后台完成。
/// @param controller 发出结果的 UIKit 选择器。
/// @param urls 系统授权的文件或目录。首版只接受一个入口。
/// @details 完整目录按原层级快照，项目、谱面和音频的相对引用保持有效。
/// @warning 委托在主线程进入。跨线程只传递拥有的 URL 值，不传编辑器 UI 状态。
- (void)documentPicker:(UIDocumentPickerViewController *)controller
    didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    (void)controller;
    NSURL *source = urls.firstObject;
    if (!source) {
        finishSelection(NFD_CANCEL);
        return;
    }
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      // 授权覆盖完整复制操作；即使 Files 提供本地副本，普通文件 URL 仍可读取。
      // 安全域必须在真正读取的线程上覆盖整个操作，提供器可能按需下载文件。
      const BOOL scoped = [source startAccessingSecurityScopedResource];
      NSURL *directory = newDocumentDirectory(@"Imports");
      NSURL *target =
          [directory URLByAppendingPathComponent:source.lastPathComponent];
      NSFileCoordinator *coordinator =
          [[NSFileCoordinator alloc] initWithFilePresenter:nil];
      __block BOOL copied = NO;
      // 协调读取保证 Files 仍在写入或移动数据时得到一致副本。
      if (target) {
          [coordinator coordinateReadingItemAtURL:source
                                          options:0
                                            error:nullptr
                                       byAccessor:^(NSURL *readableURL) {
                                         copied = [NSFileManager.defaultManager
                                             copyItemAtURL:readableURL
                                                     toURL:target
                                                     error:nullptr];
                                       }];
      }
      if (scoped)
          [source stopAccessingSecurityScopedResource];
      // 只清理本次创建的空目录或残留副本，从不触碰来源目录。
      if (!copied && directory)
          [NSFileManager.defaultManager removeItemAtURL:directory error:nullptr];
      dispatch_async(dispatch_get_main_queue(), ^{
        // C++ 编辑流程只接收仍有效的沙盒路径，原始文件的授权已释放。
        finishSelection(copied ? NFD_OKAY : NFD_ERROR,
                        copied ? target.fileSystemRepresentation : "");
      });
    });
}

/// @brief 用户取消仍走常规结果槽，确保后续选择可以重新打开。
- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)controller {
    (void)controller;
    finishSelection(NFD_CANCEL);
}
@end

namespace MMM::UI::NativeFileDialog {
/// @brief 随现有窗口绑定接口更新 SDL 借用句柄。
void bindIOSDocumentWindow(Graphic::PlatformWindowHandle *window) {
    documentWindow = window;
}

/// @brief 由现有打开文件和选择项目目录入口调度 UIKit 授权。
/// @param folder 选择目录时保留项目的所有兄弟资源。
/// @param completion 成功、取消或失败均只在主线程交付。
/// @details 控制器与文件授权的寿命覆盖异步操作。拒绝重叠请求可避免复用错误的回调。
void beginIOSDocumentSelection(bool folder, DialogCompletion completion) {
    if (pendingCompletion) {
        completion(NFD_ERROR, {});
        return;
    }
    // 回调先登记再请求 UIKit，失败也走同一个结果消费入口。
    pendingCompletion = std::move(completion);
    // 在下一轮 UIKit 事件展示，避免在处理 SDL 或 ImGui 控件的调用栈中切换视图。
    dispatch_async(dispatch_get_main_queue(), ^{
      UIViewController *presenter = documentPresenter();
      if (!presenter) {
          finishSelection(NFD_ERROR);
          return;
      }
      UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc]
          initForOpeningContentTypes:@[ folder ? UTTypeFolder : UTTypeData ]
                              asCopy:NO];
      activeDelegate = [[MMMDocumentPickerDelegate alloc] init];
      picker.delegate = activeDelegate;
      [presenter presentViewController:picker animated:YES completion:nil];
    });
}

/// @brief 从应用的 Documents/Exports 下分配路径，系统文件界面可直接访问生成件。
/// @param name 已由业务根据谱面格式推导的建议文件名。
/// @param completion 将沙盒中的新目的地交给现有 writer。
/// @details 调用后立即返回编辑器。只有收到保存成功结果，系统界面才可能导出这个路径。
void beginIOSDocumentExport(const char *name, DialogCompletion completion) {
    // 文件名来自应用的建议值。仅使用末级名称，防止绝对路径改变目标目录。
    NSString *filename =
        name ? [[NSString stringWithUTF8String:name] lastPathComponent] : nil;
    if (!filename.length || [filename isEqualToString:@"."] ||
        [filename isEqualToString:@".."]) {
        completion(NFD_ERROR, {});
        return;
    }
    NSURL *directory = newDocumentDirectory(@"Exports");
    NSURL *target = [directory URLByAppendingPathComponent:filename];
    if (directory) {
        // 只记忆自己的导出目录。普通原位保存及自动备份不触发外部选择器。
        exportRoot =
            directory.URLByDeletingLastPathComponent.fileSystemRepresentation;
    }
    completion(target ? NFD_OKAY : NFD_ERROR,
               target ? target.fileSystemRepresentation : "");
}

/// @brief 从系统文件界面复制完整导出件，取消后沙盒原件仍可用。
/// @param path 已关闭、完整写入的 UTF-8 文件路径。
/// @return 请求已进入 UIKit 主线程队列时返回 true。
/// @note 返回值只确认展示请求，实际保存位置由用户在系统界面决定。
bool presentIOSExport(const std::filesystem::path &path) {
    NSURL *url = [NSURL fileURLWithFileSystemRepresentation:path.c_str()
                                                isDirectory:NO
                                              relativeToURL:nil];
    if (!url || !documentWindow)
        return false;
    // 在下一轮 UIKit 调度打开导出页，避免悬浮反馈窗口中重入平台事件。
    dispatch_async(dispatch_get_main_queue(), ^{
      if (UIViewController *presenter = documentPresenter()) {
          auto *picker =
              [[UIDocumentPickerViewController alloc] initForExportingURLs:@[ url ]
                                                                    asCopy:YES];
          [presenter presentViewController:picker animated:YES completion:nil];
      }
    });
    return true;
}

/// @brief 仅把成功写到本次应用导出目录的结果交给 Files。
/// @warning 只在收到显式写入结果时调用，路径判断不访问文件系统。
void presentIOSExportResult(const std::filesystem::path &path) {
    if (!exportRoot.empty() && path.parent_path().parent_path() == exportRoot)
        (void)presentIOSExport(path);
}

/// @brief 消费已完成结果后释放委托，允许回调发起下一次文件操作。
/// @warning 每帧主线程调用。空闲时只读标志，复制和文件系统访问均在请求路径。
void pollIOSDocumentSelection() {
    if (!selectionReady)
        return;
    selectionReady = false;
    // UI 业务回调可能立即发出下一个请求，因此先解除旧事务的所有权。
    activeDelegate = nil;
    auto completion = std::exchange(pendingCompletion, {});
    auto path = std::exchange(selectedPath, {});
    completion(selectionResult, path);
}
} // namespace MMM::UI::NativeFileDialog
