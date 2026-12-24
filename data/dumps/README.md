# 本地分析与解密产物（不入库）

本目录保存本地离线提取、解密和类型恢复产物，已在 `.gitignore` 中忽略（仅保留本 README）。

## 目录结构

```text
data/dumps/
  raw/<build>/                     # PE 资源提取原件、外层 XXTEA 解密后未修头缓冲等只读原件
  derived/<build>/
    global-metadata.dat            # 用 tools/decrypt_metadata.py 重排好的标准 IL2CPP v31 元数据
    metadata_manifest.json         # 源 SHA-256、方法、解密后 SHA-256、字符串/字面量计数与验证状态
    dumper/                        # Il2CppDumper 输出的 dump.cs、script.json、il2cpp.h、stringliteral.json、DummyDll/
  baseline/<build>/                # 经运行时 FieldInfo 和真机画面闭环确认后的 offsets.json / IdCatalog / ruleset
  experiments/<expId>/             # 驱动/ACE/读取实验的 manifest、IO 预算与前后系统快照
```

## 当前已生成的基线产物

- 构建标识：`jkchess_hd-2022.3.54f1`，`GameAssembly.dll` SHA-256 `F770C1A11C21FF212F3867F70CB53A0E5D193C1E4A30AC84B4F3DCC4E69AB60A`。
- `derived/jkchess_hd-2022.3.54f1/global-metadata.dat`：70,948,464 B，SHA-256 `e4507dd97f3dce11d8b941f62046ac2b3f380b519cb6ea56af6c0c9b75a14158`（原版 Il2CppDumper v6.7.46 已成功产出全部类型产物）。
- 注意：另有实验期 `global-metadata.toolcheck.dat` 属于同一哈希的验证输出副本，可在需要释放空间时手动删除（不影响主文件）。

## 纪律

- 原始只读样本保持只读；解析只写 `derived` 和 `experiments`。
- 记录每个产物的来源 `GameAssembly.dll` SHA-256、元数据 SHA-256、采集/解密时间、工具版本与脚本参数。
- 不把卡密、账号凭据、机器 HWID 或账号个人数据写入 manifest 或此目录提交到 git。
- 文件版本哈希仅代表磁盘与离线产物，不证明运行时内存布局未经热更影响；最终以运行时 `FieldInfo` 校验和画面单槽闭环为准。
