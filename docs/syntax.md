### Bear syntax
- **Work In Progress:** This document is the primary grammar reference for use during the development of Bear.

#### Grammar Diagrams
- Bear is comprised of a few distinct syntax constructs: Expressions, Statements, Types, (and Clauses, which are subcomponents of certain statements)

#### Types
- Type: 
    - Mut Rule: general form is `mut`? Type `mut`? *** `mut`s bind rightward to the type that follows, unless nothing is to the right, where they then bind leftward to the nearest type
        - e.g. `mut *i32` (mutable ptr), `*mut i32` == `*i32 mut` (ptr to mutable i32), `mut [3]i32` (mutable array), `[3]mut i32` == `[3]i32 mut` (array of mutable i32s)
        - references are the exception: `&mut T` is a mutable borrow
    - | FnPtr: `mut`? `*` `fn` `(` Parameter(s) `)` `->` ReturnType
    - | BaseType:
        - Signed integers: `i8, i16, i32, i64`
        - | Unsigned integers: `u8, u16, u32, u64, usize`
        - | Floating points: `f32, f64`
        - | Primitive strings: `str`
        - | Boolean: `bool`
        - | Variant: (implicit: `variant`) Identifier
        - | Struct: (implicit: `struct`) Identifier
        - | Union: (implicit: `union`) Identifier
    - | Generic: \[BaseType `::`? `<` GenericParam(s) `>`] | BaseType `::` GenericParam
    - | Array: `mut`? `[` CompileTimeExpression `]` Type 
    - | Slice: `mut`? `[` `&` `]` Type
    - | Reference: `&` `mut`? Type
    - | Pointer: `mut`? `*` Type
    - | TypeOf: `typeof` Expression 
    - | Decay: `decay` Type
    - | Anonymous Struct (aka Tuple): `struct` `(` Type(s) `)` 

#### Expressions
- Expression:
    - Identifier: \[contains `A`-`Z`, `a`-`z`, `0`-`9`, and `_`; cannot begin with `0`-`9`] 
    - | ScopableIdentier: Identifier \[`..` Identifier...]?
    - | IntegerLiteral: \[follows C conventions for decimal and hexidecimal literals, minus suffixes]
    - | FloatingPointLiteral: \[follows C conventions for floating point literals, minus suffixes, and leading points are not allowed]
    - | StringLiteral: \[follows C conventions for string literals]
    - | ListLiteral: `[` Expression `,` Expression `,` ... `]`
    - | BinaryExpression: `Expression` BinaryOp `Expression`
        - BinaryOp: a full precedence chart is in the works, for now refer to the maps in the [parser rules file](bearc/src/compiler/parser/rules.c) 
    - | MemberAccess: Expression `.` \[Identifer | Expression], note: the Expression must evaluate to a compile-time u32, and, inorder to disambiguate Identifer from an expression here, use parentheses around the Identifer
    - | Preunary: `--` | `++` 
    - | SizeOf: `@sizeof` `(` Type `)`
    - | AlignOf: `@alignof` `(` Type `)`
    - | Postunary: Expression `++` | `--`
    - | Subscript: Expression `[` Expression `]`
    - | Grouping: `(` Expression `)`
    - | Tuple: `(` Expression `,` ... `)` 
    - | FunctionCall: Expression `(` Argument(s) `)`
        - Arguments: Expression `,` Expression `,` ...
    - | Borrow: `&` `mut`? Expression
    - | AddressOf: `^` `mut`? Expression
    - | Dereference: Expression `.*`
    - | StructInitialization: Identifier `{` StructFieldInitialization(s) `}`
       - StructFieldInitialization: `.` Identifier `=` Expression 
    - | Closure: `move`? `|` Parameter(s) `|` \[`->` Type]? \[`=>` Expression] | BlockExpression 
    - | VariantDecomposition: Identifier `(` Parameter(s) `)`
    - | Match: `match` `(` Expression `)` `{` MatchBranch(s) `}`
    - | TernaryIf: Expression `if` `compt`? Expression `else` Expression
    - | MatchBranch: VariantDecomposition | Expression `=>` Expression | BlockExpression
       - BlockExpression: `{` Statement(s) | YieldStatement(s) `}` 
            - YieldStatement: `yield` Expression
    - Reflection:
        - `@same_type` `(` Type `,` Type `)` 
        - `@type_to_str` `(` Type `)` , parentheses may be elided
        - `@static_assert` `(` Expression \[, Expression]? `)`, parentheses may be elided 
        - `@defined` `(` Identifier | MemberAccess(es)... `)`, parentheses may be elided
        - `@has_contract` `(` Identifier, Identifer `)`
        - `@inferable_as` `(` Type, Type `)`
        - `@err` | `@warn` | `@note` | `@help` `(` Expression \[`,` Expression]? `)`, parentheses may be elided
        - `@members_of` Type
        - `@statics_of` Type 
        - `@type_id` Type 
        - `@id` Expression 
        - `@scoped_id` `(` Identifier `,` Expression `)`
        - `@todo` [`(` Expression `)`]?
        - `@ptr_write` `(` Expression `,` Expression `)`, moves the value into the pointee without dropping the old one (runtime only)
        - `@ptr_read` `(` Expression `)`, moves the pointee out bitwise without dropping the source (runtime only)

#### Statements
- *File*: TopLevelStatement(s)
- Visibility: \[`pub` | `hid`]?
- *TopLevelStatement*: 
    - | *ModuleDeclaration*: Visibility `mod` Identifier `;` | `{` TopLevelStatement(s) `}` 
    - | ImportStatement: `import` ExternalLanguage? PathLiteral `;` 
    - | *UseStatement*: `use` `mod`? Identifier \[`..` `*`]? `;`
    - | *FunctionDeclaration*: Visibility `fn` Identifier GenericParams? `(` Parameters `)` \[`->` Type]?  `;` | `{` BodyStatement(s) `}` | `=>` Expression | `=>` `{` Expression `}`
    - | GenericParams: `<` Identifier HasClause? `,` ... `>` 
        - *HasClause*: `has` `(` Contract `+`? Contract(s) `)`
    - | *StructDeclaration*: Visibility `struct` Identifier GenericParams? HasClause? `;` | \[`{` TopLevelStatement(s) | MethodDeclaration(s) `}`] 
    - | *MethodDeclaration*: Visibility `mt` `mut`? Identifier GenericParams? `(` Parameter(s) `)` `;` | `{` BodyStatement(s) `}`
    - | *VariantDeclaration*: Visibility `variant` Identifier GenericParams? `{` VariantFieldDeclaration(s) `}`
    - | *VariantFieldDeclaration*: Identifier `(` Parameter(s) `)`
    - | *ContractDeclaration*: Visibility `contract` Identifier GenericParams? `{` MethodPrototypes `}`
    - | *UnionDeclaration*: Visibility `union` Identifier `{` MemberVariableDeclaration(s) `}`
    - | *ExternBlock*: `extern` ExternalLanguage `{` FunctionDeclaration(s) `}`
        - a bodiless `extern C` FunctionDeclaration may end its Parameters with `...` to be variadic: `fn printf(*char fmt, ...) -> i32;`
    - | *DefTypeDeclaration*: Visibility `deftype` Identifier `=` Type `;`
    - | *TopLevelVariableDeclaration*: Visibility \[Type | `var`] Identifier `;` | `=` Expression `;`

- *BodyStatement*: 
    - | VariableDeclaration: `static`? `compt`? \[`alignas` `(` IntegerLiteral `)`]? Type | `var` Identifier `;` | `=` Expression `;` 
    - | *UseStatement*: `use` Identifier `;`
    - | BlockStatement: `{` BodyStatement(s) `}`
    - | IfStatement: `if` `compt`? Expression `{` BodyStatement(s) `}` \[`else` `{` BodyStatement(s) `}`]?
    - | WhileStatement: `while` Expression `{` LoopBodyStatement(s) `}`
    - | ForLoopStatement: `for` `(` BodyStatement `;` Expression `;` Expression `)` `{` LoopBodyStatement(s) `}`
    - | ForInLoopStatement: `for` `compt`? `var` Identifier `in` Expression `{` LoopBodyStatement(s) `}`
    - | ReturnStatement: `return` Expression? `;`
    - | EmptyStatement: `;`
    - | ExpressionStatement: Expression `;`

- *LoopBodyStatement*: 
    - BodyStatement
    - | BreakStatement: `break` `;`
    - | ContinueStatement: `continue` `;`


