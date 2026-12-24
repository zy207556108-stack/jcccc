| 服务/驱动 | SCM 状态 / 启动类型 | 注册表 Start / Type / Group | ImagePath | 对应磁盘文件版本 / SHA-256 / 签名 |
|---|---|---|---|---|
| `ACE-ADVT` | Stopped / Manual | Start=3 Type=1 Group=— | `\??\C:\Windows\system32\drivers\ACE-ADVT.sys` | `1.0.2611.17272` / `18B00E946E7D39E0…` / Valid (WHCP) |
| `ACE-BASE` | Stopped / Manual | Start=3 Type=1 Group=— | `\??\C:\Windows\system32\drivers\ACE-BASE.sys` | `1.0.2510.17036` / `16F113A087841582…` / Valid (WHCP) |
| `ACE-BOOT` | Running / System | Start=1 Type=1 Group=System Reserved | `\??\C:\Program Files\AntiCheatExpert\ACE-BOOT.sys` | `1.0.2610.17308` / `D844D17C87668440…` / Valid (WHCP) |
| `ACE-GAME` | Stopped / Manual | Start=3 Type=1 Group=— | `\??\C:\Windows\system32\drivers\ACE-GAME.sys` | `1.0.2606.10` / `667000AB465494D8…` / Valid (CN=Tencent Technology (Shenzhen) Company Limited) |
| `ACE-SSC-DRV64` | Stopped / Manual | Start=3 Type=1 Group=— | `\??\C:\Program Files\AntiCheatExpert\SGuard\x64\plugins\ACE-SSC-DRV64.sys` | `0.1.2610.620` / `67E1E869D15396F0…` / Valid (WHCP) |
| `AntiCheatExpert Protection`（用户态服务） | Stopped / Manual（PID=0） | — | `"C:\Program Files\AntiCheatExpert\ACE-Service64.exe"  -autorun` | 对应主程序见清单 A31/A28 区 |
| `AntiCheatExpert Service`（用户态服务） | Stopped / Manual（PID=0） | — | `"C:\Program Files\AntiCheatExpert\SGuard\x64\SGuardSvc64.exe" -autorun` | 对应主程序见清单 A31/A28 区 |
