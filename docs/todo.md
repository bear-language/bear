### todos

#### priority

- [ ] break up `cstd.br` into components

- [ ] parse `mut &var foo;` and give a readable error in HIR resolve_type

- [ ] consider having `^mut` follow the same inner-mut enforcing rules as `&mut`

- [ ] contract improvements
    - [ ] `try_satisfy_contract` needs to take a bool flag to diag or not, `has` diags but `@has_contract` doesn't.
    - [ ] always allow types to automatically "gain" contracts if asked (i.e. `T has Foo` or `@has_contract(T, Foo)`) they can satisfy satisfy it (regardless of explicit satisfaction)
        - only eval this once and track with OptTombId -> none = not checked, tomb = checked and failed, some = checked and has
    - [ ] requires clauses: single boolean predicates in a contract 
        - `contract Foo requires some_predicate_expr {}` 
        - make sure to pass the checked type thru `Self` to the predicate on satisfaction check
    - [ ] add `@all_members_have_contract(Foo)` which works on all types (non-agregates just return whether they themselves have it)
        - good use example(`Send`/`Sync`): `contract Send requires @all_members_have_contract(Send)` -> this example will be a tiny bit tricky getting around circular def issues (although its fairly easy)
    - [ ] better implicit `Default` for structs (i.e. when `{}` is legal since all members have explicit initializers)
    - [ ] allow `struct Foo has !Bar` to allow for opting out of contracts, internally just set the contract state as OptTombId::tomb

- [ ] add `@is_instance(Foo::<"meow">)` using parser trick (scoped_id, gen_args) then check if an instantiation exists w/o actually attempting one

- [ ] make imports take an expr and make that expr solve to a compt str. this trivializes conditional compilation. will run this before the rest of resol so the `prior_diag_cnt`/`post_diag_cnt` trick will be needed to give good help here for issues likely related to this.

- [ ] improve IdHashMap impl, (make it a templated c++ impl)

- [ ] pass env vars into `std..env..*` via `-DFOO=bar`. also consider allowing `--forward-env` to send all of env to bearc's Context within `std..env..*`

- [ ] consider adding `build.br` support which basically builds a baby context w/ some predefined variables to defines things like import files/import paths, root files, run commands (with dependencies, for say compiling and linking to a C program), etc. 
    - [ ] make sure the baby context uses smaller starting arena sizes, etc. (ideally)
    - [ ] add a `bearc --init` to fill in a build.br as well (this should make a `.bearls` files)
    - [ ] use the `build.br` system instead of normal compilation via `bearc --build` (this should also fill in a `.bearls` file appropriately)


- [ ] LLVM (minus closures)
    - [x] structs (named, anonymous, generic; in memory w/ caller-copy/sret like arrays)
        - [ ] structs crossing the C ABI (SysV/Win64 classification)
    - [ ] variants
        - [ ] init 
        - [ ] checking discrim
        - [ ] match 
        - [ ] `ExecMatch::scrutinee` is now the temp's init assignment
    - [x] static var decls (globals, struct statics, local statics)
        - [ ] statics initialized w/ the address of another static (`&i32 r = &S;`): needs a compt "address of static" value
    - [ ] debug info (`-g`)
        - [x] line tables, subprograms, lexical blocks, per-trap locations
        - [x] locals + params w/ builtin, `str`, ptr
        - [ ] aggregates: structs/unions/arrays/slices as composite types (offsets from `layout_for_type` / `offset_slice_for_type`), modules as `DINamespace`
        - [ ] variants: `DW_TAG_variant_part` w/ the discriminant (see how rustc does it)
        - [ ] generics: readable, distinct names for instantiated types and functions; right now conflicts are possible

#### function body resolution / runtime eval:

- [ ] closures 
    - [ ] at first, just non-capturing (besides compt/static values, i.e. all but local runtime variables) 
    - [ ] eventually, move each capture in unless explicit `&foo` borrow
    - [ ] eventually, can just be sugar over (value semantics could get tricky here, try things out):
```bear
struct Closure<T, R, var F> {
    T args;
    mt mut invoke() -> R => F(self.args...)
}
```

- [ ] ranges
    - [ ] `.start` / `.end` access for builtin ranges `...` & `...=`, figure out how to handle inclusivity here
    - [ ] impl proper runtime Exec hashing so parallel match/if-else branches can be hashed and compared for duplicativity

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
    - [ ] compt target query `@target_os` or just a `std..target..OS` builtin that the compiler sets in Context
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

- [ ] add `@in_compt` builtin which is true during compt-eval, else false

- [ ] `@str(ptr, len)`, ctor for `str`

- [ ] make `use` statements non-order dependent for top-level resolution
    - [ ] track a list of (`ScopeId`, `IdSlice<SymbolId>`) which is (into_scope, pending_path) of pending uses during `AstVisitor`'s walk. At end of walk, resolve and error on undefined uses. Also can probably do redundancy checks for this as well (trivial, just be sure to do a redefinition check)

- [ ] generics
    - [ ] easish: default generic args
    - [ ] maybe: generic deftypes e.g. `deftype MutDecay<T> = mut decay T;` 
    - [ ] maybe: generic functions inside contracts?

- [ ] reflection improvements
        - [ ] implement use `foo.@id(str_val)` or `foo.@id(str_val)()` to compile-time reflect on members (relatively easy but tedious on some special-casing inside the compile-time solver)

- [ ] `variant` stuff
    - [ ] niches, at least for `Opt`
    - [ ] impl `try foo` syntax sugar for `Opt` and `Err`

- [ ] `@volatile_load(src)` / `@volatile_store(dst, src)`

- [ ] intrinsic atomics (not builtin types but special-cased structs)
    - [ ] use them to lazily allocate the `pthread_mutex_t` in `std..Mutex` on first `lock()` 

- [ ] `@embed_str` to embed bytes of a file. make sure it's within the root file's parent path and also set a size limit. probably 64 MB
    - [ ] use a replacement cpp data structure that isn't strimap for the intern pool cuz:
        - [ ] strimap truncates/compares keys at NUL (`hash_str`/`strcmp`/`strlen` in emplace, `strncmp` in atn) -> incorrect collisions, so store len + use `hash_strn`/`memcmp`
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
- [ ] use `register_parallel` if num_files > 4 && (nproc >= 2)?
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
- [ ] figure out emscripten backend
- [ ] C backend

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
