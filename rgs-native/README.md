# rgs-native

`rgs-native` 是一个 C++20 本地文件工具，支持 A/B/C 检索、独立去重和按行分割 TXT。

它不再使用 Python，不使用 SQLite，也不再默认调用 ripgrep。核心检索路径是：

```text
内存映射文件 -> 并行按行扫描 -> 候选关键词过滤 -> A/B/C 解析 -> 指定字段匹配 -> 内存 set 去重 -> 流式写出
```

适合处理这种三段式文本：

```text
A:B:C
https://example.com/login:user:pass
https://example.com:8443/path:user:pa:ss
```

`A` 可包含域名、协议、端口和路径，`B` 可为邮箱或普通文本，`C` 可包含更多冒号。每行独立解析。

> 本工具仅用于本机、授权范围内的数据审计、日志整理与安全测试。请勿用于未授权的数据收集、账号访问或凭据滥用。

---

## 主要特性

- **无 Python**：单个 C++20 原生可执行文件。
- 检索时用内存集合去重，独立目录去重时用外部归并排序。
- 直接运行 `rgs` 可选择检索、独立去重、浏览器 GUI 或 TXT 分割。三个任务都能指定输出目录。
- 可执行文件旁的 `rgs-summary.log` 汇总每次任务的结果，另有每次运行的进度日志。
- **CLI 交互式向导**：选择 CLI 后继续用中文向导输入参数。
- **浏览器 GUI**：选择 GUI 后启动本地 `127.0.0.1` Web 界面。
- **边解析边检索**：不先生成中间文件，不先攒全量结果。
- **A/B/C 任意字段检索**：支持 `ANY`、`A`、`B`、`C`。
- **B 字段检索输出表格**：默认输出 `A,B,C` 三列。
- **按 A -> B -> C 去重**：只有完整 `(A,B,C)` 都一致才视为重复。
- **URL 友好解析**：支持 `https://host/path:B:C`、`https://host:8443/path:B:C`。
- **多线程扫描**：默认使用 CPU 核数。
- **内存映射读取**：大文件扫描减少复制开销。
- **CSV/TXT/JSONL 输出**：`csv` 默认写 UTF-8 BOM，方便 Excel 打开。

---

## 编译

可用 `rgs --version` 查看版本。Release 构建使用 Git 标签（如 `v5.9.0`），直接从源码编译默认显示 `dev`。

### Linux / macOS

```bash
make
./rgs --self-test
```

或：

```bash
./build_linux.sh
```

### CMake

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
./build/rgs --self-test
```

### Windows MinGW

```bat
build_windows_mingw.bat
```

也可以手动编译：

```bat
g++ -std=c++20 -O3 -DNDEBUG -pthread src\rgs.cpp -lws2_32 -lshell32 -o rgs.exe
rgs.exe --self-test
```

---

## 启动方式

### 默认启动菜单

```bash
./rgs
```

会出现：

```text
1) CLI 交互式极速检索
2) 独立交互式去重
3) GUI 浏览器界面
4) TXT 按行分割
q) 退出
```

### 直接进入 CLI 交互式

```bash
./rgs --cli
```

### 直接进入 GUI

```bash
./rgs --gui
```

GUI 会启动本地服务并打开浏览器：

```text
http://127.0.0.1:17627/
```

### 直接参数模式，适合批处理

```bash
./rgs scan -p ./data -k conapobre --field B -o result.csv --glob "*.txt"
```

---

## 输出目录、文件名和格式

三个任务都可以通过 `--output-dir` 指定输出目录，目录不存在时会自动创建。向导中先填目录，再填文件名或分片前缀。浏览器页面可切换任务，分别填写输出目录并预览文件名。相对路径从启动程序时的工作目录算起。

```bash
./rgs scan -p ./data -k station --output-dir ./results/search -o stations.jsonl
./rgs dedupe -p ./data --glob "*.txt" --output-dir ./results/unique -o readings.txt --resume
./rgs split -p ./results/unique/readings.txt --size 500M --output-dir ./results/parts
```

检索默认输出 `rg_abc_results.csv`，独立去重默认输出 `rg_abc_deduped.txt`。向导中只填 `csv`、`txt` 或 `jsonl` 可使用默认主文件名。命令行可单独用 `-o` 指定完整文件路径，配合 `--output-dir` 时 `-o` 只填文件名。

检索和去重根据 `.csv`、`.txt` 或 `.jsonl` 推断格式。新建的无扩展名文件会补上后缀，指定 `--format` 会调整已知后缀。若自动改名会覆盖已有文件，需明确填写目标文件名。原有断点沿用已记录的路径。完整列请选 CSV 或 JSONL。TXT 每行一条记录，按选定的列用冒号连接。

### 检索输出列

`--field` 选择在哪一列查找，`--columns` 选择写出哪些列。命令行、向导和浏览器都支持 `a`、`b`、`ab`、`abc`（默认）和 `full`。输入 `A,B` 或 `A、B` 等同于 `ab`。独立去重仍支持 `abc` 和 `full`。

```bash
./rgs scan -p ./readings -k station --field B --columns ab --format txt --output-dir ./results
```

上例生成 `results/rg_ab_results.txt`，每行仅写 `A:B`。选 CSV 时表头为 `A,B`，选 JSONL 时每个对象仅含 A 和 B。完整的三列仍是判断重复的依据，只有 C 不同的两行会分别保留。

检索摘要里的 `lines_read` 统计实际读取行数，`candidate_lines` 统计进入解析的候选行数，`skipped_candidates` 表示其中解析失败的行数。固定关键词会先筛选候选行，正则模式会解析全部已读行。

## 独立 TXT 分割

菜单选 `4`、直接运行 `./rgs split` 或在 GUI 中选择「TXT 分割」。输入可以是去重后生成的单个 TXT 或包含多个 TXT 的目录。分割只读源文件，无需关键词，也不会解析、排序或再次去重。

```bash
./rgs split -p ./readings.txt --size 1.5G --output-dir ./parts --prefix readings
./rgs split -p ./reports --size 500M --output-dir ./parts
./rgs split -p ./reports --no-recursive --size 500M --prefix monthly
```

- `--size` 默认 `1G`，纯数字按字节。`K`、`M`、`G`、`T` 按 1024 进位，也接受 `512MB`、`64MiB` 等写法。
- 默认在源文件旁创建 `readings_split`，依次写入 `readings.part000001.txt`、`readings.part000002.txt` 等。已有同前缀分片时停止并提示更换目录或前缀。空文件生成零份。
- 目录模式默认递归处理 `.txt` 文件，扩展名不区分大小写。`--no-recursive` 只处理当前层。输出目录默认建在输入目录旁，例如 `reports_split`。不能与输入目录相同。若输出位于输入目录内，程序会跳过该子树。遍历时跳过符号链接、Windows 目录联接和程序的临时目录。
- 每个源文件保留相对目录，独立从 `part000001` 编号。例如 `reports/一月/记录.txt` 会生成 `parts/一月/记录.part000001.txt`。加上 `--prefix monthly` 后，分片名为 `monthly_记录.part000001.txt`。写入前检查整批分片名，遇到冲突则停止。`--summary` 的 JSON 含 `files` 数组，逐个列出源文件、输出位置、字节数、分片数和超长行数。
- 每份在大小上限内尽量容纳完整行。单行超过上限时独占一份，并计入 `oversized_lines`。保留空行、原始顺序、`LF`、`CRLF`、单独的 `CR` 和末尾没有换行的最后一行。
- 按字节保留原文，支持 UTF-8 和带 BOM 的 UTF-16、UTF-32。BOM 只在原位置出现。按文件名顺序以二进制方式拼接可还原源文件。
- 分割先在输出目录的 `.rgs-split.tmp.*` 子目录中暂存，确认源文件大小和修改时间未变后再提交。强制退出可能留下暂存目录或部分分片。分割没有断点续跑，重试前请确认旧任务已退出并使用空目录。

## 任务汇总与进度

检索、去重、分割都在**可执行文件所在目录**写 UTF-8 日志，独立于输出目录和工作目录。`--quiet` 只隐藏进度和完成提示。即使没有指定 `--summary`，仍会记日志。

- `rgs-summary.log` 每次任务结束追加一行。`COMPLETED` 表示成功，`FAILED` 记录失败阶段、原因和结果是否已经提交。每行还包含时间、耗时、输出位置、字节数、行数或分片数及详细日志路径。
- `scan-*.log`、`dedupe-*.log`、`split-*.log` 从 `START` 开始记录阶段切换和每分钟的进度。`PUBLISHED` 表示结果已经提交。若进程退出且没有结束记录，可查看最后一条进度。程序目录不可写时会警告。
- `--summary FILE` 可另外输出本次任务的 JSON 统计。程序会单独报告结果已经写好、但后续摘要写入失败的情况。
- 浏览器和终端按阶段刷新进度。关闭浏览器页面后，只要后台程序仍在运行，任务就会继续。可用汇总日志确认最终结果。

## 最快推荐命令

固定字符串、B 字段、CSV 三列表格、限定 txt 文件：

```bash
./rgs scan -p ./data -k conapobre --field B -o result.csv --format csv --columns abc --glob "*.txt" --quiet
```

输出：

```csv
A,B,C
https://mail.sapo.pt/registo/,conapobre,8Le:bD.Sga!hjxw
```

如果你的 A 字段绝对不会包含冒号，例如严格是：

```text
host:user:pass
```

可以使用最快解析器：

```bash
./rgs scan -p ./data -k user --field B -o result.csv --parse simple --glob "*.txt"
```

如果 A 字段是 URL，默认推荐：

```bash
./rgs scan -p ./data -k user --field B -o result.csv --parse urlpath --glob "*.txt"
```

---

## 常用示例

### 搜索 B 字段

```bash
./rgs scan -p ./data -k alice --field B -o b.csv --glob "*.txt"
```

### 搜索 A 字段

```bash
./rgs scan -p ./data -k example.com --field A -o a.csv --glob "*.txt"
```

### 搜索 C 字段

```bash
./rgs scan -p ./data -k "bD.Sga" --field C -o c.csv --glob "*.txt"
```

### 任意字段搜索

```bash
./rgs scan -p ./data -k kenhub --field ANY -o any.csv --glob "*.txt"
```

### 多关键词

```bash
./rgs scan -p ./data -k alice -k bob -k carol --field B -o users.csv --glob "*.txt"
```

### 关键词文件

```bash
./rgs scan -p ./data --keyword-file keywords.txt --field B -o result.csv --glob "*.txt"
```

`keywords.txt`：

```text
alice
bob
example.com
```

### 输出完整元数据

默认 `--columns abc` 只输出三列。

需要文件名、行号、原始行、匹配关键词时：

```bash
./rgs scan -p ./data -k alice --field B -o full.csv --columns full --keep-matches --glob "*.txt"
```

输出列：

```text
A,B,C,file,line,source_line,matches
```

### 关闭去重

```bash
./rgs scan -p ./data -k alice --field B -o result.csv --no-dedupe
```

### 限制线程数

```bash
./rgs scan -p ./data -k alice --field B -o result.csv --threads 8
```

### 限制输出条数

```bash
./rgs scan -p ./data -k alice --field B -o result.csv --limit 100000
```

### 跳过大文件

```bash
./rgs scan -p ./data -k alice --field B -o result.csv --max-filesize 500M
```

### 写 summary JSON

单次 JSON 摘要默认关闭。可用 `--summary` 指定路径。

```bash
./rgs scan -p ./data -k alice --field B -o result.csv --summary summary.json
```

---

## 参数说明

| 参数 | 说明 |
|---|---|
| `scan` | 直接参数模式子命令 |
| `--cli` | 直接进入中文 CLI 交互式 |
| `--gui` | 启动本地浏览器 GUI |
| `-p, --path` | 文件或目录，可重复 |
| `-k, --keyword` | 关键词，可重复 |
| `--keyword-file` | 一行一个关键词 |
| `--output-dir DIR` | 三个任务通用，自动创建目录 |
| `-o, --output` | 检索或去重的文件名或路径。分割时表示目录 |
| `split` | 分割单个 TXT 或一个目录中的所有 TXT |
| `--no-recursive` | 分割目录时只处理当前层 |
| `-s, --size` | 分片大小上限，默认 `1G` |
| `--prefix` | 分片文件名前缀，默认使用原文件主名 |
| `--field ANY/A/B/C` | 要检索的字段，默认 `B` |
| `--format csv/txt/jsonl` | 检索默认 `csv`，独立去重默认 `txt` |
| `--columns` | 检索支持 `a/b/ab/abc/full`，独立去重支持 `abc/full` |
| `--parse urlpath/url/simple` | 三段式解析器 |
| `--regex` | 使用正则，通常比固定字符串慢 |
| `--ignore-case` | ASCII 忽略大小写，略慢 |
| `--no-dedupe` | 关闭 A/B/C 去重 |
| `--keep-matches` | full 输出时写 matches，略慢 |
| `--glob` | 包含 glob，例如 `*.txt`，可重复 |
| `--exclude` | 排除 glob 或目录片段，可重复 |
| `--max-filesize` | 跳过大文件，例如 `200M`、`1G` |
| `--limit` | 最多写出 N 条唯一结果 |
| `--threads` | 线程数，检索默认使用 CPU 核数，独立去重默认使用 1 个线程 |
| `--resume` | 在独立去重时保存并使用断点 |
| `--temp-dir DIR` | 独立去重时存放临时分块和断点的父目录 |
| `--summary` | 写 summary JSON |
| `--quiet` | 静默运行 |
| `--self-test` | 运行内置测试 |

---

## 解析模式

### `urlpath` 默认推荐

检索和去重使用相同的字段边界。以下三行的 B 都是 `reports@example.test`，C 都是 `time:10:20`。

```text
example.test:reports@example.test:time:10:20
example.test:8080:reports@example.test:time:10:20
https://[2001:db8::1]:8443/a:b:reports@example.test:time:10:20
```

只有两个冒号时直接拆成三段。冒号更多时，程序会跳过开头的协议、方括号包围的 IPv6 地址和可识别的端口，保留原文中的 `https\://` 等写法。路径、查询参数或片段中也含冒号时，优先用两侧有冒号的邮箱形式定位 B。邮箱只用作拆分提示，B 不含 `@` 也可以正常处理。

纯文本没有转义规则时，部分记录存在歧义。例如 `example.test:23:time:10` 中，默认把 `23` 识别为端口。若你的 A 确定不含冒号，且 `23` 应属于 B，请选 `simple`。可用 JSONL 直接核对 A、B、C 三列。旧版建立的断点会沿用旧版解析规则。新建任务才使用新规则。

### `url`

为旧命令保留。新建任务使用与 `urlpath` 相同的规则。

### `simple`

最快，只做：

```text
split(':', 2)
```

仅适合 A 字段不包含冒号的格式，例如：

```text
host:user:pass
```

---

## 性能建议

最快组合：

```bash
./rgs scan -p ./data -k KEY --field B --format csv --columns abc --parse urlpath --glob "*.txt" --quiet
```

建议：

1. 优先使用固定字符串，不用 `--regex`。
2. 用 `--glob "*.txt"` 限定文件类型。
3. 默认 `--columns abc`，需要溯源时再用 `--columns full`。
4. 能使用 `--parse simple` 时会更快。
5. 输出到 SSD，本地磁盘比网络盘更快。
6. 数据极大且重复极少时，`--no-dedupe` 可以进一步减少内存 set 开销。

---

## 与旧 Python 版的区别

旧 Python 版已经做过 `--abc-ultra`、plain stream、内存 set 去重等优化，但仍然有 Python 解释器、对象分配和子进程管道开销。`rgs-native` 直接用 C++ 原生扫描文件，默认不再调用 Python、SQLite 或 ripgrep。

保留的行为：

- A/B/C 字段解析。
- `ANY/A/B/C` 任意字段检索。
- B 字段检索输出 A/B/C 表格。
- 按 `(A,B,C)` 精确去重。
- CLI 和 GUI 两种入口。

---

## 输出格式

### CSV

默认带 UTF-8 BOM，Excel 友好。

```csv
A,B,C
https://example.com/login,user,pass
```

### TXT

一行一个 A:B:C，无表头。

```text
https://example.com/login:user:pass
```

### JSONL

```json
{"A":"https://example.com/login","B":"user","C":"pass"}
```

## 独立去重和断点续跑

独立去重会解析匹配文件中的 A/B/C 记录，将排好序的分块写入磁盘，再归并并按 A、B、C 顺序输出。只有三个字段都相同才算重复。`--memory` 控制排序分块的目标内存用量，默认 `512M`。所有工作线程共享这个预算。程序以小缓冲区顺序读取输入和归并分块。超长单行、每个归并输入的当前记录和输出缓冲还会占用额外内存。

终端中的进度每 5 秒原地更新一行，阶段切换时立即刷新。窄窗口会精简字段，重定向标准错误会逐行保留进度记录。`--quiet` 可关闭显示。已用时间和预计剩余时间满一分钟后显示为 `1m 00s`。

扫描显示输入文件的读取进度和分块状态。中间归并按组显示进度。最终回写的「分块已读」显示已处理和待处理的分块总字节数，「已写」显示实际生成的结果行数和大小。分块为 A/B/C 三个字段各存一个 8 字节长度，因此分块总量可能超过原始 TXT 大小。

检索和去重都按物理行解析，每条记录的 A、B、C 来自同一行。识别 `LF`、`CRLF` 和单独的 `CR`，跨缓冲区的长行会拼完整再解析。空行、缺少分隔符等无效行会跳过，独立去重在 `skipped_lines` 中单独计数。去重仍会按整条记录排序，`full` 列保留所选记录的原始行号和原文。

菜单选 `2` 或运行 `./rgs dedupe` 可打开独立去重向导，默认启用断点续跑。命令行从第一次运行起就带上 `--resume`。

```bash
./rgs dedupe -p ./data -o deduped.txt --glob "*.txt" --resume
```

中断后，在原工作目录再次运行同一条命令。程序会复用已保存的扫描分块和已完成的中间归并组。如果在最终输出阶段中断，程序会从已保存的分块重新归并写出最终文件。续跑期间请保持输入文件列表、内容、修改时间和命令参数一致。

从其他目录启动时，相对输出路径会指向新位置。可在向导的「输出目录」或命令行的 `-o` 中填写断点记录的原输出文件完整路径。输入路径和 `--temp-dir` 也应指向原位置。

断点目录默认位于输出文件旁。上例使用 `deduped.txt.rgs-resume/`。如需放在其他磁盘，在首次运行和续跑时指定同一个 `--temp-dir DIR`，此时断点位于 `DIR/deduped.txt.rgs-resume/`。任务成功后会自动清理其中的分块和断点文件。

如果把 `--temp-dir` 放在输出目录之外，强制终止最终写出过程可能会在输出文件旁留下 `deduped.txt.tmp.*`。进程退出后可以删除这个临时输出文件，续跑仍使用断点目录。

## 编译

Linux：

```bash
g++ -std=c++20 -O3 -DNDEBUG -pthread rgs-native/src/rgs.cpp -o rgs
./rgs --self-test
```

Windows 交叉编译：

```bash
x86_64-w64-mingw32-g++ -std=c++20 -O3 -DNDEBUG \
  -static -static-libgcc -static-libstdc++ \
  rgs-native/src/rgs.cpp -o rgs-windows-x64.exe -lws2_32 -lshell32
```

---

## 注意事项

- `--ignore-case` 是 ASCII 忽略大小写，适合 URL、邮箱、用户名、ASCII 关键词。
- `--regex` 使用 C++ 标准库正则，灵活但不是最快路径。
- GUI 是本地浏览器 GUI，只监听 `127.0.0.1`，不会主动联网。
- 大量结果写 CSV 时，磁盘写入速度可能成为瓶颈。
