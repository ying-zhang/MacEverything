# MacEverything 1.12.06 发布说明

1.12.06 完善全文内容搜索的设置和日常使用体验，并修复 SMB/NAS 内容索引反复清空重建等问题。

## 主要更新

- **内容搜索入口**：搜索框旁可切换文件名与内容搜索，也可使用可自定义快捷键；内容模式可选择是否同时匹配文件名，默认开启。结果按同时命中、内容命中、文件名命中的顺序排列，并复用统一的列表、缩略图和结果操作体验。
- **内容索引设置**：提供常见文本文件类型和 512 kB、1 MB、5 MB、10 MB、20 MB 文件大小选项；支持清除全部类型，并可分别设置内容索引目录与排除项。
- **短词内容搜索**：桌面端默认允许搜索 `1`、`12` 等短关键词，也可在设置中关闭。短词查询使用索引筛选候选文件，再读取并验证内容。
- **索引稳定性**：SMB/NAS 定期扫描只更新实际变化的文件，未变化内容保留原索引；改进独立内容目录、卷事件、Unicode 路径协调及读取失败后的重试。
- **界面与文档**：更新中英文界面、快捷键设置、应用截图、搜索语法和发布文档。

## 重要修复

- 修复 SMB/NAS 内容索引周期性清空后从头重建的问题。
- 修复只配置内容索引目录时没有建立文件元数据，以及空目录/空类型配置语义不明确的问题。
- 修复短词被拒绝、内容结果在查询期间显示过期计数或允许导出旧结果等问题。
- 修复内容索引范围、排除项、卷挂载事件和 Unicode 规范化路径之间的协调问题。

## 下载与安装

- [Apple Silicon：MacEverything-arm64.dmg](https://github.com/ying-zhang/MacEverything/releases/download/v1.12.06/MacEverything-arm64.dmg)
- [Intel：MacEverything-x86_64.dmg](https://github.com/ying-zhang/MacEverything/releases/download/v1.12.06/MacEverything-x86_64.dmg)
- [SHA-256 校验文件](https://github.com/ying-zhang/MacEverything/releases/download/v1.12.06/SHA256SUMS.txt)

要求 macOS 15 及以上。打开 DMG，将 MacEverything 拖到“应用程序”。应用采用 ad-hoc 签名，尚未经 Apple 公证；若首次启动被阻止，先尝试打开一次，再前往“系统设置 → 隐私与安全性”选择“仍要打开”。

## 验证

- `make test-fast` 通过：核心 2153 项断言，以及 Swift、桥接、本地化、文档和签名回归检查。
- arm64 与 x86_64 Release 构建及应用签名、Hardened Runtime、静态依赖和架构校验通过。
- 两种架构的 DMG 均通过 `hdiutil verify` 完整性检查。
