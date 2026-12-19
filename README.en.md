# logcommenter
[中文](README.md) | English

A C++ source logging tool based on **Clang / LibTooling**: it can both **comment out marked (`pengtest`) log statements in one click** and **inject type-aware observation logs for a selected variable**. The CLI emits **1-based JSON TextEdit**, which editors/scripts can apply directly (`applyEdit`), or the CLI can write to disk with `--write`.

![CI](https://github.com/javenleeCH/logcommenter/workflows/CI/badge.svg)
[![Release](https://img.shields.io/github/v/release/javenleeCH/logcommenter)](https://github.com/javenleeCH/logcommenter/releases)

## What problem it solves

During development you often add temporary logs and then have to remove them in bulk before shipping; when debugging you want to drop an observation log right at a variable or a line, look at it, and then take it back out. logcommenter turns both of these into reversible, semantics-aware source rewrites:

1. **`--comment`**: automatically comments out the log statements (function calls + `cout/cerr/clog` streams) that carry the marker (default `pengtest`, customizable via `--marker`) — it comments, it does not delete, so it is reversible. Passing a directory to `--file` processes it recursively in batch.
2. **`--inject`**: injects one line of observation log for the selected variable, automatically generating a type-aware print expression; `--template` customizes the log form (spdlog/printf/cerr, etc., with `{var}/{expr}/{type}` placeholders).
3. **`--strip`**: **removes whole lines** of injected observation logs by the `"[obs]` marker convention (including commented-out observation lines; friend-injected declaration/definition lines carry a `// [obs-friend]` marker and are removed too); pure text, no compile_commands needed, directory batch supported — together with `--inject` it forms an "add observation → remove observation" closed loop, with byte-for-byte restoration after strip. Code on the same line that the observation line carried away (when the injection point falls before a later statement on the same line) is spliced back into the original line by **concatenating deletion**; trailing comments/whitespace stay on the original declaration line — the closed loop also holds for real-world code shapes (trailing comments, multiple statements on one line).

Key design: **the CLI only analyzes by default and outputs JSON TextEdit; it does not write files back**. Whether to apply the edits is up to the caller (an editor / a script) via `applyEdit` — the analysis tool and the editor are decoupled. Only when `--write` is passed explicitly does the CLI rewrite the target files directly (including cross-file friend headers), with semantics identical to applyEdit.

## Latest CLI

```
Usage:
  logcommenter --inject --file <path> --var <name> [--position line:col]
      [--compile-commands <compile_commands.json>] [--friend]
  logcommenter --inject --file <path> --position <line:col>
      [--compile-commands <compile_commands.json>] [--friend]
  logcommenter --comment --file <path|dir> [--compile-commands <compile_commands.json>]
      [--marker <str>]
  logcommenter --strip --file <path|dir>
  logcommenter --mcp
  logcommenter --prewarm --file <path> --compile-commands <compile_commands.json>
  logcommenter --version

Options:
  --inject / --comment        Action: inject observation log / comment marked logs
  --strip                     Action: remove observation log lines (by the "[obs]
                              marker convention; pure text, no compile_commands
                              needed; directories supported)
  --mcp                       stdio JSON-RPC server mode (MCP): inject/comment/
                              strip/stats tools, resident index + AST cache (LRU)
                              for explored TUs, multiple targets in one pass; CLI
                              usage unchanged
  --file PATH                 Source file to process; may be a directory for
                              --comment/--strip (recursive batch; files with no
                              compile_commands entry fall back to text mode)
  --marker STR                comment: log marker string (default pengtest)
  --template STR              inject: observation log template, {var}/{expr}/{type}
                              placeholders (default: built-in std::cout form;
                              should keep the "[obs] prefix)
  --var NAME                  inject: name of the variable to observe
  --position LINE:COL         inject: cursor position (1-based, optional; hits
                              the declaration or a reference)
  --friend                    inject: when the object is not streamable with <<
                              and its type is a user-modifiable non-template
                              class, inject a friend operator<< declaration into
                              the class and append the non-inline definition to
                              the end of the current main file (prints private
                              members one by one; needs explicit user
                              confirmation, modifies the class's header).
                              Namespaced classes get the definition wrapped back
                              into the same namespace; a missing <ostream> include
                              in the header is added automatically; local classes
                              are skipped; the injected lines carry a
                              // [obs-friend] marker so --strip can remove them
  --write                     Apply the produced edits directly to the target
                              files (including cross-file friend headers); JSON
                              is still printed to stdout for verification; exit
                              code 1 on write failure
  --compile-commands PATH     path to compile_commands.json (omit to probe upward
                              from --file's directory)
  --prewarm                   synchronously build the PCH precompiled-header cache
                              (<compile_commands>.logc-pch) and exit 0; the next
                              --inject/--comment then hits PCH directly (no edits
                              emitted; exit 2 if --file or --compile-commands is
                              missing). Intended for CI / editor startup / pre-warming
                              a heavy-template project before the first interaction
  --version                   print the version and exit (version comes from CMake
                              project(VERSION); MCP serverInfo uses the same source)
  --help                      help
```

`--compile-commands` may be omitted: `compile_commands.json` is probed upward from `--file`'s directory (nearest first; an error is reported if none is found).

**Graceful degradation (plan §6.1)**: an unreadable/corrupt `compile_commands.json` or a clang parse failure (stale flags, missing headers, syntax errors, etc.) **no longer aborts the operation** — it degrades to template logs (`--inject` emits address-form `[obs] var (ptr)=...`; `--comment` adds `// ` to marked lines as plain text), prints the reason plus a "degraded" warning to stderr (an MCP warning content item), and exits 0. If the fallback itself fails (no target / unreadable source), it still errors. Behaviour change: these cases previously exited 1.

`--inject` locates its target with **either `--var` (by name)** or **`--position` (by cursor position)**. Example output:

```json
{ "file": "src/sample.cpp",
  "edits": [ { "range": { "start": {"line":10,"col":101}, "end": {"line":10,"col":101} },
               "text": "\n  std::cout << \"[obs] total=\" << total << std::endl;" } ] }
```

TextEdit semantics: `start == end` is a pure insertion, the text is inserted **before** the character at `(line,col)` (1-based, `col = line length + 1` is the end of the line); `start < end` is a range replacement (`--strip`'s whole-line deletion is a range replacement with empty `text`). The injection point is after the declaration statement (including `;`) with **end-of-line convergence** — trailing comments/whitespace stay on the original declaration line (col 101 above is the end of that line), the observation line does not carry them away, so `--strip` restores the bytes exactly; after applying, the result is valid C++.

### Observation capabilities

- **Basic types** (`int/float/double/bool/char*/std::string/pointers`, etc.): printed directly with `<<`. Type determination goes through the AST (`QualType`), not string guessing: function pointers print the target address rather than bool, `char16_t` prints by code unit, scoped enums are cast to their underlying type.
- **STL containers** (`vector/deque/list/set/map/unordered_*`, etc.): a content-printing expression is generated (range-for concatenation `[a, b, c]`, maps print `key: value`), nested containers expand two levels; the first injection automatically adds `#include <sstream>`.
- **Objects / complex types** (not directly streamable with `<<`): member-level expansion comes first — an IIFE prints the public data members one by one (`{a: 1, b: [2, 3]}`; container members get content printing, arrays print the address of the first element, bit-fields are read directly), without touching headers or injecting friends; with no public members or more than 16 members it falls back to printing the address `(const void*)&var` + type name, so there is always observation output. With an explicit `--friend` the friend declaration is still injected into the class and all members (including private ones) are printed; namespaced classes get the definition wrapped back into the same namespace, a missing `<ostream>` include in the header is added automatically, local classes are skipped, and the injected lines carry `// [obs-friend]` so `--strip` can remove them.
- **`--position` hits a declaration or a reference**: the cursor only needs to be on the variable-name token — no need to type the name — the core scenario of an editor right-click "Add observation log".
- **Expression-level observation** (`--position` on `obj.field` / `p->field` / `arr[i]` / `*p`): an observation line is inserted after the innermost simple statement containing the expression, printing the expression's source text (type-aware exactly as above; container members get content printing too). Only pure lvalues that are safe to re-evaluate are observed (no calls, assignments, increment/decrement or overloaded operators); a position on a variable token still takes the variable path (resolved to the declaration); with several candidates at the same position the innermost one wins; no friend injection, and non-streamable types fall back to the address.
- **Insertion position and idempotency**: the observation statement is inserted after the declaration statement (including `;`) with end-of-line convergence — trailing comments/whitespace stay on the original declaration line (`--strip` restores byte-for-byte); for declarations in a `for/if/switch` header the observation is inserted at the beginning of the loop/branch body; repeated injection for the same variable is skipped automatically, never stacked.
- **Scope**: function-local variables (inserted after the declaration) and function parameters (inserted at the beginning of the function body) are supported; global variables / class static members are only supported when `--position` hits a reference (inserted at the beginning of the function body containing the reference), plain `--var` cannot locate a global observation point; when an object is not streamable with `<<` and is a user-modifiable non-template class, `--friend` injects a friend declaration into the class and appends the non-inline definition to the end of the current main file, printing private members one by one (streamable members are read directly, the others print `type@address`, non-streamable bit-fields are skipped).

## Architecture

```
src/
├── logengine/              # Pure logic layer, zero Clang dependency, unit tests compile anywhere
│   ├── format_table.*      # QualType → observation expression (streamable / address fallback)
│   ├── text_edit.*         # 1-based TextEdit struct + JSON serialization
│   ├── json.*              # Minimal JSON parsing/serialization (carries the MCP protocol, zero deps)
│   ├── compile_index.*     # Offset index + persistent cache (.logc-idx)
│   └── args.*              # CLI argument parsing (--var / --position / --mcp)
├── clang/
│   ├── engine_clang.*      # Common entry: runClangEngine dispatch + shared prepareEngine + argument sanitizing/fallback
│   ├── engine_match.cpp    # AST matching and edit production: Observer/matcher/finalizeEdits/ClangTool path
│   ├── engine_pch.cpp      # PCH precompiled-header cache + resource-dir probing + buildPchCache
│   ├── engine_session.cpp  # MCP session: resident index + ASTUnit LRU cache (memory budget)
│   ├── engine_internal.h   # Internal shared declarations of the engine layer (not public API)
│   ├── ops.*               # File/directory-level operations (batch comment / strip), shared by CLI and MCP
│   ├── mcp_server.*        # MCP stdio server (JSON-RPC 2.0, inject/comment/strip/stats tools)
│   └── type_format.*       # AST type classification → observation expression (container content printing)
├── main.cpp                # CLI entry (--mcp switches to server mode)
└── sample.cpp              # E2E sample (pengtest logs + object/basic-type variables)
```

### Locating within seconds in a 1GB compile_commands

A large monorepo's `compile_commands.json` can reach 1GB. logcommenter **never loads it whole**:

- At build time a **single streaming scan** (chunked reads, memory decoupled from file size) generates a `file → (offset, length)` index, persisted as `.logc-idx`;
- At query time it `seek + read`s a **single** entry's compile arguments via the index; normalized path matching goes through a prebuilt lookup table (O(log n), no per-entry linear normalization);
- `.logc-idx` is invalidated by an mtime+size double check: if `compile_commands.json` is unchanged, the rescan is skipped.

**Performance gate** (CI core job, `tools/bench_big_cc.py`): synthesizes 300MB / 500,000 MSVC-style entries and asserts upper bounds on cold scan, cache round-trip, single-entry lookup time and peak RSS. Measured (local Windows machine, v0.6.0 compact index): 100MB / 170k entries build 0.44s, save 0.20s, load 0.23s, single-entry lookup 0.043ms, peak RSS **54MB**; 300MB / 500k entries build 1.31s, save 0.58s, load 0.70s, lookup 0.043ms, peak RSS **156MB** (down from 437MB, -64%).

### PCH acceleration for heavy template headers

Heavy template headers such as vulkan/glm/STL make single-file parsing take 8s+ easily. logcommenter uses a **PCH precompiled-header cache** to bring repeated parsing down to under 3s:

- First run: parses normally while **silently building the PCH in the background** (does not interrupt the current operation);
- Later runs: hit the `<compile_commands.json>.logc-pch/<hash>/` cache (the hash covers the clang version, compile arguments and the directive-level preamble — any change rebuilds it automatically);
- On a PCH mismatch (a dependency header was modified, etc.) the cache is dropped automatically and it parses raw; the result is unaffected; delete `.logc-pch` to force a rebuild.

Measured (Vulkan tutorial project, vulkan.hpp + glm + glfw, 55,000 lines of template headers in total): cold 8.3s → warm 2.7s.

**`--prewarm` pre-warming**: the first cold parse of a heavy-template TU still takes seconds and competes with the background PCH build for CPU. `logcommenter --prewarm --file <src> --compile-commands <cc>` builds the PCH synchronously and exits 0 (no edit output); the next `--inject`/`--comment` then takes the warm path directly. The automatic background PCH build is also lowered in priority (Windows `BELOW_NORMAL_PRIORITY_CLASS` / POSIX `nice(10)`) so it competes less with foreground parsing (synthetic heavy TU: concurrent first parse 2.2s → ~2.0s, no-background baseline ~1.6s; `--prewarm` 1.65s followed by inject 0.60s). The first call in a `--mcp` session benefits from pre-warming too; later calls hit the AST cache directly (0.034s).

### MCP server mode (`--mcp`): resident AST, skipping repeated parse+match

Per-phase timing (`LOGC_TIMING=1`) shows **88–92% of the time is spent in clang parsing the main file + AST matching**, while index/lookup/setup total <60ms. PCH can only speed up "parsing", but observing the same file repeatedly (agent loops, interactive debugging) still requires a re-parse every time. `--mcp` turns the tool into a **stdio JSON-RPC (MCP) server**: the process stays resident and the ASTs of explored TUs are kept alive in memory, so subsequent calls **only re-run the matcher** and parsing is skipped entirely.

- **Protocol**: MCP stdio transport (JSON-RPC 2.0, line-delimited framing), `initialize` / `tools/list` / `tools/call` / `ping`; stdout carries only protocol messages, logs/timing go to stderr. Four tools: `inject` / `comment` / `strip` / `stats`; the first three mirror the CLI (`file`, `compile_commands`, `marker`, `template`, `friend`, `write`…; `compile_commands` may be omitted and is probed as in the CLI), returning the same 1-based TextEdit JSON. When `tools/call` carries `params._meta.progressToken`, one `notifications/progress` is sent immediately and then one per second while the engine runs (cold parses of heavy TUs can take seconds); without a token nothing is sent. `stats` takes no arguments and returns session counters: cached AST entries / cap / estimated cost / memory budget, hits / misses, evictions, successful parses, fallbacks, resident indexes (for tuning `LOGC_AST_CACHE_MB` and diagnosing cache misses on heavy-template projects).
- **Degradation**: an unreadable/corrupt `compile_commands` or a parse failure in the session also degrades to template logs (a `warning: ...已降级...` content item plus the TextEdit JSON), never `isError`.
- **Multiple targets in one pass**: `inject` accepts `vars: ["a","b",…]` and `positions: ["10:8",…]` (positions take priority); one engine run produces all edits — the CLI form needs one process per variable.
- **AST cache (LRU)**: key = absolute file path + hash of the sanitized compile arguments + main file mtime/size; any change rebuilds it (clang has no incremental Sema, so a modified file must be re-parsed — the same model as clangd); capacity defaults to 8 TUs, tunable via `LOGC_AST_CACHE_MAX` (0 = disabled); **memory budget `LOGC_AST_CACHE_MB` (default 2048, 0 = unlimited)** — cost is estimated from the RSS difference before and after parsing; when over budget, entries are evicted from the LRU tail, so large heavy-template projects do not lose control of memory. The index is resident as well (invalidated by the mtime+size double check). Only explored files are held; there are no background tasks.
- **Measured** (sample.cpp, local Windows machine): cold call 0.92s → cache hit **0.026s** (~35×); on heavy-template TUs the gain scales linearly with parse time (after a hit, an 8s-class TU is down to the matcher's milliseconds). A reproducible heavy-TU benchmark, `tools/bench_parse.py` (80 synthetic template headers / 960 template classes): cold 1.77–2.18s (machine-load dependent) → warm PCH 0.56–0.58s → MCP AST cache hit **0.034s**; `--prewarm` 1.65s followed by first inject 0.60s.
- **CLI form unchanged**: without `--mcp` it is still a short-lived process (start → parse → return → exit); server mode is an explicit opt-in by the caller; if ASTUnit construction fails it automatically falls back to the ClangTool path that is exactly the same as the CLI's. Regression: `tools/e2e_mcp.py` (CI ast job, all three platforms).

Integration example (MCP client configuration):

```json
{ "mcpServers": { "logcommenter": {
    "command": "logcommenter", "args": ["--mcp"] } } }
```

More complete client/editor integration notes are in [docs/MCP_CLIENTS.md](docs/MCP_CLIENTS.md) (configuration, tool arguments, progress notifications, `stats` tuning, the `--prewarm` workflow); a minimal runnable client example is [examples/mcp_smoke.py](examples/mcp_smoke.py).

## Building

Requires **LLVM/Clang 23.1.3**. A prebuilt static LLVM/Clang toolchain is provided as a release asset (see `toolchain.yml`); `tools/fetch_llvm.sh` downloads it and modern CMake's `find_package` consumes it, so **LLVM is no longer compiled from source every time**. The simplest way is to run the build script directly; you can also configure manually by preset.

```bash
# Linux/macOS: one-step script (auto fetch prebuilt LLVM + build + test)
./build.sh            # Release (default)
./build.sh debug      # Debug: downloads Debug LLVM with -g, can step into LLVM/Clang library internals

# Windows: build.bat (windows-msvc, needs a vcvarsall/msvc-dev-cmd environment, includes Git bash)
build.bat             # Release
build.bat debug       # Debug

# Manual steps (Linux, release as an example):
bash tools/fetch_llvm.sh                 # download and extract to .toolchain
cmake --preset unix-default \
  -DLLVM_DIR="$PWD/.toolchain/lib/cmake/llvm" \
  -DClang_DIR="$PWD/.toolchain/lib/cmake/clang"
cmake --build build/unix-default --target logcommenter -j$(nproc)

# Manually download the Debug LLVM (to .toolchain-debug, with -g symbols + LLVM source tree)
bash tools/fetch_llvm.sh "" "" debug
# or LOGC_LLVM_BUILD_TYPE=debug bash tools/fetch_llvm.sh
# The debug asset contains the LLVM source tree (.toolchain-debug/llvm-src) for debugger source mapping:
#   gdb :  set substitute-path <build machine source root> /path/to/.toolchain-debug/llvm-src
#   lldb: settings set target.source-map <build machine source root> /path/to/.toolchain-debug/llvm-src

# If LLVM is already installed on the machine, just export LLVM_DIR/Clang_DIR, no download needed
# Pure-logic core (no Clang dependency, fast, always green): skip LLVM, build unit tests only
cmake --preset unix-default -DLOGCOMMENTER_BUILD_AST=OFF
cmake --build build/unix-default --target logcommenter_tests -j$(nproc)
./build/unix-default/logcommenter_tests

# When the release asset cannot be pulled behind a proxy / self-signed certificate, let the fetch script skip TLS verification:
LOGC_DISABLE_SSL=1 bash tools/fetch_llvm.sh
```

Build options:

| Option | Description |
|---|---|
| `LOGCOMMENTER_BUILD_AST` | ON=build the AST engine + CLI (needs LLVM/Clang); OFF=only the pure-logic core |
| `LLVM_DIR` / `Clang_DIR` | Point to the CMake config of the prebuilt/local LLVM (`lib/cmake/llvm`, `lib/cmake/clang`) |
| `LOGC_DISABLE_SSL` (env var) | =1 makes the fetch script skip TLS verification when downloading the asset (proxy / self-signed certificate environments) |
| `LOGC_LLVM_BUILD_TYPE` (env var) | `debug` makes the fetch script download the Debug LLVM into `.toolchain-debug` (with -g symbols + source tree) |

> The prebuilt toolchain is built manually by `toolchain.yml` (`build_type` selects `release`/`debug`, one build each),
> uploaded to the `toolchain-llvm-<ver>` release asset; CI / release only consume the **release** build (stable gate);
> the **debug** build is only for stepping into LLVM internals locally and is never used by the gate.

## Testing / CI

- **Unit tests** (`logcommenter_tests`): 106 cases / 3717 checks, covering type normalization and --template rendering, TextEdit, the offset index, CLI arguments (--marker/--strip/--template/--mcp/--version), compile_commands auto-discovery, writing edits to disk (file_apply, including range deletion and overlap rejection), strip (including concatenating deletion for trailing code on the same line / IIFE depth tracking / CRLF), the inject→strip round trip (byte-for-byte restoration property test over 500 random samples), the PCH directive-level preamble and MCP protocol JSON (parsing/serialization/\u surrogate pairs/malformed rejection). There are also engine-level unit tests (`logcommenter_engine_tests`, 25 cases / 123 checks: compile-argument sanitizing / PCH path keys / resource-dir probing / single-entry db / text fallback / degradation semantics / strip ops).
- **GitHub Actions** (`.github/workflows/ci.yml`):
  - `core` job: pure logic, zero Clang dependency, three platforms (Ubuntu/Windows/macOS), fast and always green; Linux additionally runs the **performance gate** (`tools/bench_big_cc.py`: streaming scan/cache/lookup time and peak RSS assertions on a 300MB synthetic compile_commands) and the **coverage gate** (gcovr, `src/logengine` line coverage ≥ 85, measured 91.8%);
  - `ast` job: downloads the prebuilt static LLVM toolchain (release) + `find_package` build + E2E smoke — covering `--version`, comment / inject(var) / inject(position) / the multi-line and idempotency semantics of both comment and inject, and including the on-disk check that "the source is still parseable after applying the TextEdit + re-injection is idempotent" (`tools/e2e_apply_check.py`); runs the B-group system tests on all three platforms (`tools/e2e_bgroup.py`: real operator<< probe / friend / container content printing / member-level expansion / expression-level observation / custom marker / directory batch / strip byte-restore closed loop / custom template / auto-adding the include when iostream is missing / PCH equivalence / fallback for missing entry, unreadable db and parse failure); runs MCP mode E2E on all three platforms (`tools/e2e_mcp.py`: protocol handshake / AST cache-hit speedup / stats tool / multiple targets in one pass / write+strip closed loop / writing a big file with a cached AST / progress notifications / session degradation / error protocol); Linux additionally runs the **`src/clang` coverage gate** (gcovr over the same build instrumented with `--coverage`, after all unit tests and E2E; **lines 85.5% (1366/1598), functions 96.9%**, gate ≥ 80).
- **Toolchain build** (`.github/workflows/toolchain.yml`, manually triggered, `build_type` selectable release/debug): builds, installs and packages the static LLVM/Clang and uploads it to the `toolchain-llvm-<ver>` release asset.

## Real-project validation (skia-python / Skia)

Ran the full inject → idempotency → strip closed loop on the Skia bundled with skia-python (**3347 clang-cl compile_commands entries, 10.3MB**) and the pybind11 binding layer (45 MSVC cl.exe entries) (measured on a local Windows machine):

| Metric | Measured |
|---|---|
| Cold start (build index + raw-parse the GPU heavy-header TU `GrPipeline.cpp`) | 1.9s (3.6s on the first cold disk read) |
| Warm index + PCH hit | 0.76s |
| Index file `.logc-idx` | 304KB (2.9% of the source db) |
| Single-entry lookup (relative-path db, absolute-path query) | 0.2ms |
| Single-file inject (Skia core/gpu TU, no PCH hit) | 1.3–1.8s |
| Cold parse of a binding-layer pybind11 TU (cl.exe driver) | 7.7s |
| Directory-level strip (4 files in batch) | 31ms |

Per-phase timing (`LOGC_TIMING=1`, GrPipeline.cpp): **88–92% is in clang parsing the main file + AST matching** (raw parse 1715ms / PCH hit 675ms); index build 46ms, cache load 11ms, single-entry lookup 0.2ms, the remaining setup/teardown <100ms in total. The only optimization levers are PCH and parsing itself.

- Targets covered `int` / `SkPixmap` objects (address fallback) / `vector<const char*>` / `vector<int>` (container content printing IIFE + auto-added `<sstream>`); after stripping everything, **byte-for-byte restoration** and **0 new edits** on re-injection.
- Larger sample (20 TUs sampled evenly, covering ports/gpu/core/effects/sksl/scene graph/sample apps): **all 18 injectable targets passed inject → idempotency → strip byte-for-byte restoration**; single-file inject 0.6–2.3s (median 1.15s, no PCH hit). The candidate variables of the remaining 2 were class members rather than function-local variables, and the engine correctly returned 0 edits.
- Three P0s exposed by the real project and already fixed:
  1. The observation line used `std::cout` but the Skia TU did not include `<iostream>` → it did not compile after apply. The engine now automatically adds `#include <iostream> // [obs-auto]` (same mechanism as `<sstream>`), and strip removes the automatic include as well. Regression: E2E group O.
  2. The gn-generated db is all relative paths, so absolute-path queries fell into the per-entry seek+read linear fallback (~100ms/query). The index build now precomputes absolute normalized keys (index v4, the `"a"` field is persisted), and lookup takes 0.2ms. Regression: `index_read_relative_file_via_directory` unit test.
  3. The auto-added include used to go "after the last `#include` in the whole file", but `SkFontMgr_win_dw.cpp` has another include at EOF (for an inline definition) → `<iostream>` was placed after all the code, it did not compile after apply, and the idempotency check failed with it. Now only the last include of the **file-header include block** (before the first real code line) is used. Regression: the group O fixture has a trailing include at the end of the file.

## Release

See `.github/workflows/release.yml` for the release flow: **Linux x64 / Windows x64 / macOS arm64** download the prebuilt LLVM (release) static toolchain, build logcommenter, produce platform-prefixed zips and attach them to the release tag. The latest capabilities such as `--inject --position` are defined by the release binaries.

> macOS (arm64) is backed by the prebuilt toolchain asset from `toolchain.yml` with `platform=macos` (`llvm-clang-macos-arm64-<ver>.zip`); both the `ast` job and the release cover it. Intel Macs need a separate x86_64 toolchain.

### Distribution channels

- **GitHub Releases**: Linux x64 / Windows x64 / macOS arm64 zip assets (CLI + clang resource headers); extract and run `logcommenter`.
- **scoop** (Windows): manifest at `contrib/scoop/logcommenter.json` (with autoupdate, following releases automatically). Install: `scoop install https://raw.githubusercontent.com/javenleeCH/logcommenter/main/contrib/scoop/logcommenter.json`.

> The VSCode extension and the MCP registry listing files were removed on 2026-12-17; only the CLI and `--mcp` server mode are maintained.

## Roadmap

- **Private member observation**: `--friend` is implemented: injects a `friend operator<<` declaration into the class, appends the non-inline definition to the end of the current main file, and prints private members one by one (streamable members are read directly, the others print `type@address`). Namespaced classes get the definition wrapped back into the same namespace with a qualified type name; a missing `<ostream>` include in the header is added automatically; local classes (C++ does not allow defining a local class's friend outside the class) skip friend injection and fall back to member-level expansion. The injected declaration/definition lines carry a `// [obs-friend]` marker, so `--strip` removes them with byte-for-byte restoration. Limitation: the definition is only written into the current main file, other TUs only see the in-class declaration; using that `operator<<` across TUs requires linking the current TU as well, otherwise the definition is missing.
- **Container/member-level semantic observation**: STL container content printing and member-level expansion for custom types are implemented (AST type classification, `src/clang/type_format.*`; expansion only takes public members, private ones need `--friend`); member printing for friend injection goes through the same AST classification. Remaining directions: a real `operator<<` probe for container elements (elements are currently only classified by AST), recursive member expansion (nested custom types currently print the address).
