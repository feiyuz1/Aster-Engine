# Aster-Engine

Aster-Engine 是一个用 C++20 写的轻量 3D 游戏引擎，适合做小型游戏、学引擎原理和试验渲染效果。你可以在编辑器里搭场景、试玩，也可以编写自己的 C++ 游戏逻辑，把项目打包成独立运行的 Windows 程序。

当前版本为 **0.27.0**。CMake 目标沿用 `tinyengine_*`，SDK 包名是 `TinyEngine`，项目文件后缀是 `.tinyproject`。

## 快速开始

在 Windows 上准备 Visual Studio 2022（安装“使用 C++ 的桌面开发”）、CMake 3.21 或更新版本，以及支持 OpenGL 4.3 的显卡驱动。首次配置可能需要联网下载依赖。

在仓库根目录运行以下命令，直接打开仓库自带的示例项目。

```powershell
cmake --preset editor
cmake --build --preset editor-debug
.\intermediate\Build\Editor\Debug\tinyengine_editor.exe Aster-Engine.tinyproject
```

- 想用 Visual Studio 调试引擎，可以双击 `generate_project_files.cmd`，打开生成的 `Aster-Engine.sln`，将 `tinyengine_editor` 设为启动项目后按 F5。
- 想新建自己的项目，启动编辑器时省略 `.tinyproject` 参数。在启动页点“创建并打开”，编辑器会生成示例场景、`source/game.cpp` 和 Visual Studio 工程，并编译项目 DLL。打开后点“运行”，就能看到示例里的 Player 转起来。
- 想试一下独立游戏包，运行 `cmake --build --preset editor-release --target package_game`。示例包会生成在 `intermediate/Build/Editor/Package/Aster-Engine`。

## 能做什么

- **编辑场景和资产**。支持多场景编辑、Prefab、撤销与重做、自动恢复和材质节点编辑。模型导入需要在构建时启用 Assimp。
- **设置画面和角色动画**。默认使用 OpenGL 4.3，也可构建 Vulkan 1.3 后端。OpenGL 下可切换延迟渲染和 Forward+，支持 PBR、阴影、GTAO、Bloom 和 TAA。角色动画支持混合、重定向、IK 和 Root Motion。
- **编写游戏逻辑**。项目可以通过 C++ SDK 操作场景对象、读取输入和写日志。引擎还提供物理、导航、行为树、空间音频和运行时 UI，文字排版使用 FreeType、HarfBuzz 和 ICU。
- **做局域网联机和回放**。支持 UDP、RPC、状态同步和预测纠错，适合局域网试玩和验证同步逻辑。

## 文档

- 依赖、离线构建、Vulkan 和测试见[构建指南](docs/guides/build_guide.md)。
- 场景编辑、资产导入和打包见[使用指南](docs/guides/user_guide.md)。
- SDK、项目编译和 Visual Studio 调试见[项目代码开发](docs/guides/project_code_development.md)。
- 资源校验、场景迁移和 Cook 命令见[工具参考](docs/reference/tool_reference.md)。
