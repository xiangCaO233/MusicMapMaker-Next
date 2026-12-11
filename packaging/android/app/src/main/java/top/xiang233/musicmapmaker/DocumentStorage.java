package top.xiang233.musicmapmaker;

import android.app.Activity;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.provider.DocumentsContract;
import android.provider.OpenableColumns;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.security.MessageDigest;
import java.util.HashSet;
import java.util.Iterator;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicReference;
import java.util.concurrent.locks.ReentrantLock;
import org.json.JSONException;
import org.json.JSONObject;

/**
 * SAF 授权与应用私有工作副本之间的边界，不向 C++ 伪装 content URI 为磁盘路径。
 * 系统选择器在 UI 线程启动，资源复制在串行文件线程完成，SDL 主线程不等待授权。
 * URI、授权与内容基线持久化到本包 files/documents，配置升级后仍可定位原文档。
 * 保存仅发布指定文件，不遍历或删除用户授权树中的其他内容。
 */
final class DocumentStorage {
    /** 独立请求码不会抢占 SDL 已有的 Activity 返回处理。 */
    static final int REQUEST = 7341;
    /** ZIP 只读导入请求，供旧版启动资源流程复用。 */
    private static final int ASSET_PACKAGE = 3;
    /** MSK 只读导入请求，保持和 C++ 文档选择器请求号一致。 */
    private static final int SKIN_PACKAGE = 4;
    /** 谱包只读预览请求，与原生 PROJECT_PACKAGE 请求号一致。 */
    private static final int PROJECT_PACKAGE = 5;
    /** 项目分片目录名与 ProjectStorage 保持一致，不能匹配根目录下的 .mmm 谱面文件。 */
    private static final String PROJECT_METADATA_DIRECTORY = ".mmm";
    /** Activity 只用于系统选择器与 ContentResolver，不跨应用申请存储路径。 */
    private final Activity activity;
    /** 工作副本和映射都属于本应用私有目录，不需要共享存储权限。 */
    private final File root;
    /** 映射文件最后原子替换，避免进程中断留下半个 JSON。 */
    private final File index;
    /** 文件操作单线程调度，避免选择导入与保存同时更新映射。 */
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    /** 只发布一次结果，原生侧非阻塞取走；不使用固定时间轮询等待。 */
    private final AtomicReference<String> result = new AtomicReference<>();
    /** 只由 UI 线程读写的在途标记，一个系统选择器对应一个回调。 */
    private boolean pending;
    /** 当前选择类型：0 打开单文件、1 创建保存目标、2 授权工程目录。 */
    private int kind;
    /** 映射由 fileGate 保护，UI 帧不读取或等待文件操作。 */
    private JSONObject mounts;
    /** 文件操作门闩只允许工作线程等待，原生保存使用 tryLock 立即返回忙状态。 */
    private final ReentrantLock fileGate = new ReentrantLock();
    /** 发布后不再修改的展示快照；并发映射负责文件线程到 SDL 线程的可见性。 */
    private final ConcurrentHashMap<String, Presentation> presentations = new ConcurrentHashMap<>();
    /** 仅由 SDL 查询线程写入，最近项目可同时准备多个根而不重复排队。 */
    private final Set<String> presentationRequests = new HashSet<>();

    /** 原始请求身份与结果一起发布，切换项目时不能误用上一个根的名称。 */
    private static final class Presentation {
        /** 不作规范化的查询身份，只用于与 SDL 本次请求配对。 */
        final String path;
        /** 两个 NUL 分隔的 UTF-8 字段；发布后只读，不跨线程修改数组。 */
        final byte[] value;
        /** 创建独立快照，不借用工作线程正在写入的 JSON 对象。 */
        Presentation(String path, String name, String location) {
            this.path = path;
            value = (name + '\0' + location).getBytes(StandardCharsets.UTF_8);
        }
    }

    /**
     * @brief SDL 线程非阻塞查询显示信息，同一路径最多挂起一个准备任务。
     * @return null 表示后台未完成；空字段表示普通文件系统路径。
     * @warning 这里不读文件、不查 provider，也不等待 fileGate。
     */
    byte[] presentation(String path) {
        Presentation ready = presentations.get(path);
        if (ready != null) return ready.value;
        if (presentationRequests.add(path)) {
            worker.execute(() -> preparePresentation(path));
        }
        return null;
    }

    /**
     * @brief 只在文件工作线程解析授权映射，兼容升级前没有展示字段的索引。
     * @details 仅补充本包索引，不重命名、复制或修改用户工程及其工作副本。
     * @warning provider 查询可能慢，不能移到 SDL 或 Java UI 线程。
     */
    private void preparePresentation(String path) {
        fileGate.lock();
        try {
            load();
            String canonical = new File(path).getCanonicalPath();
            for (Iterator<String> keys = mounts.keys(); keys.hasNext();) {
                JSONObject mount = mounts.getJSONObject(keys.next());
                if (!mount.optBoolean("tree")) continue;
                String local = mount.getString("path");
                if (!canonical.equals(local) && !canonical.startsWith(local + "/")) continue;
                Uri tree = Uri.parse(mount.getString("source"));
                String name = mount.optString("displayName");
                String location = mount.optString("displayLocation");
                if (name.isEmpty()) {
                    Uri document = DocumentsContract.buildDocumentUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree));
                    name = nameOf(document);
                    location = name;
                    // 仅对本机存储提供器解释其逻辑位置供展示，绝不拿它进行磁盘访问。
                    if ("com.android.externalstorage.documents".equals(tree.getAuthority())) {
                        String id = DocumentsContract.getTreeDocumentId(tree);
                        int colon = id.indexOf(':');
                        if (colon >= 0 && colon + 1 < id.length())
                            location = (id.startsWith("primary:") ? "" : id.substring(0, colon) + "/") + id.substring(colon + 1);
                    }
                    mount.put("displayName", name).put("displayLocation", location);
                    persist();
                }
                // 在授权树内部另选子目录时保留相对层级，不显示私有根的哈希。
                if (!canonical.equals(local)) {
                    String relative = canonical.substring(local.length() + 1);
                    name = new File(canonical).getName();
                    location += "/" + relative;
                }
                presentations.put(path, new Presentation(path, name, location));
                return;
            }
            presentations.put(path, new Presentation(path, "", ""));
        } catch (Exception error) {
            // 展示失败不改变工程存取；私有副本仍保留，避免权限变化丢失编辑内容。
            presentations.put(path, new Presentation(path, "所选项目", "系统授权目录"));
        } finally { fileGate.unlock(); }
    }

    /**
     * @brief 建立目录身份，磁盘读取延迟到实际用户操作的工作线程。
     * @param activity 已 attach 的当前 Activity，不能在其构造阶段访问内部路径。
     * @details 只记录私有目录身份，首次磁盘读取由 load 在文档操作中完成。
     * @warning 对象与当前 Activity 同生命周期，不获取其他应用窗口或目录。
     */
    DocumentStorage(Activity activity) {
        this.activity = activity;
        root = new File(activity.getFilesDir(), "documents");
        index = new File(root, "mounts.json");
    }

    /**
     * @brief 由 Activity 的 UI 线程发起选择，不在此等待系统返回或读取工程文件。
     * @param requestKind 单文件打开、创建目标、目录树授权或启动资源导入。
     * @param name 保存时的建议文件名，不携带目录或未经授权的磁盘位置。
     * @details 最终写权限仍以返回 flags 为准，不能用请求 flags 假定可写。
     */
    void begin(int requestKind, String name) {
        if (pending) { result.set("ERROR\n另一个文档选择尚未结束"); return; }
        pending = true;
        kind = requestKind;
        Intent intent = new Intent(requestKind == 2 ? Intent.ACTION_OPEN_DOCUMENT_TREE
                : requestKind == 1 ? Intent.ACTION_CREATE_DOCUMENT : Intent.ACTION_OPEN_DOCUMENT);
        intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        // 资源包只读一次，授权和内容都不写入工程工作副本索引。
        if (requestKind != ASSET_PACKAGE && requestKind != SKIN_PACKAGE && requestKind != PROJECT_PACKAGE)
            intent.addFlags(Intent.FLAG_GRANT_WRITE_URI_PERMISSION | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
        if (requestKind != 2) {
            // MMM 等自有扩展名未必有系统 MIME 类型，不能被错误过滤为不可选。
            intent.addCategory(Intent.CATEGORY_OPENABLE);
            intent.setType("*/*");
            // MSK 没有统一的 MIME 注册，由返回的文件名和包内容共同校验。
            if (requestKind == ASSET_PACKAGE)
                intent.putExtra(Intent.EXTRA_MIME_TYPES,
                        new String[] {"application/zip", "application/x-zip-compressed", "application/octet-stream"});
            if (requestKind == 1) intent.putExtra(Intent.EXTRA_TITLE, name);
        }
        try { activity.startActivityForResult(intent, REQUEST); }
        catch (RuntimeException error) { complete("ERROR\n" + error.getMessage()); }
    }

    /**
     * @brief 只处理本类请求码，取消与权限错误分别返回原生端。
     * @param requestCode 系统返回的请求码，不属于本服务的交回 SDL。
     * @return 当前返回是否已消费；取消不创建工作副本或改变活动工程。
     * @warning 资源复制调度到文件线程，Java UI 线程不得等待 provider 网络读取。
     */
    boolean accept(int requestCode, int status, Intent data) {
        if (requestCode != REQUEST) return false;
        if (status != Activity.RESULT_OK || data == null || data.getData() == null) {
            complete("CANCEL\n");
            return true;
        }
        Uri uri = data.getData();
        int flags = data.getFlags() & (Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
        int selectedKind = kind;
        if (selectedKind == ASSET_PACKAGE || selectedKind == SKIN_PACKAGE || selectedKind == PROJECT_PACKAGE) {
            // 每次读取源归档最新内容，不从持久授权索引复用旧工程副本。
            worker.execute(() -> {
                try { complete("OK\n" + copyReadOnlyPackage(uri, selectedKind)); }
                catch (Exception error) { complete("ERROR\n" + error.getMessage()); }
            });
            return true;
        }
        // 系统授权先持久化，随后才复制资源，避免长工程导入占住 Java UI 线程。
        try { activity.getContentResolver().takePersistableUriPermission(uri, flags); }
        catch (RuntimeException error) { complete("ERROR\n无法持久化文档授权：" + error.getMessage()); return true; }
        worker.execute(() -> {
            try { complete("OK\n" + materialize(uri, selectedKind, flags)); }
            catch (Exception error) { complete("ERROR\n" + error.getMessage()); }
        });
        return true;
    }

    /**
     * @brief 将授权归档流式复制到本次请求独占的缓存文件。
     * @param uri 系统提供的临时只读文档授权。
     * @param requestKind 资源、皮肤或谱面归档选择器的类型。
     * @return 已经完整关闭的文件路径；不持久化该授权或路径。
     * @throws Exception 文件名不合法或提供器无法读取归档。
     * @warning 由文件线程调用；云端提供器可能需要等待内容下载。
     */
    private String copyReadOnlyPackage(Uri uri, int requestKind) throws Exception {
        boolean skinPackage = requestKind == SKIN_PACKAGE;
        // 保留归档类型，避免错误扩展名进入原生服务。内容完整性仍由导入服务校验。
        if (skinPackage && !nameOf(uri).toLowerCase(Locale.ROOT).endsWith(".msk"))
            throw new IOException("所选文件必须使用 .msk 扩展名");
        Path directory = null;
        File temporary;
        if (requestKind == PROJECT_PACKAGE) {
            // 谱包名称用于临时项目标题和另存时的默认名称。独立子目录隔离同名归档。
            String name = nameOf(uri);
            String lower = name.toLowerCase(Locale.ROOT);
            if (!(lower.endsWith(".zip") || lower.endsWith(".mcz")
                    || lower.endsWith(".osz") || lower.endsWith(".mpk")))
                throw new IOException("不支持的谱面包扩展名");
            directory = Files.createTempDirectory(activity.getCacheDir().toPath(), "chart-import-");
            temporary = directory.resolve(name).toFile();
        } else {
            temporary = File.createTempFile(skinPackage ? "skin-import-" : "startup-assets-",
                    skinPackage ? ".msk" : ".zip", activity.getCacheDir());
        }
        boolean copied = false;
        try {
            try (InputStream input = activity.getContentResolver().openInputStream(uri)) {
                if (input == null) throw new IOException("无法读取所选资源包");
                Files.copy(input, temporary.toPath(), StandardCopyOption.REPLACE_EXISTING);
            }
            // 只有流完整关闭后才把路径交给解压任务。
            copied = true;
            return temporary.getAbsolutePath();
        } finally {
            if (!copied) {
                Files.deleteIfExists(temporary.toPath());
                if (directory != null) Files.deleteIfExists(directory);
            }
        }
    }

    /**
     * @brief 原生端只取已经完成的短结果，不复制正在导入的工程数据。
     * @return 标准 UTF-8 的状态与路径；未完成时为 null。
     * @details 原子取走结果避免两个帧重复执行同一次工程打开回调。
     * @warning JNI 调用线程只消费值对象，不访问 worker 正在维护的映射。
     */
    byte[] takeResult() {
        String value = result.getAndSet(null);
        return value == null ? null : value.getBytes(StandardCharsets.UTF_8);
    }

    /**
     * @brief 发布结果后解除 UI 在途状态，下一次选择不会抢占旧结果。
     * @param value 成功、取消或错误的完整载荷。
     * @details Java UI 线程独占 pending，文件线程仅通过投递事件清除此标志。
     * @warning 原生业务回调必须由 SDL UI 帧消费，不从 Java 文件线程直接调用。
     */
    private void complete(String value) {
        result.set(value);
        activity.runOnUiThread(() -> pending = false);
    }

    /**
     * @brief 首次文件操作加载持久索引；损坏时拒绝覆盖授权记录。
     * @details 索引保存本包授权 URI、相对布局与导入内容的摘要。
     * @throws Exception 索引损坏或私有目录不可写时向平台边界报告失败。
     * @warning 只能在文件门闩保护的低频操作中调用，禁止逐帧重读。
     */
    private void load() throws Exception {
        if (mounts != null) return;
        Files.createDirectories(root.toPath());
        mounts = index.isFile() ? new JSONObject(new String(Files.readAllBytes(index.toPath()), StandardCharsets.UTF_8)) : new JSONObject();
    }

    /**
     * @brief 索引是本应用私有元数据，临时文件与替换目标位于相同文件系统。
     * @details 先写临时文件再原子替换，进程中断不会发布半个 JSON。
     * @throws Exception 更新失败时保留工作副本，不伪造已经同步的基线。
     * @warning 映射不是工程资源，不能复制到用户授权目录或源码仓库。
     */
    private void persist() throws Exception {
        File temporary = new File(root, "mounts.json.tmp");
        Files.write(temporary.toPath(), mounts.toString().getBytes(StandardCharsets.UTF_8));
        Files.move(temporary.toPath(), index.toPath(), StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
    }

    /**
     * @brief URI 的摘要只用于稳定目录身份，不能拿它代替文件内容冲突基线。
     * @param bytes URI 的标准 UTF-8 表示，与展示名称无关。
     * @return 固定长度 SHA-256 文本，避免目录名携带 URI 的保留字符。
     * @details 同名不同 URI 不会合并到同一工作副本。
     */
    private static String digest(byte[] bytes) throws Exception {
        byte[] hash = MessageDigest.getInstance("SHA-256").digest(bytes);
        StringBuilder text = new StringBuilder();
        for (byte value : hash) text.append(String.format(java.util.Locale.ROOT, "%02x", value & 255));
        return text.toString();
    }

    /**
     * @brief 文件名必须是单个路径分量，拒绝 provider 给出的越界名称。
     * @param name provider 返回的展示名，必须按不可信输入检查。
     * @return 完整原名；不通过静默改名掩盖资源冲突。
     * @throws IOException 父目录、路径分隔符或空名称不能进入本地复制。
     */
    private static String safeName(String name) throws IOException {
        if (name == null || name.isEmpty() || name.equals(".") || name.equals("..")
                || name.indexOf('/') >= 0 || name.indexOf('\\') >= 0 || name.indexOf('\0') >= 0)
            throw new IOException("文档提供者返回了无效文件名");
        return name;
    }

    /**
     * @brief 标准列适用于本机与云端 provider，不查询不受支持的 _data 真实路径。
     * @param uri 已通过系统选择的授权文档。
     * @return 校验后的单个名称，不返回或推断共享磁盘路径。
     * @warning Cursor 生命周期限制在本次查询，不能借用到后续异步操作。
     */
    private String nameOf(Uri uri) throws Exception {
        try (Cursor cursor = activity.getContentResolver().query(uri, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (cursor == null || !cursor.moveToFirst()) throw new IOException("无法读取文档名称");
            return safeName(cursor.getString(0));
        }
    }

    /**
     * @brief 复制与 SHA 同时流式计算，音频资源不需要整份加载到 Java 内存。
     * @param destination 私有工作根之内的已校验目标。
     * @return 导入字节的摘要，后续写回先与外部内容进行冲突比较。
     * @details 两个流都在失败或成功时关闭，不发布部分内容的成功映射。
     */
    private String copy(Uri uri, File destination) throws Exception {
        Files.createDirectories(destination.getParentFile().toPath());
        MessageDigest hash = MessageDigest.getInstance("SHA-256");
        try (InputStream input = activity.getContentResolver().openInputStream(uri);
             OutputStream output = new FileOutputStream(destination)) {
            if (input == null) throw new IOException("无法读取所选文档");
            byte[] buffer = new byte[65536];
            int count;
            while ((count = input.read(buffer)) != -1) { output.write(buffer, 0, count); hash.update(buffer, 0, count); }
        }
        return hex(hash.digest());
    }

    /**
     * @brief 将摘要字节转成固定长度文本，保存和首次导入共用相同比较表示。
     * @param bytes 完整摘要，不接受文本路径代替内容校验。
     * @return 每字节两位的小写十六进制文本。
     * @details Locale 固定，摘要表示不能随手机语言变化。
     */
    private static String hex(byte[] bytes) {
        StringBuilder text = new StringBuilder();
        for (byte value : bytes) text.append(String.format(java.util.Locale.ROOT, "%02x", value & 255));
        return text.toString();
    }

    /**
     * @brief 只计算正在保存的一个文档，不每帧扫描工程或重新哈希大音频。
     * @param uri 当前已授权的外部保存目标。
     * @return 从 provider 实际读出的内容摘要。
     * @throws Exception 授权撤回、网络或读盘错误必须阻止覆盖成功状态。
     */
    private String hash(Uri uri) throws Exception {
        MessageDigest hash = MessageDigest.getInstance("SHA-256");
        try (InputStream input = activity.getContentResolver().openInputStream(uri)) {
            if (input == null) throw new IOException("无法校验目标文档");
            byte[] buffer = new byte[65536]; int count;
            while ((count = input.read(buffer)) != -1) hash.update(buffer, 0, count);
        }
        return hex(hash.digest());
    }

    /**
     * @brief 授权目录按 provider ID 遍历，路径层级完全保留给现有 C++ 相对资源引用。
     * @param visited 检测重复和循环 ID，不能无限跟随异常 provider 目录结构。
     * @param files 只有复制完成的普通文件才能登记 URI 与摘要。
     * @warning 同级重名条目必须拒绝，不能依据枚举顺序覆盖工程资源。
     */
    private void copyTree(Uri tree, String id, File directory, String relative,
                          JSONObject files, Set<String> visited) throws Exception {
        if (!visited.add(id)) throw new IOException("文档目录包含重复或循环 ID");
        Files.createDirectories(directory.toPath());
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, id);
        String[] columns = {DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME, DocumentsContract.Document.COLUMN_MIME_TYPE};
        try (Cursor cursor = activity.getContentResolver().query(children, columns, null, null, null)) {
            if (cursor == null) throw new IOException("无法列出所选工程目录");
            Set<String> names = new HashSet<>();
            while (cursor.moveToNext()) {
                String childId = cursor.getString(0), name = safeName(cursor.getString(1));
                if (!names.add(name)) throw new IOException("同一目录存在重名文档：" + name);
                File child = new File(directory, name);
                String path = relative.isEmpty() ? name : relative + "/" + name;
                if (DocumentsContract.Document.MIME_TYPE_DIR.equals(cursor.getString(2))) {
                    copyTree(tree, childId, child, path, files, visited);
                } else {
                    Uri document = DocumentsContract.buildDocumentUriUsingTree(tree, childId);
                    files.put(path, new JSONObject().put("uri", document.toString()).put("hash", copy(document, child)));
                }
            }
        }
    }

    /**
     * @brief 仅在提供器完整列出根目录且没有同名条目时确认项目配置目录缺失。
     * @param tree 本次由系统选择器返回的授权目录。
     * @note 云端提供器可能返回仍在加载的游标，或以游标附加字段报告错误。
     * @warning 只在重选已登记的工程时查询一层，不打开任何谱面或媒体文件。
     */
    private boolean projectMetadataAbsent(Uri tree) {
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(
                tree, DocumentsContract.getTreeDocumentId(tree));
        String[] columns = {DocumentsContract.Document.COLUMN_DISPLAY_NAME};
        try (Cursor cursor = activity.getContentResolver().query(children, columns, null, null, null)) {
            if (cursor == null) return false;
            while (cursor.moveToNext()) {
                // 同名普通文件也可能是冲突，不能把后续创建目录视为安全。
                if (PROJECT_METADATA_DIRECTORY.equals(cursor.getString(0))) return false;
            }
            Bundle extras = cursor.getExtras();
            return !extras.getBoolean(DocumentsContract.EXTRA_LOADING)
                    && !extras.containsKey(DocumentsContract.EXTRA_ERROR);
        } catch (RuntimeException error) {
            // 授权撤回或提供器离线时仍可使用本地副本，不能据此重置工作区。
            return false;
        }
    }

    /**
     * @brief 原子替换一个工作区分片，空对象由 ProjectStorage 读取为默认状态。
     * @param destination 私有工程内待重置的分片。
     * @note 分片是加载所需文件，直接删除会连带触发整套工程设置回退。
     */
    private void resetWorkspaceFile(Path destination) throws IOException {
        // 临时文件与工程同属应用私有文件系统，且不占用原生保存使用的 .tmp 路径。
        Path temporary = Files.createTempFile(root.toPath(), "workspace-reset-", ".tmp");
        try {
            Files.write(temporary, "{}\n".getBytes(StandardCharsets.UTF_8));
            Files.move(temporary, destination, StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
        } finally {
            Files.deleteIfExists(temporary);
        }
    }

    /**
     * @brief 外部 .mmm 已删除时，重置缓存的工作区与其外部文档映射。
     * @param tree 本次选中的授权目录，必须对应 mount 已记录的身份。
     * @param directory 既有工作副本，只清空两份工作区分片。
     * @param mount 已登记的工作副本与外部内容基线。
     * @warning 持有 fileGate 的文件工作线程执行，失败时下次仍可重试。
     */
    private void resetDeletedProjectWorkspace(Uri tree, File directory, JSONObject mount) throws Exception {
        JSONObject files = mount.getJSONObject("files");
        String prefix = PROJECT_METADATA_DIRECTORY + "/";
        boolean hadExternalMetadata = false;
        for (Iterator<String> paths = files.keys(); paths.hasNext();) {
            if (paths.next().startsWith(prefix)) {
                hadExternalMetadata = true;
                break;
            }
        }
        // 从未出现在外部的本地工作区可能尚未写回，目录缺失本身不能作为重置依据。
        if (!hadExternalMetadata || !projectMetadataAbsent(tree)) return;

        Path metadata = directory.toPath().resolve(PROJECT_METADATA_DIRECTORY);
        if (Files.isDirectory(metadata)) {
            // 音频工具也有单独的布局分片，两份一起重置，谱面、恢复备份与其它配置继续复用。
            resetWorkspaceFile(metadata.resolve("workspace.json"));
            resetWorkspaceFile(metadata.resolve("project_audio_tool.json"));
        }

        // 删除目录也使原有分片 URI 和哈希失效。下一次保存应创建分片，同时照常校验谱面冲突。
        JSONObject retained = new JSONObject();
        for (Iterator<String> paths = files.keys(); paths.hasNext();) {
            String path = paths.next();
            if (!path.startsWith(prefix)) retained.put(path, files.get(path));
        }
        mount.put("files", retained);
        try {
            persist();
        } catch (Exception error) {
            // 索引写入失败时保留原基线作为重试线索，避免内存与磁盘分别处理不同的外部状态。
            mount.put("files", files);
            throw error;
        }
    }

    /**
     * @brief 生成完整工作副本后才发布映射，失败不会把不完整工程交给 C++。
     * @return 目录或单文件的普通私有路径，URI 始终留在本服务。
     * @details 已存在副本可能含未发布修改，重复选择不自动覆盖其内容。
     * @warning 只有文件线程允许等待门闩，原生保存调用使用立即失败的 tryLock。
     */
    private String materialize(Uri uri, int requestKind, int flags) throws Exception {
        fileGate.lock();
        try {
        load();
        String key = digest(uri.toString().getBytes(StandardCharsets.UTF_8));
        File directory = new File(root, key);
        // 已有副本可能含尚未发布的修改，重复选择不能静默用外部字节覆盖它。
        JSONObject existing = mounts.optJSONObject(key);
        if (existing != null && directory.isDirectory()) {
            if (requestKind == 2 && existing.optBoolean("tree"))
                resetDeletedProjectWorkspace(uri, directory, existing);
            return existing.getString("path");
        }
        JSONObject files = new JSONObject();
        JSONObject mount = new JSONObject().put("source", uri.toString()).put("tree", requestKind == 2)
                .put("writable", (flags & Intent.FLAG_GRANT_WRITE_URI_PERMISSION) != 0).put("files", files);
        Files.createDirectories(directory.toPath());
        String path;
        if (requestKind == 2) {
            copyTree(uri, DocumentsContract.getTreeDocumentId(uri), directory, "", files, new HashSet<>());
            path = directory.getCanonicalPath();
        } else {
            String name = nameOf(uri);
            File target = new File(directory, name);
            // CREATE_DOCUMENT 已创建外部占位文件，但本地先不创建，保留应用的覆盖确认语义。
            String baseline = requestKind == 1 ? hash(uri) : copy(uri, target);
            // 只有 CREATE_DOCUMENT 新建的空目标允许在转换失败后回收，已有输入不能删除。
            mount.put("createdForOutput", requestKind == 1 && baseline.equals(digest(new byte[0])));
            files.put(name, new JSONObject().put("uri", uri.toString()).put("hash", baseline));
            path = target.getCanonicalPath();
        }
        mount.put("path", path);
        mounts.put(key, mount);
        persist();
        return path;
        } finally { fileGate.unlock(); }
    }

    /**
     * @brief 沿授权树寻找或创建目标父目录，不根据 URI 文本拼接假想磁盘路径。
     * @param relative 工作根中的相对文件名，所有分量均重新验证。
     * @return 已授权树内的目标文档 URI。
     * @throws Exception 外部出现未登记同名文件或目录类型冲突时拒绝覆盖。
     */
    private Uri ensureTarget(JSONObject mount, String relative) throws Exception {
        Uri tree = Uri.parse(mount.getString("source"));
        Uri parent = DocumentsContract.buildDocumentUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree));
        String[] parts = relative.split("/");
        for (int i = 0; i < parts.length; ++i) {
            String name = safeName(parts[i]);
            boolean directory = i + 1 < parts.length;
            Uri found = null;
            Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, DocumentsContract.getDocumentId(parent));
            try (Cursor cursor = activity.getContentResolver().query(children,
                    new String[]{DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                            DocumentsContract.Document.COLUMN_MIME_TYPE}, null, null, null)) {
                if (cursor == null) throw new IOException("无法查询保存目标目录");
                while (cursor.moveToNext()) if (name.equals(cursor.getString(1))) {
                    if (directory != DocumentsContract.Document.MIME_TYPE_DIR.equals(cursor.getString(2)))
                        throw new IOException("保存目标的目录类型冲突：" + name);
                    // 未登记的新目标若已存在，不能跳过内容基线直接覆盖其他应用创建的文档。
                    if (!directory) throw new IOException("外部出现同名保存目标，请重新选择：" + name);
                    found = DocumentsContract.buildDocumentUriUsingTree(tree, cursor.getString(0)); break;
                }
            }
            if (found == null) found = DocumentsContract.createDocument(activity.getContentResolver(), parent,
                    directory ? DocumentsContract.Document.MIME_TYPE_DIR : "application/octet-stream", name);
            if (found == null) throw new IOException("无法创建保存目标：" + name);
            parent = found;
        }
        return parent;
    }

    /**
     * @brief 写回指定文档；外部内容已变化时拒绝覆盖，并保留本地修改供用户重试或另存。
     * @param filename writer 已关闭的普通工作副本路径，不是 content URI。
     * @return null 表示平台发布成功，其他诊断必须作为保存失败返回。
     * @warning 只核对指定文件，输出流关闭并读回摘要后才推进持久冲突基线。
     */
    String publish(String filename) {
        // 外部导入可能很长，保存调用不得等待另一工程完整复制。
        if (!fileGate.tryLock()) return "另一个文档操作进行中，本地修改已保留，请重试保存";
        try {
            load();
            File source = new File(filename).getCanonicalFile();
            // /data/user/0 与 /data/data 可能互为别名，两端必须先统一为规范路径。
            File canonicalRoot = root.getCanonicalFile();
            if (!source.toPath().startsWith(canonicalRoot.toPath())) return null;
            String subpath = canonicalRoot.toPath().relativize(source.toPath()).toString();
            int separator = subpath.indexOf('/');
            if (separator < 0) return null;
            String key = subpath.substring(0, separator), relative = subpath.substring(separator + 1);
            if (!mounts.has(key)) throw new IOException("工作副本缺少 SAF 授权映射");
            JSONObject mount = mounts.getJSONObject(key), files = mount.getJSONObject("files");
            if (!mount.getBoolean("writable")) throw new IOException("所选文档没有写入授权");
            JSONObject entry = files.optJSONObject(relative);
            Uri target;
            if (entry != null) {
                target = Uri.parse(entry.getString("uri"));
                // 每次保存先核对当前外部内容，不能覆盖手机其他编辑器的新修改。
                if (!hash(target).equals(entry.getString("hash"))) throw new IOException("外部文档已被修改，请另存或重新导入");
            } else {
                if (!mount.getBoolean("tree")) throw new IOException("单文件授权不能创建其他文档");
                target = ensureTarget(mount, relative);
                entry = new JSONObject().put("uri", target.toString());
            }
            MessageDigest hash = MessageDigest.getInstance("SHA-256");
            try (InputStream input = new FileInputStream(source);
                 OutputStream output = activity.getContentResolver().openOutputStream(target, "rwt")) {
                if (output == null) throw new IOException("无法写入授权文档");
                byte[] buffer = new byte[65536]; int count;
                while ((count = input.read(buffer)) != -1) { output.write(buffer, 0, count); hash.update(buffer, 0, count); }
            }
            String expected = hex(hash.digest());
            if (!expected.equals(hash(target))) throw new IOException("文档提供者写入后内容校验失败");
            // 外部写入和读回校验完成后才推进冲突基线，失败不会被报告为保存成功。
            entry.put("hash", expected); files.put(relative, entry);
            // 发布完成的目标不再是占位文件，即使合法输出为空也不能由清理器删除。
            mount.put("createdForOutput", false); persist();
            return null;
        } catch (Exception error) { return "SAF 保存失败，本地副本已保留：" + error.getMessage(); }
        finally { fileGate.unlock(); }
    }

    /**
     * @brief 回收本次创建但转换尚未写出的空目标，防止失败被误认为零字节成功包。
     * @param filename 原生写入事务的普通路径，外部 URI 不参与路径推断。
     * @return null 表示无需清理或清理成功；异常保留映射与本地内容供诊断。
     * @warning 只在导出退出时调用，不等待其它导入，也不扫描授权目录中的文件。
     */
    String discardUnwritten(String filename) {
        if (!fileGate.tryLock()) return "文档操作忙，未清理空目标";
        try {
            load();
            File source = new File(filename).getCanonicalFile();
            File canonicalRoot = root.getCanonicalFile();
            // 普通本机目录以及包含完整输出的副本一律保留，不能因发布失败丢掉恢复数据。
            if (!source.toPath().startsWith(canonicalRoot.toPath()) || (source.isFile() && source.length() > 0)) return null;
            String relative = canonicalRoot.toPath().relativize(source.toPath()).toString();
            int separator = relative.indexOf('/');
            if (separator < 0) return null;
            String key = relative.substring(0, separator);
            JSONObject mount = mounts.optJSONObject(key);
            if (mount == null || !mount.optBoolean("createdForOutput") || mount.optBoolean("tree")) return null;
            JSONObject entry = mount.getJSONObject("files").optJSONObject(relative.substring(separator + 1));
            if (entry == null) return null;
            Uri target = Uri.parse(entry.getString("uri"));
            // 用户或其它应用在选择后写入的内容也必须保留；仅回收两次确认均为空的目标。
            String empty = digest(new byte[0]);
            if (!empty.equals(entry.getString("hash")) || !empty.equals(hash(target))) return null;
            if (!DocumentsContract.deleteDocument(activity.getContentResolver(), target)) return "无法清理未写入的空目标";
            // 目标删除成功后才移除授权映射，私有目录中的其它诊断材料保持原样。
            mounts.remove(key); persist();
            return null;
        } catch (Exception error) { return "空目标清理失败：" + error.getMessage(); }
        finally { fileGate.unlock(); }
    }
}
