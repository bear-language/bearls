# bearls

Language server (LSP 3.18, stdio) for [bear](https://github.com/bear-language/bear), built on
`libbearc`'s `ContextDatabase` with diagnostics as you type, quickfixes, go-to-def, and hover.

## Build
Needs CMake >= 3.25, a C++23 compiler, LLVM dev packages, and bear sources at `../bear-lang`
(or `-DBEARC_DIR=/path/to/bear-lang/bearc`).

```bash
cmake -S . -B build -G Ninja && cmake --build build
cmake --install build --prefix ~/.local   # optional install
```

## Usage
Run `bearls -h` to see options.

`initializationOptions`: `importPaths`, `extraArgs` (extra bearc flags), `debounceMs` (default 30).

A `.bearls` file gives the bearc invocation for a project. The files reachable from `args` share one
database, and other files are analyzed on their own with `import-paths` added.

```
cwd = ../..
args = main.br -I lib --warn-cyclic-import # quote args containing spaces (e.g. -DFOO="hi there")
import-paths = lib
```
