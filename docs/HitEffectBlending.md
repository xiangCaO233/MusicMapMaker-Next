# 打击特效混合

皮肤可以在 `effects.hit_effect.blend` 中按资源键选择 `alpha` 或 `additive`。未声明或未知值回退为 `alpha`。

```lua
hit_effect = {
    layout = "fixed",
    blend = { ["note.effect.flick"] = "additive" },
}
```

默认皮肤仅爆炸特效启用加法，矩形反馈保持覆盖；RM 的两组打击光启用加法；IVM 未声明，保留整轨渐变覆盖。

加法管线使用非预乘 RGBA 输入，RGB 为 `src.rgb * src.a + dst.rgb`，保留目标 Alpha。暗色光晕不会削弱背景，零 Alpha 像素不产生贡献。RM 图集导出的 RGB 已反预乘，不在着色器中重复乘透明度。不能将未经转换的预乘贴图直接当作该模式的输入。

逻辑命令携带混合标记；Batcher 即使在同图集内也按模式切批。主画布和预览绑定布局兼容的预建管线，结束后恢复普通管线。原模糊发光合成管线保持原配置，未将所有普通物件全局改为加法。

Vulkan 混合因子定义：[Khronos VkBlendFactor](https://docs.vulkan.org/refpages/latest/refpages/source/VkBlendFactor.html)。
