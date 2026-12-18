# 音符图集

`source-atlas.png` 按原始画布存档七个静态音符组件及判定区；`note-atlas.png` 收录最终导出的组件。透明格位留白仅用于分隔组件，不会导出到独立贴图中。

`regions.json` 记录原图区域、裁切范围和成品区域。运行本目录 `extract.sh` 可从原图集逐像素恢复独立 PNG，保持原有外观；判定区仅在默认皮肤中缩放到与单键一致的内容尺寸。22 张打击动画帧另存为 `effects-source-atlas.png` 和 `effects-atlas.png`；`effects-regions.json` / `.tsv` 记录所有帧坐标，`extract-effects.sh` 重建帧序列。

IVM 全部组件保留原始画布、尺寸和像素，保持连接位置及运行时乘色语义。

特效原图集保留 16 位通道精度。
