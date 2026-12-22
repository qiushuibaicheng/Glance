# Glance

一个 Windows 桌面小窗。鼠标在屏幕边缘停一会儿，就能看到哪些 Agent 需要你、哪些还在推进、哪些刚有结果。移开鼠标，小窗自动收起。

<p>
  <img src="docs/light.png" width="348" alt="浅色模式，优先显示待确认事项">
  <img src="docs/dark.png" width="348" alt="深色模式，主会话折叠子任务">
</p>

以上为程序用合成数据绘制的预览。系统合成的圆角、阴影和桌面模糊随 Windows 设置变化。图中的跨应用状态仅在相应来源接入后可用。

## 开始使用

适用于 Windows x64，建议 Windows 11 22H2 或更高版本。使用 Visual Studio 2022 或 Build Tools 2022 的「使用 C++ 的桌面开发」组件和 Windows 11 SDK 10.0.26100 或更新版本。在项目目录运行以下 PowerShell 命令。

```powershell
.\build.ps1 -Test
.\out\Glance.exe --tray
```

可将生成的 **Glance.exe** 单独拷贝到其他目录。无需另装 Node.js、.NET 或 WebView。双击程序会直接打开并固定面板。加上 `--tray` 只显示托盘图标。重新构建前，先从托盘菜单退出使用同一文件的实例。

| 想做的事 | 操作 |
| --- | --- |
| 快速查看 | 鼠标停在当前屏幕右边缘中间约 30% 的区域，约 0.4 秒后展开。移开约 0.45 秒收起。拖动文件经过边缘时不触发 |
| 保持显示 | 点图钉或单击托盘图标。点 × 收起，右击托盘图标可以退出 |
| 更换唤出位置 | 点右上角的调节图标，可切到左侧或关闭边缘唤出。关闭后仍可用托盘图标 |
| 看具体进展 | 点一行查看详情和子 Agent。可滚动浏览，支持通过已注册的 `codex://` 协议回到对应会话 |
| 调整外观 | 跟随系统、浅色、深色任选。透明度滑块只调背景，文字和图标保持清晰 |
| 试用示例 | 从托盘菜单勾选「示例数据」，再点一次返回真实会话 |

不注册全局快捷键，不抢输入焦点，不设置开机启动。独占全屏、锁屏和安全桌面可能阻止面板显示。

<p>
  <img src="docs/details.png" width="348" alt="会话详情与子任务">
  <img src="docs/settings.png" width="348" alt="外观、透明度和边缘唤出设置">
</p>

## 小窗里显示什么

面板宽 348 个逻辑像素，最高 350，默认最多同时显示 5 行。一个主会话占一行。明确关联的子 Agent 合并到父卡，子任务失败或仍在推进时可以提升整行的优先级。点开可查看各自状态。

- **需要你处理**。优先显示来源明确上报的等待确认、执行失败。确认和授权都留在原应用里。
- **正在推进**。保留任务名、项目或来源、最近动作和更新时间。只有来源提供可信的步骤数时，才在文字中展示类似「已核对 2/4 项」的进展。工具调用次数不能换算成完成百分比。
- **有了新结果**。与上次收起时的快照比较，标出新结束的轮次。「本轮结束」表示已回复，仍需检查交付结果。
- **暂无更新**。进行中的会话连续 3 分钟没有可识别的新活动，就显示上次可见时间。长时间等待外部工具也可能出现这一状态。

## 数据来源

### 本机 Codex

默认只读 `%CODEX_HOME%\sessions` 和 `session_index.jsonl`。若未设置 `CODEX_HOME`，使用 `%USERPROFILE%\.codex`。无需安装 MCP。展开时每 2 秒检查一次，已读文件尽量仅处理新增记录。收起后停止发起读取，已开始的一次读取可能会完成。再次打开时先显示标记为更新中的内存快照。

扫描最近 30 个日期目录，最多检查 4096 份记录，取近 24 小时写入的最近 48 份会话日志，含子 Agent。首次读取从尾部回溯，近期活跃文件最多 9 MiB，其余最多 2 MiB。旧会话、尚未写盘的事件或超长记录可能缺失。标题取自本地索引，可能落后于当前任务。日志无法可靠区分所有提问和审批，Glance 不通过问号猜测等待状态。

### 其他 Agent 通过 MCP 上报

先运行托盘主程序。支持 [MCP stdio](https://modelcontextprotocol.io/specification/2025-11-25/basic/transports) 的客户端可将同一个可执行文件作为服务启动。将示例中的绝对路径替换为实际位置。配置外层字段随客户端而异。

```json
{
  "mcpServers": {
    "glance": {
      "command": "C:\\Tools\\Glance.exe",
      "args": ["--mcp"]
    }
  }
}
```

让 Agent 在开工、重要里程碑、需要确认和结束时调用 `glance_report`。示例参数如下。

```json
{
  "agent": "Build",
  "session": "package-42",
  "title": "构建安装包",
  "state": "waiting",
  "activity": "签名前需要确认发布渠道"
}
```

同一任务保持 `agent` 和 `session` 不变。确认后再报 `active`，结束时报 `replied`、`failed` 或 `stopped`。`activity` 可省略。上报者要主动更新等待状态。Glance 不会自动连接其他应用，也不会自动合并同一任务在多个来源的重复上报。

每个接入的 MCP 客户端启动自己的 stdio 进程，各自向同一个托盘主进程发送纯文本状态。主进程最多保留 48 条近期上报，24 小时后过期，退出即清空。未启动主程序时工具会返回错误。上报成功仅表示主程序收到数据。来源名由发送方提供，勿将其作为批准操作的身份依据。

## 隐私和外观

- 程序不监听网络端口，不上传会话，不存储历史快照。外观和唤出偏好保存到 `%LOCALAPPDATA%\AgentGlance\panel.ini`。MCP 卡片内容由来源主动发送，请勿在上报中放入密钥、日志或完整对话。
- 默认显示标题和项目名。Codex 的「显示进展摘录」默认关闭，只在本次进程内生效。开启后选取同轮公开进展中的最多 120 个 UTF-16 代码单元，过滤部分敏感模式。标题和摘要仍可能包含隐私，共享屏幕前请收起小窗。
- 视觉设计参考 [Apple HIG 的材质](https://developer.apple.com/design/human-interface-guidelines/materials) 和 [弹出面板](https://developer.apple.com/design/human-interface-guidelines/popovers)。Windows 使用 [Desktop Acrylic](https://learn.microsoft.com/en-us/windows/win32/api/dwmapi/ne-dwmapi-dwm_systembackdrop_type) 表现半透明层次，无法复现 Apple 平台原生 Liquid Glass 的折射。系统关闭透明效果或启用高对比度时使用实色，关闭系统动画时停用过渡。

## 开发与验证

C++17、Win32、GDI+ 和 Windows.Data.Json。托盘与面板共用一个进程。后台线程按需读取日志，首次打开 8 个以上文件时最多 4 路并发打开，按原顺序串行解析，控制大缓冲区的内存开销。静止时没有持续动画。边缘唤出开启时，收起状态每 120 毫秒检测鼠标位置，关闭后停用这个定时器。

```powershell
# 运行自动检查和离屏基准。会生成临时合成数据
.\build.ps1 -Benchmark

# 可选端到端测试。先退出 Glance，使用 PowerShell 7.4 或更高版本
# 短暂显示测试小窗，8 个 MCP 客户端并发发送 32 次更新
.\tests\concurrent_test.ps1

# 只使用内置示例生成预览，可选 light、dark、details 或 settings
.\out\Glance.exe --preview .\preview.png dark
```

基准用 48 个合成会话、约 43 MiB 日志。分开测量窗口首帧和新快照绘制，统计固定显示、收起后各 6 秒内的 CPU 时间、工作集、快照数和重绘数。离屏绘制耗时不包含显示器刷新、系统合成或边缘停留时长。后台 CPU 读数为零只说明采样期间低于计时精度。

修改状态规则时，先在 `tests/observer_test.cpp` 增加复现样例，再改 `native/observer.cpp`。应覆盖半行写入、旧轮次迟到、文件替换、父子记录混入和无更新超时。新增来源要验证同名任务互不覆盖、同一任务更新后不重复、没有可靠信号时不虚报完成。
