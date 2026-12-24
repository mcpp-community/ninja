# ninja 1.13.2-mcpp.2

This branch is ninja v1.13.2 with what is stated here; `src/` is upstream's otherwise.

**Two corrections**, of what happens when a dyndep file is loaded in the middle of a build. Each goes when an upstream
release contains it. The module and the program are built from the same corrected source, and `tests/module.cpp` holds a
graph that runs into each.

- The first commit of ninja-build/ninja#2840, which replaces two iterator loops in `Plan::EdgeFinished` and
  `Plan::NodeFinished` (`src/build.cc`) with index loops. Loading a dyndep file while an edge finishes appends to the
  containers those loops walk, which invalidates their iterators (ninja-build/ninja#2662). `mcpp test --profile asan`
  fails on the graph without it.
- An edge whose record in `.ninja_deps` is missing stays out of date until it has run (`DependencyScan::RecomputeNodeDirty`,
  `src/graph.cc`). A loaded dyndep file has the edges that depend on it visited again, and the second visit, which does
  not look for the record, took such an edge for up to date: what needs its output was started before it had run, or
  the assertion in `Plan::RefreshDyndepDependents` failed where assertions are compiled in.

**A library** (from 1.13.2-mcpp.2): `mcpp.toml` builds `modules/ninja.cppm`, the C++ module `ninja`, and the program
`ninja` from the same sources. `src/` has two statements for it: `g_fatal_handler`, what takes the text of a `Fatal()`
in a program that must not be ended by it, and `g_windows_host`, whether the program runs upon Windows. Upstream decides
the host's paths and quoting when it is compiled; a program built once for several systems, as an ok image, learns its
host when it starts (`mcpplibs.os`). What CMake builds has the value it was compiled for.

## The module

```toml
[dependencies]
mcpplibs.ninja = "1.13.2-mcpp.2"
```

```cpp
import ninja;

auto dir = ninja::BuildDir::Open("target/x86_64-linux-gnu/0123");   // its graph and its two logs, or why not
auto outcome = (*dir)->Build({"bin/app"}, config, status, std::move(runner));
```

It exports ninja's own types under their names in `ninja::`, and `ninja::BuildDir`, which does with them what ninja's
`main` does, without a process of its own and without changing the program's directory:

| `ninja`, started as a program | the module |
|---|---|
| `ninja -C <dir> -f <graph> <goals>` | `BuildDir::Open(dir, {.graph = …})`, `Build(goals, config, status, runner)` |
| `-j`, `-k`, `-v`, `-n`, `--quiet` | `BuildConfig` |
| `-d explain`, `-d keeprsp`, `-d keepdepfile` | `g_explaining`, `g_keep_rsp`, `g_keep_depfile` |
| its children, their output, an interrupt | a `CommandRunner` of the program's |
| `NINJA_STATUS` and the lines it prints | a `Status`; `Reporter` is one with text for its messages |
| `-n`, "no work to do" | `UpToDate(goals)` |
| `-t deps` | `DependenciesOf(goals)` |
| `-t commands` | `EdgesOf(goals)` |
| `-t clean`, `-t cleandead` | `Clean`, `CleanDead` |
| `ninja: fatal: …` and exit status 1 | the text, as the answer of the call |

The logs are the ones the program writes, so a directory may be built by either. Several directories may be built at
once, each by a thread of its own; the `-d` topics are the program's, and so is ninja's pool `console`, which a graph
built beside another does not use. A graph's memory is given back when the process ends, not when its `BuildDir` does,
as ninja has it.

`mcpp test` runs the module's cases (`tests/`); upstream's own are built by `CMakeLists.txt` as before.

## The program's release

`ninja --version` answers the branch's version. The workflow `mcpp-release` builds the five assets published at
xlings-res/ninja under the same version (Windows on ARM64 from 2026-12-20) with CMake.
