### todos

#### priority

- [ ] linker inputs (`build.br` needs these to link in C programs)
    - [ ] inputs: extra bear objects, user `.o`/`.a` files
    - [ ] ffi: `-L`<dir>, `-l`<name>, `--link-arg` pass-through (libs go after the objects that use them)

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
    - [ ] figure out how to have good per-target limited recompilation (see the stale context ctor in optimizations)
    - [ ] bearls: read the `Scheme` from `build.br` directly, or have `--init`/`--build` fill in a `.bearls`
    - [ ] make sure nested `build.br` is easy to work with if desired

- [ ] LLVM 
    - [x] structs (named, anonymous, generic; in memory w/ caller-copy/sret like arrays)
        - [ ] structs crossing the C ABI (SysV/Win64 classification)

- [ ] tackle the [release plan](rel-plan.md): static `bearc` binaries for linux / macos / windows
    - [ ] set up needed devcontainer stuff + ci/cd probably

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

- [ ] function purity recording, see TODO in `may_have_side_effects`
    - [ ] automatic detection 
    - [ ] maybe later: enforce user defined `pure` functions (new keyword)

#### std

- [ ] `std..HashMap`
    - [ ] key equality thru `Equal`
    - [ ] `Hash` contract: builtins have it intrinsically, other types gain it thru `@all_members_have_contract(Self, Hash)`
        - [ ] a type can customize it by returning a tuple of what to hash, where each element has `Hash`
    - [ ] `Hasher` contract: only needs to know how to hash builtins; arrays/slices/structs/variants are walked generically
    - [ ] `std..Map` contract 
    - [ ] look up `String` keys with a `str`, so lookups don't allocate
    - [ ] later: `std..FlatMap`, `std..SmallMap<K, V, N>`

- [ ] std..SmallArrList

- [ ] language/compiler writing support in bear std
    - [ ] `std/lex` w/ compt based config
    - [ ] `std/parse` w/ compt based config

- [ ] `std..spawn` / `std..Future` take any `Callable`, not just function pointers

- [ ] std on windows
    - [ ] `Fd`: win CRT `write` returns `int`, so `-> CSSize` misreads `-1`; use `_write`/`i32`, chunks < 2 GiB
    - [ ] stdin/stdout/stderr start in text mode, use `_setmode(fd, O_BINARY)`

- [ ] `std..fs`: proper path abstraction

#### top-level resol / compt improvements / features:

- [ ] tuples/packs
    - [ ] `@slice_struct(tup, start, end)` (end is optional) to slice a struct or anon struct (helpful for pack expansion)

- [ ] `variant` stuff
    - [ ] niches, at least for `Opt`

- [ ] `@volatile_load(src)` / `@volatile_store(dst, src)` or maybe just volatile blocks

- [ ] intrinsic atomics (not builtin types but special-cased structs)
    - [ ] use them to lazily allocate the `pthread_mutex_t` in `std..Mutex` on first `lock()` 

- [ ] raw strings via `""" foo """`

- [ ] `@embed_str` to embed bytes of a file. make sure it's within the root file's parent path and also set a size limit. probably 64 MB
    - [ ] use a replacement cpp data structure that isn't strimap for the intern pool cuz:
        - [ ] strimap copies keys into its own arena -> every embed stored twice; point at the interned bytes instead

- [ ] `do {yield expr;}` block exprs 
    - note: this disambiguates `foo::<BAR>();` expr statements

- [ ] `expr while(cond);` stmts 

#### docs 
- [ ] write the language reference
- [ ] write the language intro

#### language server / ContextDatabase stuff

- [ ] completions for builtin types
- [ ] later: move bearls into bear repo. clean up code & try to bring over commits 

#### misc. backend

- [ ] get `--target=foo-foo-foo` or whatever working 
- [ ] `std..target..ARCH`: handle the target arch properly, akin to `std..target..OS`
    - [ ] linux arm64 needs a different `CStat` layout, `O_DIRECTORY`, and `O_NOFOLLOW` in `std/c/platform_dependent/`; for now they're x86-64 only 
    - [ ] if i feel like it: intel macs need annoying `$INODE64` symbols for `stat`/`fstat`/`lstat`
    - [ ] set pointer_size_bytes / register_size_bytes properly in `hir::Context` once target is impl'd

- [ ] linker driver invocation improvements
    - [ ] symbol exports: imported definitions are merged across bear objects (`weak_odr`)
        - [ ] objects built w/ different `-D`s/flags can disagree on a merged function; `--build` should keep them consistent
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

- [ ] figure out emscripten backend for online demos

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

#### lexer & parser
- [ ] improve numerical literal handling 
    - [ ] fix implicit `NaN` / `inf` shenanigans
    - [ ] probably just replace strtoll and friends with hand-rolled impls 
    - [ ] add binary integer literals `0b1010101` (keeping dec, hex, and float that we currently already have)
    - [x] oversized integer literal error when greater than u64 max
    - [ ] same for less than i64 min
    - [ ] suffixes?
- [ ] issue better diagnostics (in parse_expr) for unterminated string literals
    - [ ] set a special ERR_UNTERM_STR as the token_type when lexing and then report during parsing

#### projects
- [ ] simple minimal interpreter
- [ ] ncurses tetris (minimal LoC), then port to other langs to compare
- [ ] full gc'd scripting lang
- [ ] raylib bindings + asteroids-like game (structs crossing w/ C ABI)
- [ ] self-hosted parser

#### optimizations
- [ ] `hir::Context` ctor that takes a stale context and a list of updated files, and then based on the stale context's files (necessary for `build.br` limited recompilation and also AST reuse for the future LSP):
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
