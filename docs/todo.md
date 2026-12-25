### todos

#### priority

- [ ] `std..HashMap`
    - [ ] `Hash` contract + key equality probably thru `Equals` contract (maybe should be intrinsic)
    - [ ] `std..Map` contract (rename the iter adapter `std..Map` to `std..MapIter` in `functional.br` first)
    - [ ] look up `String` keys with a `str`, so lookups don't allocate
    - [ ] later: `std..FlatMap`, `std..InlineMap<K, V, N>`

- [ ] impl `try foo` syntax sugar for `Opt` and `Res` (maybe with `or_return` keyword, but just one of the two)
    - [ ] `Opt` only in fns returning `Opt`, `Res` only in fns returning `Res`; errors convert via `implicit`
    - [ ] error in closures without an explicit return type, at first
    - [ ] test early returns w/ pending dtors, in `match` arms, and in loops

- [ ] `build.br` support: a `build.br` can compile multiple programs each w/ a `Context`
    - [ ] design `std..build..Scheme`: `compt` struct (its def should be intrinsic probably)
        - [ ] targets: root file, exe/lib, import paths, defines, flags, output name
        - [ ] run commands with dependencies, e.g. to compile and link in a C program
    - [ ] evaluate `build.br` in its own `Context`, then copy its `Scheme` into a c++ struct 
    - [ ] make a `bearc_args_t` per target, and compile each in dependency order
    - [ ] inject build values into each target's `std..build..*`, like `-D` does for `std..env..*`
    - [ ] `bearc --build` / `bearc --build .` / `bearc --build path/to/dir` finds `build.br` and uses it instead of normal compilation. also probably allow `-b` = `--build`
    - [ ] `bearc --init` to fill in a `build.br`
    - [ ] `bearc --run` / `bearc -r`  builds and runs
    - [ ] figure out how to have good per-target limited recompilation
    - [ ] bearls: read the `Scheme` from `build.br` directly, or have `--init`/`--build` fill in a `.bearls`
    - [ ] make sure nested `build.br` is easy to work with if desired

- [ ] LLVM 
    - [x] structs (named, anonymous, generic; in memory w/ caller-copy/sret like arrays)
        - [ ] structs crossing the C ABI (SysV/Win64 classification)

- [ ] write gc'd lang in bear
    - [ ] `std/lex` w/ compt based config
    - [ ] `std/parse` w/ compt based config
    - [ ] runtime n stuff

#### function body resolution / runtime eval:

- [ ] closures / `Callable`
    - [x] at first, just non-capturing (besides compt/static values, i.e. all but local runtime variables) 
    - [x] closures are `Callable`
    - [x] `Callable` sugar via `SomeCallable()` automatically desugaring to `SomeCallable.invoke()`
    - [x] deduce return type like how yield types get deduced
    - [ ] eventually, move each capture in unless explicit `&foo` borrow

- [ ] impl proper runtime Exec hashing so parallel match/if-else branches can be hashed and compared for duplicativity

- [ ] better main 
    - [ ] windows: mingw `argv` is in the ANSI code page, use `GetCommandLineW` + convert to UTF-8

- [ ] finalize `extern {}` and `extern C {}` semantics for cross-TU and FFI compilation respectively
    - [ ] hand out errors for C-incompatible functions when under a C abi extern basically w/ generics, etc.
    - [ ] `str` -> C string args (`*char`/`*u8` params) only guarantee a null-term for literals; runtime/sliced `str`s exist now, so restrict the implicit `.@ptr` to literals or add an explicit C string type

- [ ] linker driver invocation improvements
    - [ ] symbol exports: imported definitions are merged across bear objects (`weak_odr`)
        - [ ] objects built w/ different `-D`s/flags can disagree on a merged function; `--build` should keep them consistent
    - [ ] inputs: extra bear objects, user `.o`/`.a` files
    - [ ] ffi: `-L`<dir>, `-l`<name>, `--link-arg` pass-through (libs go after the objects that use them)
    - [ ] runtime: `libbear_rt.a` or whatever, find via `getMainExecutable()` (not `$PATH`)
    - [ ] mingw
        - [x] `-static -static-libgcc`
        - [x] `.exe` naming from the triple
        - [ ] response files (`@args.txt`) once args could pass the ~32K char limit
        - [ ] `-mwindows` for gui programs
    - [ ] shared libs: `-shared`
        - [ ] linux: `-Wl,-soname`, and `-Wl,-rpath,$ORIGIN` for exes that load it
        - [ ] mingw: `-Wl,--out-implib`
    - [ ] cross-compiling
        - [ ] clang: `--target=<triple>` matching the module + `--sysroot`
        - [ ] gcc: different driver thru `$CC`
    - [ ] release
        - [ ] `-Wl,--gc-sections` w/ function/data sections
        - [ ] `-s` to strip
        - [ ] consider: `-fuse-ld=lld`, `-flto`
    - [ ] depends on future decisions: `-pthread`, `-nostdlib -nostartfiles` for freestanding, `-fsanitize=...`

- [ ] std on windows
    - [ ] `Fd`: win CRT `write` returns `int`, so `-> CSSize` misreads `-1`; use `_write`/`i32`, chunks < 2 GiB

- [ ] function purity recording, see TODO in `may_have_side_effects`
    - [ ] automatic detection 
    - [ ] enforce user defined `pure` functions (new keyword)

#### top-level resol / compt improvements / features:

- [ ] tuples/packs
    - [ ] `@slice_struct(tup, start, end)` (end is optional) to slice a struct or anon struct (helpful for pack expansion)

- [ ] `variant` stuff
    - [ ] niches, at least for `Opt`

- [ ] add disambiguating `do foo::<BAR>()` for expr statements

- [ ] `@volatile_load(src)` / `@volatile_store(dst, src)` or maybe just volatile blocks

- [ ] intrinsic atomics (not builtin types but special-cased structs)
    - [ ] use them to lazily allocate the `pthread_mutex_t` in `std..Mutex` on first `lock()` 

- [ ] raw strings via `""" foo """`

- [ ] `@embed_str` to embed bytes of a file. make sure it's within the root file's parent path and also set a size limit. probably 64 MB
    - [ ] use a replacement cpp data structure that isn't strimap for the intern pool cuz:
        - [ ] strimap copies keys into its own arena -> every embed stored twice; point at the interned bytes instead

- [ ] `do {yield foo;}` block exprs 

- [ ] `foo while(cond);` stmts 

#### language server / ContextDatabase stuff

- [x] go-to-def for imported files

- [ ] completions for builtin types

- [ ] later: move bearls into bear repo. clean up code & try to bring over commits 

#### optimizations
- [ ] `hir::Context` ctor that takes a stale context and a list of updated files, and then based on the stale context's files (necessary for above flag and also AST reuse for the future LSP):
```
    for every file in stale context:
        if red: # stale and already marked as such 
            continue 
        if not red && stale: 
            color it and its dependents red
            continue 
        # since it's not stale:
        move file and it's data (buffer, token, ast) from stale context into new context

    delete the stale context and replace it with the new context 
    # note make sure dtor of files inside context properly handle being moved (no double frees, etc.)
```

#### misc. backends
- [ ] `std..target..ARCH`: handle the target arch properly, akin to `std..target..OS`
    - [ ] linux arm64 needs a different `CStat` layout, `O_DIRECTORY`, and `O_NOFOLLOW` in `std/c/platform_dependent/`; for now they're x86-64 only 
    - [ ] if i feel like it: intel macs need annoying `$INODE64` symbols for `stat`/`fstat`/`lstat`

- [ ] get `--target=foo-foo-foo` or whatever working 
- [ ] figure out emscripten backend for online demos
- [ ] C backend for fun

#### ffi
- [ ] automatic extern functions and struct definition exports for static libraries
- [ ] C header parsing -> extern functions

#### tools 
- [ ] cave package-manager
    - run, init, build, check, and other nice-to-haves

- [ ] bear-tree-sitter
    - parser implemented with tree-sitter for complex syntax highlighing 

- [ ] VSCode
    - [x] highlighing, lsp hooks 
    - [ ] basic cave/bearc integration (run button)
    - [ ] eventually include builds of bearls / prompt download

- [ ] Verify/implement debugger compatibility 
    - [ ] variant debug info: gdb is good (`DW_TAG_variant_part`), lldb prints `{}`. emit a C-style union layout, or ship an lldb formatter

#### chores
- [ ] fix highlighting of "\\\\" in bear.nvim
- [ ] tests: 
    - [ ] fix peak broken peak RSS stats on small program perf tests on linux

lexer & parser 
--------------
- [ ] improve numerical literal handling 
    - [ ] fix implicit `NaN` / `inf` shenanigans
    - [ ] probably just replace strtoll and friends with hand-rolled impls 
    - [ ] add binary integer literals `0b1010101` (keeping dec, hex, and float that we currently already have)
    - [ ] set a tkn to TOK_OVERSIZED_INT_ERR if there's no decimal and it's greater than u64 max or less than i64 min
    - [ ] suffixes?
- [ ] issue better diagnostics (in parse_expr) for unterminated string literals
    - [ ] set a special ERR_UNTERM_STR as the token_type when lexing and then report during parsing

hir
---
- [ ] once stdlib is farther along, perhaps use the knowledge of stdlib names and Levenshtein distance to recommend imports on undeclared ids

projects
--------
- [ ] ncurses tetris (minimal LoC), then port to other langs to compare
- [ ] raylib bindings + asteroids-like game (structs crossing w/ C ABI)
- [ ] self-hosted parser
