# emboss

在当前终端 pane 里运行一个原生 macOS 应用。

emboss 把一个普通应用窗口放进一块每用户共享的隐形虚拟显示器，再按应用
过滤出本会话自己的窗口，用 kitty graphics 协议把像素流画进终端。应用本身
不被修改，也不是桌面镜像：终端里看到的就是这个应用。

当前目标平台只有 macOS，核心与平台层分开，Wayland 后端只保留了接口和空实现。

## 当前能力

- 多个实例默认共用一块共享虚拟显示器（按 scale 分组）；共享服务不可用或
  pane 尺寸超出共享显示器时，回退到每实例独立显示器（最多 8 个槽位）
- 用 Accessibility 把目标应用窗口固定到 pane 区域
- 可调整大小的窗口铺满 pane；固定尺寸窗口（如 Calculator）保持原尺寸居中
- ScreenCaptureKit 只捕获该区域，并读取 `SCStreamFrameInfo.dirtyRects` 作为脏区
- kitty graphics 输出：固定 tile 网格、每 tile 稳定 image id、只重发变化的 tile；
  首帧和 resize 才整帧
- 本地优先走 POSIX 共享内存（`t=s`），终端不支持时自动回退到内联 zlib（`t=d,o=z`）
- kitty 键盘协议（`CSI u`）与 SGR-Pixels 鼠标输入，解码成与平台无关的事件后注入应用
- 支持 Chrome 等单实例应用把启动请求移交给已有进程：按 bundle id 接管这次启动
  新建的窗口；退出时只关闭该窗口，不终止已有进程。Chromium 系浏览器无参数
  启动时会自动附加 `--new-window`
- 改变终端大小时同步调整应用窗口和捕获流；共享模式不需要重建显示器，
  回退模式会重配独立显示器
- 退出、错误、信号都会恢复终端状态

## 构建

要求 macOS 15 或更新版本、Xcode Command Line Tools、CMake 3.20+。
不依赖任何第三方包；只链接系统框架和系统自带的 zlib。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

产物：`build/emboss`。

可选诊断日志（默认关闭，只写指定的文件，不写终端）：

```sh
EMBOSS_LOG=/tmp/emboss.log ./build/emboss "Google Chrome"
```

可选核心回归测试（默认不参与构建）：

```sh
cmake -S . -B build-test -DCMAKE_BUILD_TYPE=Release -DEMBOSS_BUILD_TESTS=ON
cmake --build build-test -j
./build-test/emboss_core_tests
```

## 使用

```sh
./build/emboss Calculator
./build/emboss open "Visual Studio Code" -- .
./build/emboss /Applications/TextEdit.app
./build/emboss "Google Chrome"
```

`<app>` 可以是应用名、bundle id 或 `.app` 路径。`--` 之后的参数传给应用。
pane 内按 `Ctrl+Q` 退出。终端需要支持 kitty graphics；共享内存不可用时自动使用内联压缩。
建议在 kitty、Ghostty 或 WezTerm 中使用（终端需原生支持 kitty 键盘协议）。

### 权限

首次运行需要在「系统设置 → 隐私与安全性」里授予：

- **屏幕录制**：ScreenCaptureKit 捕获应用窗口
- **辅助功能**：通过 Accessibility 移动/缩放应用窗口

权限可能记在宿主终端（kitty/Ghostty/WezTerm）名下，也可能需要给 `emboss`
或它的宿主终端单独授权。没有权限时 emboss 会报出明确的错误并恢复终端。
使用私有 API 的构建不适合 macOS App Store，只适合本机直接分发。

## 总体机制

emboss 把一次运行看成“一个终端 pane 托管一个应用窗口的会话”。
核心只接触标准像素帧和标准输入事件，不包含任何 Apple 类型：

```
终端 stdin/stdout
      │
      ▼
 core/terminal     raw mode、alt screen、能力探测、视口、还原
 core/input        kitty 键盘 / SGR-Pixels 鼠标 → InputEvent
 core/kitty        tile 缓存、差异比较、共享内存 / 内联编码
 core/session      帧调度、输入队列、resize、信号与生命周期
      ▲ Frame / InputEvent
      ▼
 IAppSession / IBackend
      ├─ macOS：CGVirtualDisplay + AX + ScreenCaptureKit + CGEvent
      └─ Wayland（预留）：实现同一接口，核心不变
```

### 1. 探测与终端会话

- 要求 stdin/stdout 是 TTY；切到 raw mode。
- 一次批量探测：kitty graphics 查询、键盘协议查询、cell 像素尺寸
  （`CSI 16 t` / `CSI 14 t`）、DA1，以及本机共享内存传输能力。
- 视口尺寸 = 列数 × cell 宽、行数 × cell 高；后续所有图像都按这个像素尺寸生成。
- 进入 alternate screen，隐藏光标，开启 any-motion + SGR-Pixels 鼠标、
  焦点事件，并 push kitty 键盘协议 flags（去歧义、事件类型、备用键、全键、关联文本）。
- 退出路径统一写入恢复序列：pop 键盘 flags、删除图像、关闭鼠标/焦点模式、
  显示光标、离开 alternate screen，并恢复 termios。

### 2. 隐形虚拟显示器与窗口

- 一个按用户运行的轻量守护进程 `--display-daemon` 持有共享的 `CGVirtualDisplay`：
  逻辑尺寸取宿主最大物理屏幕的尺寸、高度加顶部留白，按请求的 scale 分组
  （通常只有一块），Retina 时开启 hiDPI，刷新率 60Hz。
- 各会话通过 Unix socket 向 daemon 租用显示器，只获取 display id 和 bounds；
  daemon 在所有会话退出后保留显示器一段空闲时间再回收，避免反复创建。
- 显示模式在独立子进程（`--configure-display`）里配置和摆放，避免
  CoreGraphics 对进程内显示模式列表的缓存问题。
- 共享显示器模式下，所有会话的应用窗口都放在显示器左上角的同一原点（按各自
  pane 尺寸摆放，允许重叠），每个会话用 ScreenCaptureKit 的
  `includingApplications` 过滤器只抓取自己的应用窗口。
- 回退路径仍使用 `~/Library/Caches/emboss/display-<1..8>.lock` 文件锁分配
  独立 `serialNum`；共享 daemon 使用独立 serial 9/10，并在旧显示器尚未被
  WindowServer 移除时重试创建。
- 应用启动前记录已有窗口。启动后优先匹配新窗口；Chrome 等单实例应用把请求
  移交给已有进程时，按 bundle id 找到真正的新窗口并接管。
- 通过 Accessibility 查找对应 AX 窗口，移动并尝试缩放到 pane：
  可缩放窗口铺满；固定尺寸窗口保持原尺寸居中。随后让应用窗口显示在隐形
  显示器上（不激活应用），不把系统前台焦点从终端抢走。
- 指针按下/拖动/释放后会检查窗口是否偏离目标 frame；标题栏拖动或窗口边缘
  拖动试图把窗口移出 pane 时，会用 Accessibility 立即把它拉回原位/原尺寸。

### 3. 捕获、调度与增量出图

- ScreenCaptureKit 捕获隐形显示器上 pane 对应的矩形区域；在共享显示器上
  通过 `includingApplications` 只保留目标应用的窗口，因此其他会话重叠在
  同一位置的窗口不会混入画面。只读取 `dirtyRects` 作为候选变化区。
- 捕获回调把 BGRA 转成紧凑的 RGBA8，放入帧池。帧保存到邮箱时只保留最新一帧：
  渲染跟不上时直接丢掉旧帧，不积压队列。
- `KittyPresenter` 把画面切成约 128×128 像素、和终端 cell 对齐的 tile，
  每个 tile 有稳定的 kitty image id，并保存上一帧的 tile 像素。
- 每帧只检查与 dirty rect 相交的 tile，再逐行比较；只有真的发生变化的 tile
  才重新发送。首帧和 resize 才会整屏发送。resize 时会删除旧图像、
  重建 tile 网格，并重配窗口和捕获流；共享显示器模式不需要重建显示器。
- 变化的 tile 先按正确的帧行跨度复制进连续 tile 缓存，再编码；整帧的
  kitty 转义序列拼进一个复用缓冲区，最后用一次写入送到终端，并用 kitty
  synchronized output（`?2026`）包住整次更新。
- 本地优先用 POSIX 共享内存（`t=s`）传输原始 RGBA；探测失败或创建失败时回退到
  内联 zlib（`t=d,o=z`）。图像数据始终是 sRGB RGBA8。

### 4. 输入

- 终端输入线程解析 `CSI u` 键盘事件（支持按下、重复、释放、修饰键）、
  SGR-Pixels 鼠标事件、焦点事件和 Ctrl+Q；解码成平台无关的按键/指针事件。
- 主循环把输入事件交给当前 `IAppSession`。macOS 后端把键码映射成
  macOS virtual keycode，把帧内坐标映射成虚拟显示器上的全局坐标，
  确认目标应用局部处于 active/key 状态后，把 CGEvent 定向投递到目标进程；
  不把系统前台应用从终端切走。
- 指针/键盘事件只发送给当前应用窗口；退出时只关闭本次接管或创建的窗口，
  不终止先前已经运行的实例。

### 性能设计

- 共享虚拟显示器尺寸约等于最大 pane 所需的最大宿主屏幕逻辑尺寸，而不是
  各 pane 面积之和；默认 60Hz。
- 捕获流 `queueDepth = 3`；发送到核心的邮箱只保留最新帧。
- **帧缓冲池**：捕获线程不会每帧 `malloc` 或清零几十 MB；同一尺寸的
  帧缓冲从 `FrameBufferPool` 获取，最后一个引用释放后自动归还。
- **tile 级增量**：只处理 `dirtyRects` 候选 tile，只发送真正变化的 tile；
  tile 缓存同时用于上一帧比较和连续发送。
- **按帧批量输出**：整帧的 kitty 序列先放进复用的输出字符串，一次 write
  发给终端，而不是每个 tile 一次系统调用。
- **复用临时缓冲区**：变化列表、输出字符串、zlib 压缩缓冲、共享内存名
  和 base64 都在 presenter 内复用；base64 直接追加到输出缓冲，不产生中间
  字符串。
- BGRA→RGBA 转换在 ARM64 上用 NEON；捕获帧使用 sRGB、固定队列。
- 默认不开启日志；`EMBOSS_LOG` 设置时只记录窗口/捕获/帧统计等调试信息，
  不写终端。
- 仅捕获 pane 对应区域，并且只包含本会话的目标应用窗口。

### 目录

```
include/emboss/          平台接口与公共类型
src/app/                 CLI
src/core/terminal.*      termios/alt screen/探测/视口/恢复
src/core/kitty.*         tile 缓存、差异比较、共享内存/内联编码
src/core/input.*         kitty 键盘与 SGR-Pixels 鼠标解析
src/core/session.*       帧邮箱、输入队列、resize、信号、生命周期
src/core/frame_pool.hpp  捕获帧缓冲池
src/core/base64.hpp      base64 编解码
src/core/log.*           可选的 EMBOSS_LOG 文件日志
src/platform/factory.cpp 编译期后端选择
src/platform/macos/mac_session.mm           macOS 会话、窗口/AX、输入注入
src/platform/macos/mac_capture.*            ScreenCaptureKit 捕获与帧转换
src/platform/macos/mac_shared_display.*     共享显示器 daemon、Unix socket 租约
src/platform/macos/mac_virtual_display.*    隐形虚拟显示器与模式配置子进程
src/platform/macos/mac_private.*            SkyLight/私有 API 动态解析
src/platform/macos/mac_util.hpp             macOS 侧小工具与完成回调等待
src/platform/macos/cg_virtual_display.h     私有虚拟显示器类声明
src/platform/wayland/    空后端（返回“未实现”）
```

## 已知限制

- 一个 pane 只管理一个应用窗口；不跟踪应用的其他窗口、sheet。共享显示器
  模式下由独立进程拥有的 Open/Save 对话框暂不包含在捕获中
- 共享显示器模式按“应用”过滤窗口；同一个应用同时开多个 emboss 会话时，
  过滤器无法区分该应用的不同窗口，可能互相串窗；目前建议同一应用只占一个 pane
- 单实例应用如果只是把已有窗口提到前台、没有新建窗口，emboss 无法接管它；
  可尝试传入能让它新建窗口的参数
- 固定尺寸窗口不放大，保持原始大小居中；大于 pane 的固定窗口当前可能被裁切
- 输入目前走终端协议：终端自身会消费的快捷键（部分 `Cmd` 组合）到不了应用，
  终端窗口必须保持聚焦；还没有用原生事件 tap 接管本地键鼠
- 输入法走终端送来的文本（适用性取决于应用）；需要物理键码的输入法暂不保证
- 键码按 US/ANSI 布局映射；非美式键盘布局尚未适配
- 没有剪贴板、拖拽、多 pane、detach/reattach、会话恢复
- Finder 等常驻系统应用不支持普通启动路径（当前未特殊处理）
- 默认使用主显示器的 scale；终端位于不同缩放比例的外接显示器时未适配
- 虚拟显示器按 scale 分组共享；回退到独立显示器时固定使用 8 个身份槽位，
  ColorSync 配置数量有界
- 依赖 `CGVirtualDisplay`、`SLEventPostToPid` 等 macOS 私有 API，系统升级可能失效

这些限制是下一阶段的工作，不是接口之外的隐含功能。
