# rgs-native

`rgs-native` is a brand-new **C++20 native A/B/C field searcher**.

It does not use Python, SQLite, or a ripgrep subprocess in the default fast path. The core pipeline is:

```text
memory-mapped file -> parallel line scan -> keyword candidate filter -> A/B/C parse -> field match -> in-memory set de-duplication -> streamed output
```

It is designed for three-part records such as:

```text
A:B:C
https://example.com/login:user:pass
https://example.com:8443/path:user:pa:ss
```

The `A` field may be a URL. The parser understands `https://` and common URL ports; the `C` field may contain additional colons.

> Use this tool only on local files and data you are authorized to review. Do not use it for unauthorized data collection, account access, or credential misuse.

---

## Features

- **No Python**: one native C++20 executable.
- Searches de-duplicate matches in memory. Standalone directory de-duplication uses an external merge sort.
- Run `rgs` to choose interactive search, standalone de-duplication, or the browser GUI.
- **Interactive CLI wizard**: Chinese prompts for fast local scanning.
- **Browser GUI**: starts a local `127.0.0.1` web interface.
- **Parse and search on the fly**: no intermediate JSONL or full-result buffering.
- **A/B/C field search**: supports `ANY`, `A`, `B`, and `C`.
- **Table output for B-field searches**: default columns are `A,B,C`.
- **A -> B -> C de-duplication**: only identical `(A,B,C)` triples are removed.
- **URL-aware parser**: supports `https://host/path:B:C` and `https://host:8443/path:B:C`.
- **Parallel scanning**: defaults to the CPU core count.
- **Memory-mapped reads**: reduces copies for large files.
- **CSV/TXT/JSONL outputs**: CSV includes a UTF-8 BOM for Excel compatibility.

---

## Build

Run `rgs --version` to see the build version. Release builds use the Git tag (for example, `v5.7.1`). Direct source builds default to `dev`.

### Linux / macOS

```bash
make
./rgs --self-test
```

or:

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

Manual command:

```bat
g++ -std=c++20 -O3 -DNDEBUG -pthread src\rgs.cpp -lws2_32 -o rgs.exe
rgs.exe --self-test
```

---

## Launch modes

### Default launcher

```bash
./rgs
```

Menu:

```text
1) Interactive fast CLI
2) Standalone de-duplication
3) Browser GUI
q) Quit
```

### Interactive CLI directly

```bash
./rgs --cli
```

### GUI directly

```bash
./rgs --gui
```

The GUI starts a local browser page:

```text
http://127.0.0.1:17627/
```

### Direct scan mode for scripts

```bash
./rgs scan -p ./data -k conapobre --field B -o result.csv --glob "*.txt"
```

---

## Fastest recommended command

Fixed-string B-field CSV output, restricted to text files:

```bash
./rgs scan -p ./data -k conapobre --field B -o result.csv --format csv --columns abc --glob "*.txt" --quiet
```

Output:

```csv
A,B,C
https://mail.sapo.pt/registo/,conapobre,8Le:bD.Sga!hjxw
```

If your `A` field never contains a colon, for example:

```text
host:user:pass
```

use the fastest parser:

```bash
./rgs scan -p ./data -k user --field B -o result.csv --parse simple --glob "*.txt"
```

For URL-based A fields, keep the default parser:

```bash
./rgs scan -p ./data -k user --field B -o result.csv --parse urlpath --glob "*.txt"
```

---

## Examples

### Search the B field

```bash
./rgs scan -p ./data -k alice --field B -o b.csv --glob "*.txt"
```

### Search the A field

```bash
./rgs scan -p ./data -k example.com --field A -o a.csv --glob "*.txt"
```

### Search the C field

```bash
./rgs scan -p ./data -k "bD.Sga" --field C -o c.csv --glob "*.txt"
```

### Search any field

```bash
./rgs scan -p ./data -k kenhub --field ANY -o any.csv --glob "*.txt"
```

### Multiple keywords

```bash
./rgs scan -p ./data -k alice -k bob -k carol --field B -o users.csv --glob "*.txt"
```

### Keyword file

```bash
./rgs scan -p ./data --keyword-file keywords.txt --field B -o result.csv --glob "*.txt"
```

### Full metadata columns

Default `--columns abc` is fastest. Use full columns only when you need source information:

```bash
./rgs scan -p ./data -k alice --field B -o full.csv --columns full --keep-matches --glob "*.txt"
```

Columns:

```text
A,B,C,file,line,source_line,matches
```

### Disable de-duplication

```bash
./rgs scan -p ./data -k alice --field B -o result.csv --no-dedupe
```

### Limit threads

```bash
./rgs scan -p ./data -k alice --field B -o result.csv --threads 8
```

### Limit output rows

```bash
./rgs scan -p ./data -k alice --field B -o result.csv --limit 100000
```

### Skip large files

```bash
./rgs scan -p ./data -k alice --field B -o result.csv --max-filesize 500M
```

### Write a summary JSON

Summary output is off by default to reduce extra I/O. Enable it with:

```bash
./rgs scan -p ./data -k alice --field B -o result.csv --summary summary.json
```

---

## Options

| Option | Description |
|---|---|
| `scan` | direct scan subcommand |
| `--cli` | launch the interactive CLI |
| `--gui` | launch the local browser GUI |
| `-p, --path` | file or directory; repeatable |
| `-k, --keyword` | keyword; repeatable |
| `--keyword-file` | one keyword per line |
| `-o, --output` | output file |
| `--field ANY/A/B/C` | field to search, default `B` |
| `--format csv/txt/jsonl` | output format, default `csv` |
| `--columns abc/full` | `abc` is fastest; `full` includes metadata |
| `--parse urlpath/url/simple` | A/B/C parser |
| `--regex` | use regex; fixed strings are faster |
| `--ignore-case` | ASCII case-insensitive matching |
| `--no-dedupe` | disable A/B/C de-duplication |
| `--keep-matches` | fill the matches column in full output |
| `--glob` | include glob, repeatable |
| `--exclude` | exclude glob or path fragment, repeatable |
| `--max-filesize` | skip large files such as `200M`, `1G` |
| `--limit` | write at most N unique rows |
| `--threads` | worker count, defaults to the CPU core count for search and one for standalone de-duplication |
| `--resume` | save and reuse checkpoints for standalone de-duplication |
| `--temp-dir DIR` | parent directory for standalone sort chunks and checkpoints |
| `--summary` | write summary JSON |
| `--quiet` | quiet mode |
| `--self-test` | run built-in tests |

---

## Standalone de-duplication and resume

The `dedupe` command parses matching files into A/B/C records, sorts them in chunks on disk, then merges the chunks in A, B, C order. It emits one record per distinct triple. The `--memory` option sets the target sort buffer size and defaults to `512M`. All workers share this budget. The scanner and merge readers use bounded sequential buffers. Very long individual lines, the current record from each merge input, and output buffers require additional memory.

Terminal progress updates in place on one line every five seconds and at phase changes. Narrow windows show fewer fields. Redirecting stderr preserves a line per update. Use `--quiet` to suppress progress. Elapsed time and ETA use minutes and seconds from one minute onward, such as `1m 00s`.

The scanner reports input bytes and chunk status. Intermediate merges report each group separately. During final output, the read percentage uses the total serialized chunk bytes. Rows and bytes written measure the generated output. Each chunk record stores an eight-byte length for each of A, B and C, so the chunks can be larger than the original text.

Each standalone run writes a UTF-8 `dedupe-*.log` file beside the executable, including in quiet mode and when launched from another working directory. Sort by modification time to find the latest run. The program displays the full log path at startup unless quiet mode is enabled. Each log records the PID, output path, phase changes and progress at one-minute intervals. If the executable directory is read-only, the program warns and continues deduplicating.

`PUBLISHED` confirms that the result file was committed. `COMPLETED` confirms success and includes the written and duplicate counts. `FAILED` records the phase, error, and whether the result was committed. If the process exits without either final status, check the last progress entry. A log write error produces a warning.

Choose option `2` in the menu or run `./rgs dedupe` for the interactive wizard, which enables checkpoints by default. At the output prompt, enter an existing directory or end a new directory with `/`. The wizard uses `rg_abc_deduped.txt`, `.csv` or `.jsonl` according to the selected format. Enter a full file path to choose a custom name. In scripts, pass `--resume` on the first run.

```bash
./rgs dedupe -p ./data -o deduped.txt --glob "*.txt" --resume
```

After an interruption, run the same command from the same working directory. The job reuses committed scan chunks and completed intermediate merge groups. If interrupted during final output, it restarts the final merge from the saved chunks. Keep the input file list, contents, modification times, and command options unchanged between runs.

Starting in a different directory changes where relative output paths resolve. Enter the saved absolute output path in the wizard or pass it with `-o`. Keep the input paths and `--temp-dir` pointing to their original locations.

Checkpoints live beside the output file, in `deduped.txt.rgs-resume/` for this example. To use a different disk, specify the same `--temp-dir DIR` on both runs. This places the checkpoint in `DIR/deduped.txt.rgs-resume/`. The job removes its chunks and checkpoint files after success.

If you place `--temp-dir` outside the output directory, killing the process during final output can leave a `deduped.txt.tmp.*` file beside the output. You can delete this temporary output after the process exits. The next run uses the checkpoint directory.

## Parser modes

### `urlpath` default

Best for common URL triples:

```text
https://host/path:B:C
https://host:8443/path:B:C
```

### `url`

More general URL-aware parsing.

### `simple`

Fastest parser. It only performs:

```text
split(':', 2)
```

Use it only when the `A` field never contains a colon.

---

## Performance tips

Fastest combination:

```bash
./rgs scan -p ./data -k KEY --field B --format csv --columns abc --parse urlpath --glob "*.txt" --quiet
```

Tips:

1. Prefer fixed strings; avoid `--regex` when speed matters.
2. Use `--glob "*.txt"` to reduce the file set.
3. Keep `--columns abc`; use `--columns full` only when needed.
4. Use `--parse simple` if your data format allows it.
5. Output to a local SSD rather than a network drive.
6. If your dataset has very few duplicates, `--no-dedupe` removes set overhead.

---

## Difference from the previous Python version

The previous Python implementation already had `--abc-ultra`, plain stream parsing, and in-memory de-duplication, but it still had interpreter overhead, object allocation overhead, and subprocess pipe overhead. `rgs-native` scans files directly in C++ and does not call Python, SQLite, or ripgrep by default.

Preserved behavior:

- A/B/C field parsing.
- `ANY/A/B/C` field search.
- B-field table output with A/B/C columns.
- Exact `(A,B,C)` de-duplication.
- CLI and GUI entry points.
