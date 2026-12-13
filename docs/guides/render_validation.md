# TinyEngine 渲染改动验收提示词

请作为独立的图形引擎测试工程师，在 Windows 本机的 `D:\project\tinyengine` 上实际编译、运行、补充回归测试，最后用中文出具报告。请先查看 `git status --short` 和 `git diff HEAD`，也要读新增的 `src/render/gpu_cache_budget.h`。保留已有工作区改动。可以添加测试、临时场景和必要的测试注册，先报告生产代码缺陷和最小复现，保留原有断言和阈值。

## 1. 重新构建测试程序

用 PowerShell 在仓库根目录执行。已有构建目录启用了测试和 Vulkan。若缓存缺失，先检查预设和依赖，再用 `cmake --preset editor -DBUILD_TESTING=ON -DTINYENGINE_BUILD_TESTS=ON -DTINYENGINE_ENABLE_VULKAN=ON` 配置。请避免同时启动多个构建进程，防止 CMake 重新生成时争用 ImGui 构建文件。构建失败时请先定位原因，防止运行到旧二进制。

```powershell
Set-Location 'D:\project\tinyengine'
$build = 'intermediate/Build/Editor'
$targets = @(
  'tinyengine_game', 'tinyengine_editor', 'tinyengine_tests', 'tinyengine_extended_tests',
  'tinyengine_material_tests', 'tinyengine_material_render_tests', 'tinyengine_deferred_render_tests',
  'tinyengine_render_stability_tests', 'tinyengine_vulkan_render_tests', 'tinyengine_render_audit_tests'
)
cmake --build $build --config Debug --parallel 1 --target @targets
if ($LASTEXITCODE -ne 0) { throw 'Build failed' }
$cases = '^tinyengine_(core|extended|material_cpu|material_render|material_builtin|deferred_render|deferred_builtin|render_stability|render_builtin_shaders|vulkan_render|vulkan_game|vulkan_editor|render_audit)$'
$env:TINYENGINE_VULKAN_VALIDATION = '1'
ctest --test-dir $build -C Debug -R $cases --output-on-failure --no-tests=error -j 1
```

核对上面 13 个用例是否实际运行。再分别运行 OpenGL、Vulkan 的游戏和编辑器，观察至少 120 帧。示例命令为 `& "$build/Debug/tinyengine_game.exe" .\Aster-Engine.tinyproject --renderer=opengl --frames=120` 和 `& "$build/Debug/tinyengine_editor.exe" --renderer=vulkan --frames=120`。记录实际后端和 GPU，查找 GL 错误、Vulkan 的 VUID、SYNC-HAZARD 和初始化失败。遇到环境限制，继续验证其余项目，单列跳过原因。

## 2. 补齐有区分度的用例

优先使用 `tests/render_stability_test.cpp` 的捕获设备、`tests/deferred_render_test.cpp` 和 `tests/vulkan_render_test.cpp` 的像素回读。两种后端各测 Forward+ 和 Deferred，确认实际活动路径。固定相机、材质、曝光、随机种子和时序，比较首帧和稳定帧。请提供可重复运行的测试或探针。

1. **GPU 缓存与热重载**。用多个网格、多纹理材质和实例批次使缓存超过 1 MiB，反复调节 `r.GpuBudgetMB` 并执行 `r.TrimGpu`，同时显示 UI 缩略图。检查丢图、黑帧、悬空引用、错误绑定、双重释放。用确定的访问序列验证先淘汰最久未用项，预算足够时保留热点。GL 在呈现后回收，Vulkan 在等待上一帧完成后回收。验证同一 CPU 对象、同一路径原地重载网格及纹理后版本变化、画面更新、旧条目可回收，区分同图的 sRGB 和线性采样。统计网格和纹理的预算，单列字形图集与渲染目标。
2. **遮挡历史**。固定相机，让墙挡住一组静止实例，稳定两帧后移动、禁用或删除墙。逐帧回读被遮住位置，第一帧就应恢复可见。覆盖等数量替换、网格重载、LOD 切换、蒙皮、相机突变、等宽高比缩放和切换渲染路径。检查 `FrameView::occlusionHistoryValid` 在静态场景能恢复为真。需要通过 `Renderer::renderFrame` 走完整流程，直接给设备传手工历史标记的测试不能独自覆盖这一点。
3. **渲染图与纹理复用**。检查 HZB 先被几何阶段读取，再用当帧深度更新。GTAO 只读场景深度。TAA 读旧历史、写新历史，Tone Map 读新结果。确认 `GTAORaw` 和 `BloomLevel0` 生命周期分离且共用槽位，滤波后的 GTAO 保留到 TAA。用抓帧或测试探针核对实际 GL 纹理或 Vulkan Image 身份。比较共用与独立纹理的像素结果，覆盖 GTAO/Bloom 开关四种组合、奇数分辨率和 resize。另测逆序声明、重叠生命周期、导入资源、无效读取、抛异常的回调，以及帧后 `GetLastRenderGraph().execute()` 安全拒绝回放。
4. **级联阴影与合批**。构造同一网格同一材质的实例，分别落在单级和多级范围内，覆盖屏幕外投影物体、跨界大物体及蒙皮物体。独立计算每级预期实体集合，核对每级提交的实体 ID、数量和阴影画面。检查同参数合批、不同动态材质拆批、半透明远到近排序、兼容着色器和粒子都只提交一次。
5. **统计口径**。核对每个 Pass 的 CPU 时间与分组之和，Present 等待归 UI/呈现。用抓帧或独立计数检查 `FrameProfile::submittedDraws`，包括阴影、全屏、间接绘制、运行时 UI 和窗口输出，排除外部 ImGui 和 Compute。改变同纹理粒子数或发射器容量，绘制数不应随粒子数线性增加。场景批次看 `sceneBatches`，Null 设备旧接口仍保留估算。切换路径时展开编辑器统计，核对 Pass 名称与耗时对应。

## 3. 交付

按后端和渲染路径列出通过、失败、未覆盖。每项附命令、日志路径、关键数值或像素证据。缺陷按严重程度排序，给出最小复现、预期与实际、可疑源码位置和修复建议。列出新增测试、修改文件及复跑命令。若要给出性能结论，用相同优化构建、场景和分辨率对比修改前后，预热后采样，分别报告 CPU、GPU 和帧时间分布。缺少可比基线时明确写明未验证加速。
