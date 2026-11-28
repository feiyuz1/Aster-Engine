# Aster-Engine 命令行工具参考

引擎使用 presets 时，工具位于 `intermediate/Build/Editor/Debug` 或 `Release`。独立 ProjectTool 的源码构建输出位于它自己的构建目录，SDK 安装位置为 `programs/project_tool`。

## Project Tool（生成 Visual Studio 工程）

SDK 安装目录中的 `programs/project_tool/TinyEngineProjectTool.exe` 可独立运行，不需要启动编辑器。双击后选择注册或移除当前用户的 `.tinyproject` 右键菜单。注册一次后，右键项目文件选择“生成 Visual Studio 工程”；Windows 11 位于“显示更多选项”中。

```text
TinyEngineProjectTool --generate-project <project.tinyproject> [--sdk-root <SDK>] [--cmake <cmake.exe>] [--quiet]
TinyEngineProjectTool --register [--quiet]
TinyEngineProjectTool --unregister [--quiet]
TinyEngineProjectTool --help [--quiet]
```

在引擎源码仓库中，生成入口是根目录的 `Aster-Engine.sln`。对独立游戏项目，工具默认从安装位置向上查找 SDK，生成 `build/*.sln`；切换 SDK 时也更新缓存中的 `TinyEngine_DIR`。生成工程不会编译或加载项目 DLL。日志保存在项目 `saved/ProjectTool/GenerateSolution.log`。成功返回 0，参数、注册或生成失败返回非零。`--quiet` 禁止对话框，适合自动化。

菜单注册不更改默认打开方式，也不需要管理员权限。重复注册更新到当前安装位置；旧安装的工具不能注销已被新安装接管的菜单。

仅编译此工具：`cmake -S programs/project_tool -B intermediate/Build/ProjectTool`，然后 `cmake --build intermediate/Build/ProjectTool --config Release`。不获取或链接 SDL、ImGui 或完整引擎。

## Asset Tool

```text
tinyengine_asset_tool import <source-model> <output-directory> [resource-prefix]
tinyengine_asset_tool bake-env <source-hdr> <output-directory>
tinyengine_asset_tool scan <asset-directory>
tinyengine_asset_tool cook <asset-directory> <cooked-directory> <output.tpak>
tinyengine_asset_tool pack <input-directory> <output.tpak>
tinyengine_asset_tool list <archive.tpak>
tinyengine_asset_tool thumbnail <asset> <output.ppm>
tinyengine_asset_tool chunk <asset> <output.chunkmanifest> [chunk-bytes]
tinyengine_asset_tool missing <asset-directory>
```

- `import` 只有在 `TINYENGINE_BUILD_IMPORTERS=ON` 时可用。
- `cook` 使用增量清单复制/删除产物并重建 TPAK。
- `missing` 无缺失时返回 0，发现缺失依赖时返回 3。
- 其余参数错误返回 1，执行失败通常返回 2。

## Scene Tool

```text
tinyengine_scene_tool <scene> list
tinyengine_scene_tool <scene> add <name>
tinyengine_scene_tool <scene> remove <index>
tinyengine_scene_tool <scene> transform <index> <px> <py> <pz> <rx> <ry> <rz> <sx> <sy> <sz>
```

`index` 来自同一次 `list` 输出的稳定排序，不是持久化 Entity ID。修改命令会用当前 `TINYSCENE` 版本重写场景。

## Commandlet

```text
tinyengine_commandlet help
tinyengine_commandlet ValidateAssets [asset-directory]
tinyengine_commandlet ValidateScenes [scene-directory]
tinyengine_commandlet MigrateScenes [scene-directory]
tinyengine_commandlet CookProject <project> <output> [platform] [configuration]
```

- `ValidateAssets` 检查 `.meta` 和依赖引用。
- `ValidateScenes` 无图形加载目录下所有 `.scene`。
- `MigrateScenes` 先生成 `.bak`，再用当前 Schema 重写。
- `CookProject` 支持 Windows/Linux Profile 与 Development/Shipping 配置。
- 成功返回 0；校验或执行失败返回 1；参数错误返回 2。

## Package Tool

```text
tinyengine_package_tool <project.tinyproject> <output-directory> [game-executable]
```

省略 `game-executable` 时，工具会从自身目录寻找 `tinyengine_game`。Game EXE 旁必须存在构建生成的 `.buildinfo`；工具会校验 Engine 版本、ABI、场景格式、构建 ID、配置和编译器，缺失或不匹配时返回失败。成功后输出可执行文件、项目文件、TPAK 路径、暂存文件数和归档字节数，并把兼容字段写入 `Package.manifest`。

## Runtime 入口

```text
tinyengine_demo [maximum-frames]
tinyengine_game <project.tinyproject> [--frames=N] [--renderer=opengl|vulkan]
tinyengine_editor [project.tinyproject] [--frames=N] [--renderer=opengl|vulkan]
```

- Demo 是测试构建中的可选开发验证入口，需同时开启 `TINYENGINE_BUILD_TESTS` 和 `TINYENGINE_BUILD_DEMO`；默认关闭，没有帧数参数时持续运行。
- Game 必须能找到项目文件；`--frames=N` 用于冒烟测试。
- Editor 省略项目时使用默认项目查找逻辑；`--frames=N` 用于有界编辑器冒烟测试。
- Game 与 Editor 默认使用 OpenGL。`--renderer=vulkan` 选择编译时启用的原生 Vulkan 后端；不支持或初始化失败时报告错误，不会自动切换。未知后端名返回参数错误。
- `TINYENGINE_VULKAN_VALIDATION=1` 启用 Khronos validation layer 和同步验证，缺少 layer 时初始化失败。构建、测试和依赖说明见[构建指南](../guides/build_guide.md#vulkan-构建启动与验证)。

## CMake 辅助目标

```powershell
cmake --build build --config Release --target package_game
```

该目标依赖 `tinyengine_game` 与 `tinyengine_package_tool`，把仓库根目录的 `Aster-Engine.tinyproject` 打包到 `build/Package/Aster-Engine`。
