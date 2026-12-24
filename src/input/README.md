# input 模块规划（修订）

定义 `InputBackend`（相对移动、桌面物理像素绝对移动、按钮 Down/Up、键位 Down/Up）与单在途串行动作队列。仅 `Assist`/`Auto` 模块在通过前置门后调用。

- 动作携带 `processEpoch`、`matchEpoch`、`shopRevision`、`offerToken`、目标槽索引、`layoutRevision` 与 `expiresAtMs`；鼠标 Down 前做一次有延迟上限（如 30ms）的 LastCheck 微预检。
- 同一时刻最多一个在途动作；超时只冻结不补发；异常/急停时保证已按下的按钮/键位补释放。
- 自输入归因：跟踪自身发出的输入序列并结合 Raw Input 来源识别真人接管，不把 SDK 注入事件（无 `LLMHF_INJECTED`）误判成用户操作。
- 坐标统一为物理像素与虚拟桌面坐标，应用嵌入 `PerMonitorV2` 清单；首个自动版本只支持经标定的固定主屏/无边框全屏模式，焦点不在游戏或被遮挡时拒绝执行。
