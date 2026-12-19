### todos

#### priority

- [ ] add more stuff like `filter` to `functional.br`

- [ ] `@assert` at runtime like `@panic`, but only reaches cg in debug

- [ ] `@todo` has the same behavior as panic w/ different messages

- [ ] tests: add std tests to fuzz, fix test-perf `no usable hir samples`

- [ ] add `[val; N]` syntax for initializing arrays

- [ ] default args for functions (only compt default values are allowed)
    - [ ] use in combination with the implicit variants to allow std containers to be new'd with an optional reference to an allocator
    - [ ] figure out potential issues with how these interact w/ generic deduction

- [ ] `gen_args_to_str` elides args when they match the default param values (cleaner lints!)

- [ ] fix realloc stupidity in `Allocator` contract and implementers

- [ ] add `AnyAllocator` which works with, well, any allocator (makes it so containers can be of the same concrete type but have different alloc strategies). basically, given `AnyAllocator`, just have an internal opaque ptr filled via `AnyAllocator..new::<T has Allocator + Default>()`, the same as `Self..default()` and `AnyAllocator..from::<T has Allocator>(value_of_type_T)` where the value is moved into (basically a type erased `Box` inside of `AnyAllocator`)

- [ ] make imports take an expr and make that expr solve to a compt str. this trivializes conditional compilation. will run this before the rest of resol so the `prior_diag_cnt`/`post_diag_cnt` trick will be needed to give good help here for issues likely related to this.
    - [ ] compt target query `@target_os` or just a `std..target..OS` builtin that the compiler sets in Context

- [ ] pass env vars into `std..env..*` via `-DFOO=bar`. also consider allowing `--forward-env` to send all of env to bearc's Context within `std..env..*`

- [ ] consider adding `build.br` support which basically builds a baby context w/ some predefined variables to defines things like import files/import paths, root files, run commands (with dependencies, for say compiling and linking to a C program), etc. 
    - [ ] make sure the baby context uses smaller starting arena sizes, etc. (ideally)
    - [ ] add a `bearc --init` to fill in a build.br as well (this should make a `.bearls` files)
    - [ ] use the `build.br` system instead of normal compilation via `bearc --build` (this should also fill in a `.bearls` file appropriately)
    - [ ] directory wise as well (find `build.br`) `bearc --build` / `bearc --build .` / `bearc --build path/to/dir`
    - [ ] make sure nested `build.br` is easy to work with if desired

- [ ] LLVM 
    - [x] structs (named, anonymous, generic; in memory w/ caller-copy/sret like arrays)
        - [ ] structs crossing the C ABI (SysV/Win64 classification)
        - [ ] generics: readable, distinct names for instantiated types and functions; right now conflicts are possible, probably try to do something with canonical names to fix this

#### function body resolution / runtime eval:

- [ ] closures / `Callable`
    - [x] at first, just non-capturing (besides compt/static values, i.e. all but local runtime variables) 
    - [x] closures are `Callable`
    - [x] `Callable` sugar via `SomeCallable()` automatically desugaring to `SomeCallable.invoke()`
    - [ ] eventually, move each capture in unless explicit `&foo` borrow
    - [ ] deduce return type like how yield types get deduced

- [ ] impl proper runtime Exec hashing so parallel match/if-else branches can be hashed and compared for duplicativity

- [ ] ranges
    - [ ] `.start` / `.end` access for builtin ranges `...` and `...=`, figure out how to handle inclusivity here

- [ ] better main 
    - [ ] windows: mingw `argv` is in the ANSI code page, use `GetCommandLineW` + convert to UTF-8
    - [ ] juicy? or maybe just a bit juicy

- [ ] finalize `extern {}` and `extern C {}` semantics for cross-TU and FFI compilation respectively
    - [ ] hand out errors for C-incompatible functions when under a C abi extern basically w/ generics, etc.
    - [ ] `str` -> C string args (`*char`/`*u8` params) only guarantee a null-term for literals; once runtime/sliced `str`s exist, restrict the implicit `.@ptr` to literals or add an explicit C string type
    - [ ] scrap the `import C "foo.h";` construct or have it automatically translate-c (halfway between old/new Zig)

- [ ] linker driver invocation improvements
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
    - [ ] `print`: win CRT `write` returns `int`, so `-> CSSize` misreads `-1`; use `_write`/`i32`, chunks < 2 GiB
    - [ ] `write_all`: retry on `EINTR` (needs portable `errno`)
    - [ ] C `stdout`/`stderr` aren't portable symbols; needs target query or `extern C` link names

- [ ] type-erased sink for `std..fmt`
    - [ ] `struct Sink { *mut void ctx; fn(*mut void, [&]char) write; }`, w/ `.sink()` on `String`, `BufWriter<N>` (fd, flushes when full), and a stack-only `FixedBuf` (truncates)
    - [ ] `format_into` writes to a `Sink` instead of a duck-typed `W` (one indirect call per write, no per-sink instances)
    - [ ] `fmt..print`/`println` = stack `BufWriter` + `format_into` + `flush` (still one `write` per print, no heap); `format`/`String..from_fmt` stay as wrappers
    - [ ] `contract Format { mt fmt(&mut Sink out, &Spec spec); }` for user types, w/ a pad helper for types that ignore the spec
    - [ ] write errors: `BufWriter` records them and `flush()` reports (until variants are lowered)
    - [ ] move printability from `String has From<T>` to `Format` (keep `From<T>` for conversions)

- [ ] function purity recording, see TODO in `may_have_side_effects`
    - [ ] automatic detection 
    - [ ] enforce user defined `pure` functions (new keyword)

#### top-level resol / compt improvements / features:

- [ ] tuples/packs
    - [ ] `@slice_struct(tup, start, end)` (end is optional) to slice a struct or anon struct (helpful for pack expansion)
    - [x] `foo(args...)` to expand tuples into args (purely hir level), parser needs to know that `...` + `)` means pack expand. encode this as a flag in fn call ast node

- [ ] `@str(ptr, len)`, ctor for `str`

- [ ] `variant` stuff
    - [ ] niches, at least for `Opt`
    - [ ] impl `try foo` syntax sugar for `Opt` and `Err`

- [ ] `@volatile_load(src)` / `@volatile_store(dst, src)`

- [ ] intrinsic atomics (not builtin types but special-cased structs)
    - [ ] use them to lazily allocate the `pthread_mutex_t` in `std..Mutex` on first `lock()` 

- [ ] raw strings via `""" foo """`

- [ ] `@embed_str` to embed bytes of a file. make sure it's within the root file's parent path and also set a size limit. probably 64 MB
    - [ ] use a replacement cpp data structure that isn't strimap for the intern pool cuz:
        - [ ] strimap copies keys into its own arena -> every embed stored twice; point at the interned bytes instead

#### language server / ContextDatabase stuff

- [ ] move bearls into bear repo. clean up code & try to bring over commits 

- [ ] better Span queries: index Span -> Exec and Span -> Type when `ctx.register_spans` is set
    - [ ] registration lives entirely in the emplacers (`emplace_exec`, `emplace_compt_exec`, `register_exec`, `emplace_type`), Context owns all the state
        - skip generated spans and skip while diagnostics are disabled (speculative solves), so do the diagnostic toggle bullet first
    - [ ] one entry per span, keyed by `{FileId, start, len}` -> `{id, compt_dirty, generic_dirty}`
        - memory is bounded by distinct source spans, no matter how many generic instances / compt evals
    - [ ] on emplace:
    ```
        if span not in index:
            insert {id}
        else if new is compt:
            mark compt_dirty   # compt re-eval (compt fib, loops, etc.)
        else:
            mark generic_dirty # runtime bodies are solved once per def, so this is an instantiation
    ```
        - no type comparisons, a second emplacement is enough to mark dirty
    - [ ] on query: lazily flatten into a sorted per-file vec and reuse the `scope_for_span` search (innermost containing span)
        - dirty entries -> `value depends on compt/generic parameters` instead of a concrete type

- [ ] member access go-to-defintions

- [ ] better type queries -> good enough for `replace with canonical type` code actions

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
- [ ] generic args should only need layout if the instance holds them by value (`struct Node {Loop::Node l;}` w/ `struct Loop<T> {*T t;}` is wrongly circular)

projects
--------
- [ ] ncurses tetris (minimal LoC), then port to other langs to compare
- [ ] raylib bindings + asteroids-like game (structs crossing w/ C ABI)
- [ ] self-hosted parser
