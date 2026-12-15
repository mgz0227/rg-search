# rgs-native

`rgs-native` is a C++20 tool for A/B/C field search, standalone de-duplication and line-preserving TXT splitting.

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

The `A` field can contain a host, scheme, port and path. `B` can hold an email address or ordinary text. `C` may contain more colons. Each line is parsed independently.

> Use this tool only on local files and data you are authorized to review. Do not use it for unauthorized data collection, account access, or credential misuse.

---

## Features

- **No Python**: one native C++20 executable.
- Searches de-duplicate matches in memory. Standalone directory de-duplication uses an external merge sort.
- Run `rgs` to choose search, standalone de-duplication, the browser GUI or TXT splitting. All three tasks accept an output directory.
- Each task writes a detailed log and appends its outcome to `rgs-summary.log` beside the executable.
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

Run `rgs --version` to see the build version. Release builds use the Git tag (for example, `v5.9.0`). Direct source builds default to `dev`.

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
g++ -std=c++20 -O3 -DNDEBUG -pthread src\rgs.cpp -lws2_32 -lshell32 -o rgs.exe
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
4) Split TXT at line boundaries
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

## Output directories, names and formats

All three tasks create the directory specified by `--output-dir`. The wizard accepts a directory followed by a filename or prefix. In the GUI, each tab keeps its own settings and previews the output name. Relative paths use the working directory where you started the program.

```bash
./rgs scan -p ./data -k station --output-dir ./results/search -o stations.jsonl
./rgs dedupe -p ./data --glob "*.txt" --output-dir ./results/unique -o readings.txt --resume
./rgs split -p ./results/unique/readings.txt --size 500M --output-dir ./results/parts
```

The default names are `rg_abc_results.csv` for search and `rg_abc_deduped.txt` for de-duplication. In the wizard, enter just `csv`, `txt` or `jsonl` to keep the default stem. On the CLI, use `-o` for a full path or combine `--output-dir` with `-o` and a filename.

The tool infers the format from `.csv`, `.txt` or `.jsonl`. It adds an extension to new extensionless names and adjusts known extensions to match an explicit `--format`. If this adjustment would overwrite an existing file, enter that filename explicitly. Existing checkpoints retain their recorded paths. Choose CSV or JSONL for full metadata. TXT joins the selected columns with colons and writes one record per line.

### Search output columns

`--field` selects where to search. `--columns` controls the output. The CLI, wizard and browser support `a`, `b`, `ab`, `abc` (default) and `full`. The CLI also accepts `A,B` for `ab`. Standalone de-duplication supports `abc` and `full`.

```bash
./rgs scan -p ./readings -k station --field B --columns ab --format txt --output-dir ./results
```

This produces `results/rg_ab_results.txt` with `A:B` on each line. CSV has the header `A,B`. Each JSONL object contains only A and B. De-duplication still compares all three fields, so two rows differing only in C both remain in the output.

Search summaries report all lines read in `lines_read`, the number passed to the parser in `candidate_lines` and failed parses in `skipped_candidates`. Fixed keywords filter candidates before parsing. Regex searches parse every line read.

## Standalone TXT splitting

Choose menu option `4`, run `./rgs split` for the wizard or select the TXT tab in the GUI. Select a single TXT file or a directory of TXT files after de-duplication. Splitting reads the originals without parsing, sorting or removing records.

```bash
./rgs split -p ./readings.txt --size 1.5G --output-dir ./parts --prefix readings
./rgs split -p ./reports --size 500M --output-dir ./parts
./rgs split -p ./reports --no-recursive --size 500M --prefix monthly
```

- `--size` defaults to `1G`. Bare numbers mean bytes. `K`, `M`, `G` and `T` are powers of 1024. Forms such as `512MB` and `64MiB` also work.
- The default directory is `readings_split` alongside the input. Files are named `readings.part000001.txt`, `readings.part000002.txt` and so on. Existing parts with the same prefix stop the job. An empty input produces zero parts.
- Directory mode includes `.txt` files at any depth, ignoring case in the extension. Use `--no-recursive` for the top level only. The default output is a sibling directory such as `reports_split`. The input and output directories must differ. Traversal skips the selected output subtree, symbolic links, Windows junctions and temporary work directories.
- Each file retains its relative directory and starts at `part000001`. For example, `reports/January/notes.txt` produces `parts/January/notes.part000001.txt`. With `--prefix monthly` the name becomes `monthly_notes.part000001.txt`. A name conflict stops the batch before writing any parts. The `files` array in the optional JSON summary records each source, destination, byte count, part count and number of oversized lines.
- Each part holds as many complete lines as fit. A single oversized line gets its own part and counts toward `oversized_lines`. The tool preserves blank lines, ordering, LF, CRLF, lone CR and an unterminated final line.
- UTF-8 and BOM-marked UTF-16/32 inputs retain their original bytes, including the original BOM position. Concatenating the parts in filename order in binary mode restores the original.
- Parts are staged under `.rgs-split.tmp.*` in the output directory until input size and modification time have been checked. Forced termination may leave staging files or partial results. Splitting has no resume mode. Confirm the old process has stopped and retry in an empty directory.

## Task history and progress

All three tasks write UTF-8 logs beside the executable regardless of the working directory, output directory, `--quiet` or optional `--summary` setting.

- `rgs-summary.log` receives one line per finished task. `COMPLETED` marks success. `FAILED` includes the phase, reason and publication status. Each entry includes time, duration, output, byte and row or part counts, and the detailed log path.
- Each `scan-*.log`, `dedupe-*.log` or `split-*.log` records `START`, phase changes and progress every minute. `PUBLISHED` confirms that the result was committed. If the process exits without a final status, inspect the last progress entry. Log write errors produce a warning.
- `--summary FILE` writes a separate JSON report for that run. If writing the report fails after publication, the result remains available.
- Terminal and GUI progress follow the current phase. Closing the page leaves an active job running while the server process stays open.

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

The default `--columns abc` writes the three fields. Choose full columns to include source information.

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

Per-task JSON is optional. Use `--summary` to choose its path.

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
| `--output-dir DIR` | create and use this directory for any of the three tasks |
| `-o, --output` | file name or path for search and de-duplication, directory for split |
| `split` | split a single TXT file or all TXT files in a directory |
| `--no-recursive` | split only the top level of a directory |
| `-s, --size` | target part size, default `1G` |
| `--prefix` | part filename prefix, defaults to the input stem |
| `--field ANY/A/B/C` | field to search, default `B` |
| `--format csv/txt/jsonl` | default `csv` for search, `txt` for de-duplication |
| `--columns` | `a/b/ab/abc/full` for search, `abc/full` for de-duplication |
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

Search and de-duplication parse each physical line independently. LF, CRLF and lone CR are recognized, including across buffer boundaries. Blank or malformed lines are skipped and counted as `skipped_lines` during de-duplication. Sorting moves entire records together. Full columns retain the selected source line and line number.

Choose option `2` in the menu or run `./rgs dedupe` for the interactive wizard, which enables checkpoints by default. In scripts, pass `--resume` on the first run.

```bash
./rgs dedupe -p ./data -o deduped.txt --glob "*.txt" --resume
```

After an interruption, run the same command from the same working directory. The job reuses committed scan chunks and completed intermediate merge groups. If interrupted during final output, it restarts the final merge from the saved chunks. Keep the input file list, contents, modification times, and command options unchanged between runs.

Starting in a different directory changes where relative output paths resolve. Enter the saved absolute output path in the wizard or pass it with `-o`. Keep the input paths and `--temp-dir` pointing to their original locations.

Checkpoints live beside the output file, in `deduped.txt.rgs-resume/` for this example. To use a different disk, specify the same `--temp-dir DIR` on both runs. This places the checkpoint in `DIR/deduped.txt.rgs-resume/`. The job removes its chunks and checkpoint files after success.

If you place `--temp-dir` outside the output directory, killing the process during final output can leave a `deduped.txt.tmp.*` file beside the output. You can delete this temporary output after the process exits. The next run uses the checkpoint directory.

## Parser modes

### `urlpath` default

Search and de-duplication use the same field boundaries. Each of these lines has `reports@example.test` in B and `time:10:20` in C.

```text
example.test:reports@example.test:time:10:20
example.test:8080:reports@example.test:time:10:20
https://[2001:db8::1]:8443/a:b:reports@example.test:time:10:20
```

Two colons give a single possible split. With more colons, the parser skips a leading scheme, bracketed IPv6 address and recognizable port. It preserves spelling such as `https\://`. When a path, query or fragment contains colons, a colon-delimited email address helps locate B. B can also contain ordinary text.

Unescaped text can be ambiguous. For example, `example.test:23:time:10` treats `23` as a port. If A never includes a colon and `23` belongs in B, choose `simple`. Use JSONL to check the three fields individually. Resuming an older checkpoint keeps its original parser. New jobs use the updated rules.

### `url`

Kept for existing commands. New jobs use the same rules as `urlpath`.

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
