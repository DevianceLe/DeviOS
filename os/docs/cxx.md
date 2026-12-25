# C++ in DeviOS's own compiler

`compiler/` has one compiler with a C and a C++ mode. The C++ mode is ours from the first line: nothing is taken
from GCC, Clang or their libraries. It is written in the compiler's own C dialect
(`docs/c-dialect.md`), so the compiler compiles itself.

- **C++ mode:** the program is called `c++` (any name with `++` in it), or `-x c++`, or the file ends in
  `.cpp .cc .cxx .C .c++ .cp .CPP`. `-std=c++17` and `-std=c++20` (the default; 11 and 14 are taken, 23 and 26 count
  as 20). `cc_cxx` is 0 for C, else 11, 14, 17 or 20.
- **C is not touched:** everything new in the shared files stands behind `cc_cxx`. The
  objects of all C sources of this tree are byte for byte the ones of the compiler before C++.
- **ABI:** the Itanium C++ ABI as g++ has it (names, layout, virtual tables, COMDAT groups, guards, thunks). Objects
  of g++ and ours link and work together. One difference: `long double` has 8 bytes (DeviOS's C library), its name is
  still `e`.
- **The rule above all: never wrong code.** What is not supported is one line `file:line: error: ...` and exit code 1.

## What is there and what is not

There: C++17 and the C++20 people use, with templates, concepts, lambdas, exceptions, run-time types and the whole library.

Not there: modules, coroutines. Smaller limits are under "Limits" at the end.

## The files, in the order the work flows

| File | What it does |
|---|---|
| `pp.c`, `pp_dir.c`, `lex.c` | the preprocessor and the tokens (shared with C): `>>` is two `>` tokens (the first has `lflags` 1), raw strings, suffixes, `#include_next`, the `__cpp_*` macros, `__has_builtin` (`pp_cxx_builtins[]`) |
| `cxx.h` | **read this first**: every structure and every function the parts share, with one line each |
| `cxx_base.c` | atoms (names are compared as pointers), scopes, symbols, types, sizes, messages |
| `cxx_name.c` | lookup: unqualified, qualified, in classes, argument dependent; access; reading `A::B::name` |
| `cxx_spec.c` | attributes, specifiers, declarators, parameters, enums |
| `cxx_decl.c` | names, namespaces, variables, functions, `using`, bindings |
| `cxx_class.c` | classes: members, layout |
| `cxx_special.c` | implicit members, constructors' initializers, defaulted comparisons |
| `cxx_vtab.c` | slots, final overriders, virtual tables, VTTs, thunks |
| `cxx_conv.c`, `cxx_call.c`, `cxx_init.c` | conversion sequences; overload resolution and calls; initialization |
| `cxx_oper.c` | operators: built-in and overloaded, C++20's rewritten ones |
| `cxx_expr.c`, `cxx_expr_op.c`, `cxx_expr_call.c` | reading expressions, literals, `new`/`delete`; operators and casts; calls, builtins, type traits |
| `cxx_stmt.c` | statements and function bodies |
| `cxx_eval.c`, `cxx_eval_obj.c` | constant evaluation: runs the tree; its objects and calls |
| `cxx_lower.c`, `cxx_low_expr.c`, `cxx_low_base.c` | a function's C++ tree becomes the C tree that `x64.c` and `opt_*.c` compile |
| `cxx_mangle.c` | the names |
| `cxx_unit.c` | what goes into the object file: queues, COMDAT groups, data, type_info, initialization |
| `cxx_tmpl.c`, `cxx_tmpl_*.c` | templates: instances; `_decl` declarations, `_arg` arguments, `_ded` deduction, `_ctad` class template arguments, `_con` concepts |
| `cxx_eh.c` | `throw`, `try`, handlers, function try blocks, `typeid`, `dynamic_cast`: the tree |
| `ehframe.c` | `.eh_frame` and `.gcc_except_table`, for both back ends |
| `cxx_lambda.c` | lambda expressions: the closure class, captures, the conversion to a function pointer |
| `cxx_std.c` | `std::initializer_list`, `std::tuple_size`, `tuple_element`, `get`: templates the language itself uses, asked for with tokens behind the end of the file |

Three stages:

1. **Parse.** `cx_unit()` reads `T[]` (all tokens of the file, `P` = where we are) once from front to back. Names, types
   and overloads are settled on the way. The result is a typed tree.
2. **Evaluate**, whenever a constant is needed: `cxx_eval.c` runs that tree.
3. **Lower**, only when the file has been read and only what is needed: `cxx_unit.c` works off its queues, `cxx_lower.c`
   makes C's tree, the back end is C's.

Stages 2 and 3 never change the C++ tree: default arguments and constructors are used many times. Lowering makes a new C
node each time.

Bodies of member functions are kept as a token position (`CxFunc.tokbody`) and parsed at the end of the class, or, in
headers and for classes made from templates, when something needs them (`cx_need_body()`).

## The tree

Nodes are C's (`cc64.h`) with C++ types plus the `N_cx*` kinds of `cxx.h`.

**Every expression** has `type` (never a reference) and `cat`: `CAT_PR` a prvalue, `CAT_LV` an lvalue, `CAT_XV` an xvalue.

- **A name:** `N_ident` with `cs` = its `CxSym` (`sym` is 0 until lowering). A reference variable is an `N_ident` of the
  type it refers to. An automatic variable: `(fl & (SF_LOCAL | SF_STATIC)) == SF_LOCAL`.
- **A member:** `N_member`, `a` = the object (a glvalue), `cs` = the member. Static members are `N_ident`.
- **The value of a glvalue:** a copy of the node with `cat = CAT_PR` (`cx_rvalue()`). Classes stay glvalues there.
- **Arrays and functions decay:** `N_cast` to the pointer type around the glvalue.
- **Pointer arithmetic counts elements** when `cxf2 == 1` (`+ - += -= ++ --`). Nodes from C's `builtin_call()` have
  `cxf2 == 0` and are scaled already.
- **A set of functions** not resolved yet: `N_cxover`, `NSET(n)` = the set, `a` = the object, `op = 1` = `&` was applied.
  Every function name starts as one, also when there is only one function.
- **A call:** `N_call`, `cs` = the function, `params` = `this` first (an address), then for each parameter its
  *initializer*. `cat` tells whether it returns a reference. `CXF_VIRT`: through slot `fn->vslot` of the virtual table.
  `CXF_ORDER`, `CXF_RORDER`: C++17 wants the operands in this order. Through a pointer: `cs == 0`, `a` = the pointer's
  value. `(o.*p)()`: `a` = `N_cxpmcall`.

**An initializer** is "a prvalue of the type"; for a reference the address (a pointer); 0 = nothing to do. `cx_init()` and
`cx_list_init()` make them. The class and array ones are built in place: `N_cxctor`, `N_cxagg` (items with offsets),
`N_cxzero`, `N_cxload` (copy the bytes), `N_cxfill`, `N_cxacopy`, `N_cxconst`, a call, `?:`, a comma. This is how C++17's
guaranteed elision comes out by itself: nothing makes a temporary unless the tree says `N_cxtemp`.

**Temporaries:** `N_cxtemp(a = prvalue)` is the object as a glvalue. It dies at the end of the full expression;
`CXF_EXTEND` (`cx_extend()`) lets it live as long as the variable.

**Statements** are C's plus `N_cxdecl` and `N_cxstatic`. Range-for, `if (init; cond)` and conditions that declare are
turned into blocks and plain loops by the parser. For jumps every `N_cxdecl` has its scope and its number in it
(`sval`, `ival`), and every label and `goto` a `CxMark`: the scopes around it and how many variables of each were alive.

**Types** are C's `Type`; `cx` tells apart what C does not know (`CX_LREF`, `CX_RREF`, `CX_LLONG`, `CX_WCHAR`,
`CX_MEMPTR`, `CX_MEMFN`, ...). Compare with `cx_same()`, never by pointer. `cx_noref()`, `cx_setcv()`, `cx_addcv()`,
`cx_is_*()`. A class: `cx_is_class(t)`, `cx_class_of(t)`. An array of unknown bound: `arr_len == 0 && align == 0`.

**Error mode.** `cx_err(token, "...%t...", ...)` prints the first error and sets `perr`; everybody returns at once when
`perr` is set. With `cx_trap > 0` nothing is printed, `perr` is only set: that is how something is tried.
`cx_save()`/`cx_restore()` keep and bring back everything the parser changes, so the parser can go anywhere in `T[]`
and come back.

## Conversions and overloads (`cxx_conv.c`, `cxx_call.c`)

`cx_ics(n, type, flags)` only looks: it gives the conversion sequence (`CxIcs`). `cx_resolve()` compares the sequences of
all candidates and gives the best function. `cx_apply()` builds the tree. `cx_convert()` does all of it for one type.

Rewritten operators of C++20 (`a != b` by `==`, `a < b` by `<=>`, reversed operands) are only tried when no operator
written by the user fits.

## Classes (`cxx_class.c`, `cxx_vtab.c`)

The layout follows the ABI's text. The order of the work at the
closing brace is in `class_end()`: implicit members, layout, slots, then what waited for the end of the class.

`cx_vtable(c)` describes a table group by entries (`VC_*`) and address points; `cxx_unit.c` writes it. A defaulted move
that would be deleted has `SF_HIDDEN` and is left out of overload resolution.

## Constants (`cxx_eval.c`)

Objects are bytes plus a list of pointers in them (`CvObj`). Everything that is not certain is "not a constant", and then
the program computes it at run time. The reason for "not a constant" is kept (`cx_eval_why()`) for the message. Limits:
40 million steps for a constant that must be one, 1 million for a try, 512 calls deep.

## Lowering (`cxx_lower.c`)

`val()` gives a value, `glv()` a C lvalue, `adr()` an address, `eff()` only the effects, `build(n, place)` makes an
object in its place. Temporaries are locals, what comes first is a comma expression in front, and what has to be
destroyed at the end of a full expression comes behind it.

**Order of evaluation:** C's back ends go from right to left in calls and in both ways in operators. Where C++17 fixes an
order, or two operands disturb each other (`fx()`), the first one goes into a local. The choices left open are g++'s
only by chance.

**What must be destroyed** is the list `L.cl` of `CxClean` entries, the newest first. `leave(to)` runs it down to an
entry: at the end of a block, at `return`, `break`, `continue`, `goto`. Something made only sometimes (in a branch of `?:`)
has a flag.

## The object file (`cxx_unit.c`)

A function is emitted when it is needed: `cx_need_fn()`, `cx_need_var()`, `cx_low_vtable()` and so on put it into a queue and
give the symbol. What other files can see is needed from the start. "Vague" things (inline functions and variables,
implicit members, virtual tables of classes without a key function, later everything made from templates) go into a
section group with the name g++ uses. Constructors and destructors have one body for both variants (C1 = C2) when the
class has no virtual bases.

A name in the file that nothing defines and nobody else can define is an error with its place. If it still happened by a
mistake of the compiler, `codegen_obj()` refuses to write the object ("was never written").

`thread_local` outside of functions: a file has one `__tls_init()`, everybody reaches such an object through its `_ZTW`
function, which calls `_ZTH` (g++'s names). Objects the compiler knows to need no code are used directly.

## How to add something

- **A builtin function:** its name into `pp_cxx_builtins[]` (`pp_dir.c`, for `__has_builtin`) and a case in `builtin()` in
  `cxx_expr_call.c` (`bi(nm, "__builtin_...")`). What C's `builtin_call()` knows works already. If it can stand in a constant
  expression: `intrin()` in `cxx_eval.c`.
- **A type trait:** the table in `cx_trait()` (`cxx_expr_call.c`).
- **An attribute:** `std_attrs()` and `cx_attrs()` in `cxx_spec.c`.
- **A new kind of expression:** a kind in `cxx.h` with its fields described, then five places: the parser that makes it,
  `cx_has_effects()` and `cx_noexcept_of()` in `cxx_expr.c`, `ex()`/`lv()`/`bld()` in `cxx_eval.c`, `val()`/`glv()`/`eff()`/`build()` in
  `cxx_low_expr.c`. Each of them has a default that is safe (has effects, not a constant, an internal error).
- **A new kind of statement:** `cx_stmt()`, `xs()` in `cxx_eval.c`, `stmt()` in `cxx_lower.c`.

## Templates (`cxx_tmpl.c`)

There: class, function, variable and alias templates, member templates, partial and explicit specialization, deduction
(guides, class template arguments, aggregates in C++20), packs and folds, SFINAE, `if constexpr`, friends, generic lambdas,
concepts with `requires` and the order between constraints, `auto` parameters, template parameters of class and
floating-point type, literal operator templates.

How the parts work:
- **Deduction** compares types with a pattern (`pattern()`: the declaration read once with `cx_pat` = 1, parameters are types
  `CX_TPARM`, expressions `CX_TEXP`). Then the declaration is read again with the arguments (`inst_func()`), with `cx_trap`
  set, so that an error means "does not fit". `Memo` keeps what a deduction with the same arguments gave.
- **An error that has to be one**, although something is only tried (a body, too deep): `cx_trap = 0` before `cx_err()`.
- **Constraints** are never made into a tree: `con_sat(p, end)` takes the tokens apart at `||`, `&&` and brackets and tries each
  part alone. `CNorm`/`cn_*` make the normal form for "more constrained" (`cx_con_order()`).
- **A deduced class** (`std::vector v{1, 2}`) is the type `CX_AUTO` with `cs` = the template; `cx_ctad()` picks a guide.
- **Definitions outside** (`Out`) hang on the class template and are looked for when a member is needed (`cx_tmpl_body()`,
  `cx_tmpl_var()`, `mid_next()` for members of member class templates).

Missing, each with an error that names it: class-type arguments with pointers, references, bit-fields or unions in them; members of
partial specializations of member class templates outside; more than two template heads; defaulted function templates;
explicit specializations of variables in a class.

Different from g++ without an error:
- functions made from constrained templates have names of this compiler's own (`Q17requires_...`), not g++'s: objects of both
  that share such a function each keep their own;
- names that are not qualified are also found in dependent base classes;
- a `requires` expression outside templates gives false where g++ gives an error.

Limits: 900 instantiations inside each other, 500 functions with deduced results. The first needs up to 4 MB of stack.

**The way:** a template keeps the position of its tokens. Making something from it parses those tokens again with the
parameters bound to the arguments. The parser can go anywhere in `T[]` (`cx_save()`, set `P` and `cx_scope`, parse,
`cx_restore()`), so an instantiation is the normal parser with another scope around it. No second tree, no substitution
in trees.

**A class made from a template:**
1. A scope of kind `SC_TMPL` with the parameters: `CS_TYPEDEF` for a type, `CS_ENUMC` (type and `val`) for an integer.
2. `cx_new_class(name, is_union, that scope, token)`; then `sym->scope` = the template's own scope (for the name),
   `sym->tmpl` = the template's symbol, `sym->targs` = the arguments. The type exists from here on.
3. When it has to be complete, `cx_complete()` calls `cx_tmpl_complete(c)`: `P` behind the class's name in the template,
   `cx_scope` = `c->scope->up`, `cx_limit` = the template's, `cx_f` and `cx_cls` 0, then `cx_class_define(c, access)`.

Members of a class with `sym->tmpl` (or inside one) are not parsed at the end of the class: bodies, default arguments,
`noexcept(...)` and default member initializers wait until they are asked for.

**A function made from a template:** the specifiers and the declarator parsed again with the parameters bound, then
`cx_new_func()`, its `params`, `nparams`, `nreq`, `fn->scope` = the `SC_TMPL` scope, `fn->tokbody`, `fn->body = BODY_TOKENS`,
`fn->limit`, `sym->tmpl`, `sym->targs`, `SF_DEFINED | SF_INLINE`, and `cx_note_fn(f)`.

**Two-phase lookup:** every symbol has a number (`seq`), and `cx_limit` hides what a namespace got later. A template keeps
`cx_seq` from where it was defined and sets `cx_limit` to it. ADL does not look at the limit, which is right.

**The template's symbol:** `CS_TMPL`. `type == 0`: a class or alias template (its name is a type name). `type != 0`: a function
template (its name is a function name; overloads with functions work, `CxSet` can hold both).

| Hook | Who asks | What it has to do |
|---|---|---|
| `cx_template(in_class, access)` | declarations at `template`, `concept`, `export` | read the whole declaration: the parameters, keep the tokens, declare the name; explicit and partial specializations and instantiations |
| `cx_template_id(tmpl, tok)` | `P` at `<` behind a class or alias template's name | read the arguments, give the type |
| `cx_tmpl_complete(c)` | a class has to be complete | see above; 1 = it is now |
| `cx_tmpl_explicit(set, tok)` | `f<` in an expression | read the arguments; they come back in `CxSet.targs` |
| `cx_tmpl_candidate(tmpl, targs, obj, args, flags)` | overload resolution | deduce, make the *declaration*, give the function; 0 = not viable. Work with `cx_trap` so that a failure is silent (SFINAE) |
| `cx_tmpl_order(a, b)` | two candidates are equally good | partial ordering |
| `cx_tmpl_conv`, `cx_tmpl_target` | a conversion function template, `&f` | deduce from the type wanted |
| `cx_tmpl_body(f)` | `cx_need_body()` for `BODY_NONE` with `tmpl` | a member defined outside its class |
| `cx_tmpl_arg_type(s, i)` | `std::initializer_list<E>` | the i-th argument |
| `cx_assoc_targs` | ADL | the classes among the arguments |
| `cx_in_instance()` | `if constexpr` | 1 in an instantiation: the other branch is not parsed |
| `cx_mg_targs`, `cx_mg_tparm`, `cx_mg_std_abbrev`, `cx_tmpl_signature` | the names | `I...E`; `T_`; `Sa`, `Sb`; the function's type as the template says it (with `CX_TPARM` types) |
| `cx_lambda_generic(c, targs, body, nocap)` | a lambda with `auto` parameters or `<class T>` | declare the member template `operator()` in the closure class `c` (it is `cx_scope`); the captures are members already |
| `cx_capture_pack(l)` | a capture at `P` | when it is `args...`: `cx_lambda_one(l)` for each element, `P` behind the `...`, 1 |
| `cx_is_fold`, `cx_fold_expr`, `cx_requires_expr` | behind `(`; `requires` | |

Things to know:
- `b.f<int>()`, `T::template f<int>()`, `typename T::x`: `cx_parse_name()` steps over `template` and `typename`.
- While a template is only read (never made), it has to be skipped, not parsed: `cx_match[]` gives the closing bracket.
- `cx_uneval`, `cx_nogt` (a `>` ends the list), `cx_constctx` have to be set to 0 when the parser goes somewhere else, as
  `cx_nsdmi()` in `cxx_class.c` does.
- What is made from a template with an argument that only this file knows (a local class, something in an unnamed
  namespace) has internal linkage: `class_linkage()` and `linkage()` in `cxx_unit.c`.
- The feature macros (`__cpp_concepts` and so on) are in `pp_dir.c`; the library switches parts on by them.

### Generic lambdas

`cx_lambda()` (`cxx_lambda.c`) finds `auto` in the parameters or a `<` behind the captures and calls `cx_lambda_generic()`; the
comment above it says what it gets. An instance is read by `cx_lambda_head()` (the parameters up to the body, `P` at the `(`), not by
`cx_specs()` and `cx_declarator()`. An instance's `fn->cls` has to be
the closure class: then `cx_parse_body()`, `cx_capture()` and `this` work in it as in an ordinary lambda. What `[=]` and `[&]` capture
is settled before (`scan_captures()`: every name in the body that is a variable around), because the class is complete when
the first instance is made. `cx_lambda_pointer(c, op, t)` declares the conversion to a function pointer for one `operator()`.
The name (`UlT_E_`) takes the parameters from `cx_tmpl_signature()` of the member template. `c->sym->disc` = `cx_lambda_number(c->sym,
type)` counts the lambdas with the same parameters in a function; an ordinary lambda does it itself.

## Exceptions and run-time types (`cxx_eh.c`, `cxx_lower.c`, `ehframe.c`)

The way of the Itanium C++ ABI: objects of ours and of g++ throw through each other, with `compiler/cxxrt/` or with
libstdc++ as the runtime.

- **Tree** (`cxx_eh.c`): `N_cxthrow`, `N_cxtry` with `N_cxcatch` handlers (`CXF_FNTRY`: a function try block),
  `N_cxtypeid`, `N_cxdyncast` (`cxx.h` says which field holds what). The scopes of try blocks and handlers have `is_try`.
- **Lowering** (`cxx_lower.c`, "exceptions"): every call keeps in `sval` the clean-up list (`CxClean`) of its place. Try
  blocks and handlers are entries of that list, too (`CL_TRY`, `CL_ENDCATCH`, `CL_FREEEXC`, `CL_TERM`). When the function
  is done, `lpads()` makes one landing pad for each different list and writes into the call: `sval` = its `CcPad` (label
  and types), or `slen` = `CALL_PASS`, `CALL_NOTHROW`, `CALL_TERM`. A pad is `N_ehpad` (the exception and the number of the
  handler go into two locals), the clean-ups, then a comparison with `N_ehsel` for each handler, or `_Unwind_Resume`.
- **`noexcept`**: a call that may throw gets no entry in the table (`CALL_TERM`), so the unwinder calls `std::terminate`.
- **Parts of unfinished objects**: `partly()` and `drop_gone()` keep the finished parts of an aggregate or array in the
  list until the whole is finished.
- **Tables** (`ehframe.c`): both back ends report each call (`eh_call()`) and the frame (`eh_end()`). References are
  direct and pc-relative: programs are linked static or with `-no-pie`. C gets `.eh_frame` only with `-fexceptions`.
- **Optimizer**: a call with a pad ends its block (`I_CALL` with `t` = where it returns to, `f` = the pad), and `I_EHPAD`
  starts the pad. So every pass sees the true flow, and what lives into a pad is in a saved register or in memory. A
  function with landing pads is not inlined; a function without is, and its calls take over the pad of the place.

## In DeviOS and on the PC: `c++ hello.cpp -o hello`

- **The switch is `CXXRT` in the Makefile, now 1.** With it build.dv's step `cxxrt` (after the ports, it needs their musl)
  compiles `compiler/cxxrt` with DeviOS's own compiler into `/usr/lib/cc/libcxx.a`, and `pkg/devtools.pkg` carries it with
  `/usr/bin/c++` and the headers in `/usr/lib/cc/include/c++`. With 0 none of it is built or packed. No g++ in either case. Without musl's
  tarball in `ports/dl` the step is skipped and the package goes out without C++.
- Whoever has `devtools` but not `musl-dev` is told so by the driver at the link: `pkg install musl-dev`.
- On the PC: `make cxxrt CXXRT_MUSL=/folder/with/include-and-lib` makes the library, `compiler/c++ hello.cpp -o hello`
  compiles and links with it (`CXXLIB=`, `MUSL=` name others).
- The library is `<cc include>/c++` (`/usr/lib/cc/include/c++` on DeviOS). `/usr/bin/c++` is a copy of `/usr/bin/cc` (packages have no
  links). A C++ link gets `/usr/lib/cc/libcxx.a --eh-frame-hdr` in front of `-lc`; `-lstdc++`, `-lgcc` and the like mean that library.
- The compiler gives no memory back while it works: a page with library headers is small, the heaviest library test takes 3 GB.

## Limits

An error says so:
- more than 60 arguments in a call; more than 64 temporaries bound to references in one expression;
- a variadic virtual function with a covariant result;
- bit-fields of `__int128`, and bit-fields wider than their type;
- structured bindings of a class with an anonymous union;
- a constant object with a polymorphic member in a base of a base;
- `goto` out of a statement expression while temporaries around it live; the address of a label; `_Complex`.

Not a constant, although the standard allows it: objects with virtual bases, `asm`, `goto`, local statics of a
constexpr function, 128-bit division.

Different from g++ on purpose:
- g++ takes a call that is ambiguous by the standard when one conversion is worse than the others ("ISO C++ says that
  these are ambiguous"): refused here.
- g++ only warns when a constant expression overflows in front of a comparison: refused here.
- The type of `x.bits++` and of `c ? x.bits : y.bits`: the declared type here, as other compilers have it.
- Accepted as by g++: string literals for `char *`, narrowing of values that are no constants in braces.
- Exceptions: when a destructor that `delete` calls throws, the memory is not given back; `typeid` and `dynamic_cast` are
  never constant expressions; a class passed by value to a placement `operator new` with a matching `operator delete` is
  refused. When an exception leaves a half-made aggregate or array, temporaries and finished parts go strictly backwards;
  g++ takes some of the parts later.
