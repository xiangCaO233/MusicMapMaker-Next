# RM

节奏大师游玩资源迁移皮肤，显示名称为 **RM**。

重新启动本次构建的软件，在皮肤设置中选择 RM。若项目已指定自定义配色方案，选择跟随皮肤配色可恢复蓝色单键与绿色长条的完整颜色。

## 素材来源与处理

素材源：`EX_Rhythm_Master_VI(1).msp`。
原包元数据：`EX Rhythm Master VI 250314` / `Stable 250922`。
原包作者：dreamcat、Acc@9961、Sam_0324。
SHA-256：`af3337bbcae69da0e01ec2a0ee089600434f18cfc01809e5a3c2eae01379542d`。

映射依据为外层 `rmslideEXF.lua` 的实际游玩资源引用；没有使用或执行内嵌的 `rm_editor_20240812.zip`。

| RM 资源 | 原包游玩素材 | 处理 |
| --- | --- | --- |
| `note.png` / `holdhead.png` | `5note3.png` / `5notel3.png` | 同一张模型图集中的蓝色与绿色玻璃按键，均为 256 × 112 |
| `node.png` / `holdend.png` | `notefbody0.png` / `tail.png` | 同图集中的圆节点与矩形尾端 |
| `holdbodyvertical.png` / `holdbodyhorizontal.png` | `notebody.png` | 同图集中的纵横光带，仅裁取中段以排除端帽 |
| `arrowleft.png` / `arrowright.png` | `tailsl.png` / `tailsr.png` | 同图集中的无短杆三角头，由软件连接体延伸至内部 |
| `panel/track.png` | `trackbg.png` | 提取内部无边框区域，适配软件平行轨道 |
| `panel/judgearea.png` | `rym-key5k.png` | 提取中央单键并校正透视，适配任意轨道数 |
| `effect/note/1..17.png` | `rym-hit-1..17.png` | 保留原帧序，转换黑底为透明 |
| `effect/flick/1..18.png` | `rym-hitl-1..18.png` | 保留原帧序，转换黑底为透明 |
| `audio/note.ogg` / `audio/flick.ogg` | `click.ogg` / `flick.ogg` | 原文件直接复用 |

全部八个静态音符组件在一张图片中统一生成，以相同倍率裁切导出，不分别调整颜色、辉光或缩放。
原始模型图集存档为 `resources/atlas/rm-atlas-source.png`；去黑底图集为 `rm-atlas-rgba.png`；`regions.json` 记录原图哈希、裁切坐标和导出尺寸。
在仓库根目录执行 `bash "$PWD/assets/skins/rm/resources/atlas/extract.sh"` 可重建全部八张贴图。
发光连接组件使用最大 RGB 分量作为透明度；蓝绿实体按键内部保持不透明以遮挡下层连接体。所有组件均反预乘 RGB，保留光晕亮度；连接体的长度和端点位置保持原有中心连接规则。
特效以最大 RGB 分量作为透明度，并对 RGB 反预乘，适配软件 Alpha 混合；不是简单把黑色背景删除后重复乘暗光晕。
公共字体、软件光标、界面音效和着色器复用同级 `mmm-default`，不执行原包游戏脚本。

## 软件适配

新增可选资源键 `assets.note.holdhead`，普通长条、单滑键和折线起点均可使用独立的绿色头部；主画布和预览采用相同映射。
未声明该资源的旧皮肤继续使用 `note.note`，已有纹理 ID 保持不变。
构建时随其他内置皮肤同步到配置目录，不修改用户选中的皮肤或项目配色。
所有 PNG 和 OGG 使用仓库已有 Git LFS 规则。
