### todos

#### priority
- [ ] minimal LLVM slice
    - [x] `main` + builtins 
    - [x] exprs w/ operators on builtins
    - [x] var decls 
    - [x] ctrl flow 
    - [x] function calls (direct, indirect via fn ptrs, extern C)
    - [x] ptrs/refs (borrow, addr-of, deref; null-deref traps in debug)
    - [x] arrays + slices (by-value arrays, debug bounds panics)
    - [ ] structs 
    - [ ] unions
    - [ ] variants
        - [ ] init 
        - [ ] checking discrim
        - [ ] match 
    - [x] static var decls (globals, struct statics, local statics)
    - [ ] debug info (`-g`)
        - [x] line tables, subprograms, lexical blocks, per-trap locations
        - [x] locals + params w/ builtin, `str`, ptr
        - [ ] aggregates: structs/unions/arrays/slices as composite types (offsets from `layout_for_type` / `offset_slice_for_type`), modules as `DINamespace`
        - [ ] variants: `DW_TAG_variant_part` w/ the discriminant (see how rustc does it)
        - [ ] generics: readable, distinct names for instantiated types and functions

#### function body resolution / runtime eval:
- [ ] see `TODO`s
    - [ ] move checker structures / scopes in runtime functions should be composed of a `ScopeId` and `MoveMapId`
        - [x] `ScopeId`: same as current impl, for symbol look-up
        - [ ] `MoveMapId`: same idea as a scope, but:
            - [x] tracks DefId -> ExecId and DefId -> ExecIdSliceId tracking where defs were moved (for good diagnostics)
            - [x] after child(ren) are made, iterate through the union of moves (across branches if applicable) and mark as moved in current, pointing to moves
            - [x] skip diverging children in `write_back_moves`, `break`/`continue`/`yield` snapshot their path's moves to where they land
            - [ ] actually record moves
                - [ ] allow re-initialization: `x = foo()` where `x` is previously moved clears the `MoveMap` entry (consider a tombstone value)
                    - [x] lhs of plain `=` isn't checked for use-after-move
                    - [ ] tombstone has to stop lookup into parent maps
                    - [ ] merges: only live if every path reaching the join reinits (incl. implicit else / zero-iteration loops)
                    - [ ] snapshots: inner map wins over outer instead of a union
                - [ ] `x = foo()` where `x` is unmoved must destruct old value first (drop glue call before the store)
                - [x] ban partial moves of structs / variants / unions / arrays
                - [x] `match`/`is` on a `Destruct` scrutinee moves it: yes except for refs
                - [ ] handle `f(make_thing())` destructing temporaries after the end of the statement if they're not moved out (currently won't work easily w/ `MoveMap` which has `DefId` keys, maybe create temp `DefId`s?)
                - [x] ban `foo.destruct()` but provide `drop(foo)` which just moves foo out

- [ ] finish runtime (and some compt) solving 
    - `RuntimeSolver` 
        - [ ] closures (rust-like capture semantics): delayable until after backend
        - [x] `ExecMatchBranch` patterns keep their solved type (e.g. `i32` literal patterns on a `u8` scrutinee): convert them in HIR or cast when lowering the `switch`
        - [x] allow implicit array to slice conversions for runtime solving
        - [x] allow slicing into arrays with the `foo[start...end]` syntax (at both compt at runtime) to produce slices
    - [ ] replace `dt self()` with a builtin `Destruct` contract w/ `mt mut destruct()`
        - [ ] compiler-inserted calls ignore mutability
        - [ ] members are auto-destructed after the user's `destruct()`(reverse decl order)
        - [ ] variants: destruct the active field only; unions: ban `Destruct` members or make it manual
        - [ ] perhaps warn on `T has Destruct` generic bounds (meaningless since everything gets destructed)
    - [ ] destruction in HIR via drop glue (plain `ExecFnCall`s, so compt eval could run destructors too)
        - [ ] synthesize a drop glue fn per type that needs destruction, cached per type (generic instantiations get their own)
            - [ ] structs: user's `destruct()` (if `has Destruct`), then glue for fields in reverse decl order
            - [ ] variants: `match` on the active field, glue for its payload
            - [ ] arrays: loop over elements
            - [ ] mark glue defs (e.g. `is_drop_glue` or special chars in name) so analyses can tell drops apart from user calls
        - [ ] insert glue calls (built directly, not thru `solve_fn_call_impl`, borrows ignore mutability)
            - [ ] block end: block's defs in reverse decl order
            - [ ] `return`/`break`/`continue`/`yield`: live defs of every scope being exited (needs a scope stack in `RuntimeSolver`)
            - [ ] reassignment of a live def
            - [ ] unmoved temporaries at the end of the statement
        - [ ] drop flags: defs w/ any move in the fn's move map get a synthesized `bool` def
            - init sets it, `ExecMove` clears it, drops become `if flag { glue(&mut x) }`
            - never-moved defs drop unconditionally, LLVM can fold as needed
    - [ ] `.start` / `.end` access for builtin ranges `...` & `...=`, figure out how to handle inclusivity here
    - [ ] impl proper runtime Exec hashing so parallel match/if-else branches can be hashed and compared for duplicativity

- [ ] better main 
    - [x] resolve empty args vs. `[&]str args` or something similar
    - [ ] windows: mingw `argv` is in the ANSI code page, use `GetCommandLineW` + convert to UTF-8
    - [ ] juicy? or maybe just a bit juicy

- [x] handle debug-build dependent panicking on array/slice out-of-boundss 

- [x] optimization flags `-O0`, ..., `-O3` (in cli)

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

- [ ] function purity recording, see TODO in `may_have_side_effects`
    - [ ] automatic detection 
    - [ ] enforce user defined `pure` functions (new keyword)

#### top-level resol / compt improvements / features:

- [ ] make a way to reserve the root FileId so intrinsics can be registered first (better diagnostic order for redefinitions)

- [ ] make `use` statements non-order dependent for top-level resolution
    - [ ] track a list of (`ScopeId`, `IdSlice<SymbolId>`) which is (into_scope, pending_path) of pending uses during `AstVisitor`'s walk. At end of walk, resolve and error on undefined uses. Also can probably do redundancy checks for this as well (trivial, just be sure to do a redefinition check)

- [ ] allow contract satisfaction `CanonicalTypeId`-wise instead of `DefId`-wise (to allow non-structs to have contracts)
    - [ ] will require new `satisfy Foo for Bar {}` syntax
    - [ ] `DefId` -> `DefId` contract maps will need to be use `CanonicalTypeId` keys instead 
    - [ ] will complicate method look up (look up type's contract scope, then on miss check current scope)

- [ ] generic deftypes e.g. `deftype MutDecay<T> = mut decay T;` 

- [ ] add `@in_compt` builtin which is true during compt-eval, else false

- [ ] cache results of `@members_of` / `@statics_of`

- [ ] reflection improvements
        - [ ] implement use `foo.@id(str_val)` or `foo.@id(str_val)()` to compile-time reflect on members (relatively easy but tedious on some special-casing inside the compile-time solver)

- [ ] `requires` clauses in contracts (optional single-bool compt predicates per contract)

- [ ] `variant` stuff
    - [ ] niches, at least for `Opt`
    - [ ] impl `try foo` syntax sugar for `Opt` and `Err`

- [ ] `@volatile_load(src)` / `@volatile_store(dst, src)`

- [ ] intrinsic atomics (not builtin types but special-cased structs)

- [ ] `@embed_str` to embed bytes of a file. make sure it's within the root file's parent path and also set a size limit. probably 64 MB
    - [ ] use a replacement cpp data structure that isn't strimap for the intern pool cuz:
        - [ ] strimap truncates/compares keys at NUL (`hash_str`/`strcmp`/`strlen` in emplace, `strncmp` in atn) -> incorrect collisions, so store len + use `hash_strn`/`memcmp`
        - [ ] strimap copies keys into its own arena -> every embed stored twice; point at the interned bytes instead

#### language server / ContextDatabase stuff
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

#### long term (compiler)
- [ ] LLVM IR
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
