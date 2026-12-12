# OpenDJI 离线报告打包、灾备校验与恢复演练

适用于项目两轮 Windows 灾备打包脚本使用的格式。仅需 Python 3.9+ 标准库。已有 ZIP 只读打开，不联网，不连接设备，不执行包内脚本或安装器。

[2026 年 12 月 12 日灾备范围](scope-2026-12-12.json)登记了 14 个 GitHub 来源和 1 个 Codeberg 来源。新增 Tinkerglass、djAI、OpenG3、Shramko Analog FPV Link、Free-Visor、goggles3-analog 共 35 个分支和 13 个标签。该文件仅记录公开来源、历史锚点及当时观察到的引用。新增六项尚未制作归档，不包含在两份历史 ZIP 中。

## 打包已准备好的报告

在 `work/` 仓库根目录运行。以下示例假设 `reports/` 只含已检查、可归档的普通报告，输出目录已存在。

```sh
python3 -B tools/backup-audit/backup_audit.py pack ./reports ./reports-001.zip
```

- `pack` 在 macOS 等支持目录文件描述符和硬链接的本地文件系统上运行。仅处理指定目录，递归收录普通的 .md、.txt、.pdf、.json、.csv、.html 和 .png 文件，忽略空文件夹。源目录至少要有一个文件。根下的 `inventory.json` 与 `SHA256SUMS.txt` 由工具生成。
- 遇到隐藏项（含 .git）、链接、特殊文件、其他扩展名、常见敏感名称或疑似私钥和凭据字段时整包失败。名称和字节模式只能拦截部分情况，可能误报或漏报，尤其无法辨认图片中的个人信息。请只用已脱敏的数据，勿传入个人主目录、原始仓库或系统目录。
- 使用不含符号链接和 `..` 的物理路径。输出必须在源目录外，父目录可信，打包期间请勿修改源目录或输出父目录。工具在输出目录创建临时 ZIP，逐项读回校验通过后以硬链接独占发布，拒绝覆盖。成功时打印 `PASS bytes=… sha256=… files=…`，请将大小和摘要另存到可信位置，供下次校验和恢复使用。

## 校验和恢复

以下示例使用 2026-12-10 首轮备份的大小与 SHA-256，假设仓库位于交接目录下的 `work/`。请从可信的独立记录取得对应包的两个值。直接用待检查文件自己算出的摘要无法判断它是否被替换。

```sh
archive=../outputs/OpenDJI_Disaster_Backup_2026-12-10.zip
bytes=188227326
sha=8416dfe238dba453b00dabfca19270ee113a6b6f1336e032b35b8701886af730
python3 tools/backup-audit/backup_audit.py verify "$archive" --bytes "$bytes" --sha256 "$sha"
python3 tools/backup-audit/backup_audit.py restore "$archive" "$HOME/OpenDJI-drill" --bytes "$bytes" --sha256 "$sha"
```

- `verify` 不写文件。`restore` 会重新校验整包，在全部通过后才创建目标目录。父目录须已存在、可信、无符号链接，演练期间请勿并发修改。目标即使是空目录也拒绝覆盖。
- 工具核对 ZIP 大小和 SHA-256、内部清单一致性、文件集合、大小、CRC 和 SHA-256。拒绝路径穿越、重名、链接和特殊文件。仅支持未加密、未压缩的单根目录 ZIP，根下须有 schema 1 的 `inventory.json` 和按清单顺序追加 inventory 摘要的 `SHA256SUMS.txt`，两者各限 16 MiB。
- 恢复时去掉一层包根目录，保留两份清单，不继承可执行权限。请预留约一个 ZIP 大小的空间。逐文件读回复核，出错时尝试清理本次创建的目录。强制中断或断电可能留下不完整目录。仅以退出码 0 和 `PASS` 为成功，1 表示打包、校验或恢复失败，2 表示命令参数错误。
- 本演练只验证文件内容。报告包不含 Git 历史，也不验证 Git 仓库可用性或设备恢复能力。

## 离线比较两份备份

在 `work/` 根目录运行。此示例使用交接记录中两轮备份各自的可信大小和 SHA-256。比较本地报告包时替换两组路径、大小和摘要。

```sh
python3 -B tools/backup-audit/backup_audit.py diff \
  ../outputs/OpenDJI_Disaster_Backup_2026-12-10.zip \
  ../outputs/OpenDJI_Updated_Lines_Backup_2026-12-11.zip \
  --old-bytes 188227326 --old-sha256 8416dfe238dba453b00dabfca19270ee113a6b6f1336e032b35b8701886af730 \
  --new-bytes 571577443 --new-sha256 c215561218b03360bcc7c457c97489c5a9005f514a87a38a2f922898a197d844
```

两份 ZIP 均通过完整校验后，`diff` 才在标准输出打印一份 JSON，退出码为 0。校验失败时退出码为 1，错误写入标准错误，标准输出为空。比较过程不解压到磁盘。报告可通过 shell 重定向保存到新的 JSON 文件。

- `schema` 为 1，`status` 为 `PASS`。`old` 和 `new` 分别记录文件名、字节数和 SHA-256。
- `counts` 给出仅新包收录（`added`）、仅旧包收录（`removed`）、修改（`modified`）、不变（`unchanged`）的文件数。按清单相对路径精确匹配，同路径按内容 SHA-256 比较。忽略外层目录名和两份根清单，改名分别计入 `removed` 和 `added`。
- `changes` 按路径排序，仅列出有变化的文件。每项含 `path`、`change`、`old_sha256` 和 `new_sha256`，缺失一侧为 `null`。
- `groups` 按首层目录名 `directory` 排序。例如 `a/sub/x.md` 归入 `a`，根文件 `x.md` 归入 `.`。每组的 `presence` 标明收录范围。筛选 `old_only` 或 `new_only` 可找出整组只在旧包或新包出现的情况。`both` 表示两包都有该组，即使组内没有相同路径。全部文件未变的组也会列出。
- 每组 `counts` 的四项分别求和，应与顶层 `counts` 一一相等。核对清单文件数时，旧包用 `removed + modified + unchanged`，新包用 `added + modified + unchanged`。

两轮 Windows 备份收录范围不同。单侧出现的路径或目录只能说明备份范围有差异，无法据此判断远端是否删除了文件、分支或项目。

## 按登记来源核对历史包

在 `work/` 目录运行。每次检查一个 ZIP，先按 `verify` 的标准校验全包，再从同一份只读文件读取捕获摘要。

```sh
scope=tools/backup-audit/scope-2026-12-12.json
python3 -B tools/backup-audit/backup_audit.py coverage \
  ../outputs/OpenDJI_Disaster_Backup_2026-12-10.zip --scope "$scope" \
  --bytes 188227326 --sha256 8416dfe238dba453b00dabfca19270ee113a6b6f1336e032b35b8701886af730
python3 -B tools/backup-audit/backup_audit.py coverage \
  ../outputs/OpenDJI_Updated_Lines_Backup_2026-12-11.zip --scope "$scope" \
  --bytes 571577443 --sha256 c215561218b03360bcc7c457c97489c5a9005f514a87a38a2f922898a197d844
```

JSON 包含 ZIP 和登记表各自的 SHA-256、统计 `counts` 及逐来源记录 `sources`。同名仓库按托管站点和完整的所有者/仓库名区分。GitHub 使用 `bundles/<所有者>_<仓库>.bundle` 和 `git-capture-summary.json`，Codeberg 使用 `codeberg/bundles/<所有者>_<仓库>.bundle` 和 `codeberg/codeberg-summary.json`。仅适用于这两轮历史包的命名和摘要格式。

- `present` 表示清单有对应的非空文件，且捕获摘要中的来源地址、路径、大小和 SHA-256 均吻合。GitHub 还核对 ID、仓库名和记录唯一性。
- `absent` 表示清单中没有该精确路径。不能据此判断其他位置、其他备份或远端仓库的状态。
- `unknown` 表示路径存在，但文件为空、归属证据缺失或互相矛盾。仅 `present` 会列出已归属的 bundle 摘要。

首轮和更新轮分别匹配 9/15 和 4/15。两轮共同缺少六个新增来源的对应路径。退出码 0 表示核对完成，允许存在未收录或无法判定的来源。校验或登记表解析失败时返回 1，不输出 JSON。本命令不验证 Git 对象、引用完整性或实际可恢复性，也不判断文件是否发生变化。

## 测试

合成样本测试使用临时目录，无需真实灾备包。

```sh
python3 -B -m unittest discover -s tools/backup-audit -v
```
