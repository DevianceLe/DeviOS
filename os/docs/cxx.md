# C++

DeviOS's compiler has a C++ mode, and DeviOS has its own C++ library and runtime to go with it. Both are written from scratch, from the C++
standard and the public Itanium C++ ABI: nothing is taken from GCC, Clang or their libraries. This document is for people who write C++ for
DeviOS and for people who want to work on the C++ mode. The C side is in [c-dialect.md](c-dialect.md), the compiler as a whole in
[compiler.md](compiler.md).

## Using it

In DeviOS, with the packages `devtools` and `musl-dev`:

```bash
c++ hello.cpp -o hello              # compile and link
c++ -std=c++17 -O2 -c a.cpp         # one object
cc -x c++ -c a.inc -o a.o           # any file as C++
```

On the PC, with musl built by the ports ([ports.md](ports.md)):

```bash
make cxxrt                                   # the library, build/cxxrt/libcxx.a, compiled by DeviOS's own compiler
compiler/c++ hello.cpp -o hello              # compile and link with hostcc, hostas and hostld
make cxxrt CXXRT_MUSL=/folder/with/include-and-lib   # musl from somewhere else
```

`compiler/c++` takes `MUSL=` (a folder with musl's `include/` and `lib/`), `CXXLIB=` (another library) and `CXXLD=` (another linker). The
programs it makes are static and run on the PC as well as in DeviOS.

- **C++ mode** is on when the program's name has `++` in it, with `-x c++`, or for files ending in `.cpp .cc .cxx .C .c++ .cp .CPP`.
- **The standard:** `-std=c++20` is the default; `-std=c++17` too. `c++11` and `c++14` are taken; `c++23` and `c++26` count as 20.
  `__cplusplus` says which (202002L, 201703L, ...), and the `__cpp_*` feature macros say what is there.
- `-fno-exceptions` and `-fno-rtti` work as in g++.
- A C++ link puts `/usr/lib/cc/libcxx.a` in front of the C library. `-lstdc++`, `-lc++`, `-lsupc++`, `-lgcc` and their like all mean
  that library. Without `musl-dev` the link stops and says `pkg install musl-dev`.
- In C++ `long double` is always 8 bytes (`-mlong-double-64`), as in DeviOS's C library.

## What is there

C++17 and the C++20 people use: classes with every kind of inheritance, templates of every kind with partial specialization, deduction
guides, class template argument deduction, packs and folds, SFINAE, `if constexpr`, concepts and `requires`, the order between constraints,
`auto` parameters, lambdas (generic ones, captures of packs, `constexpr` ones), `constexpr` and `consteval` evaluation, structured bindings,
three-way comparison and defaulted comparisons with C++20's rewritten operators, designated initializers, `[[no_unique_address]]`,
`thread_local`, exceptions and run-time type information, and the standard library.

**Not there:** modules and coroutines.

**The rule above all: never wrong code.** What is not supported gives one line, `file:line: error: ...`, and exit code 1. In C++ the
compiler stops at the first error.

## The ABI

The Itanium C++ ABI as g++ has it: names, class layout (empty bases, virtual bases, tail padding, bit-fields), virtual tables and VTTs,
thunks, COMDAT groups with g++'s names, guards for local statics, `thread_local` through g++'s wrapper functions, exception tables.
Objects of g++ and of this compiler link and work together, and exceptions are thrown through both, with DeviOS's runtime or with libstdc++.

One difference: `long double` has 8 bytes. Its mangled name is still `e`.

## The library

| Where | What |
|---|---|
| `compiler/include/c++/` | the headers, about a hundred (`/usr/lib/cc/include/c++` in DeviOS); `<version>` lists what is there |
| `compiler/include/c++/cxx/` | what the headers share: `config.h` first, then the traits, pairs, iterators, allocators, the tree for `map` and `set`, the hash table, `shared_ptr`, the ranges algorithms |
| `compiler/include/unwind.h` | the unwinder's interface |
| `compiler/cxxrt/` | the runtime: everything that is not a template, one subject per file (`new.cpp`, `eh.cpp`, `rtti.cpp`, `guard.cpp`, `iostream.cpp`, `format.cpp`, `thread.cpp`, `filesystem.cpp`, ...), the unwinder (`unwind.c`, `unwind_x64.asm`) |
| `compiler/cxxrt/build.sh` | makes the library: with DeviOS's own compiler, or with g++ |

C++17 is the base; what C++20 and C++23 add stands under `_CXX20`, `_CXX23`, `_CXX_CONCEPTS` and `_CXX_SPACESHIP` (`cxx/config.h`). The
headers are kept lean: what does not depend on a template argument goes into the runtime. Sizes of containers, the order of unordered
containers and the random number engines behave as in g++'s library, wherever a program can see it.

**Not in the library:**

- the headers `memory_resource`, `valarray`, `scoped_allocator`, `execution`, `expected`, `syncstream`, `spanstream`, `generator`, `mdspan`,
  `flat_map`, `flat_set`, `stacktrace`, `coroutine`;
- parallel algorithms, the special mathematical functions, `atomic<shared_ptr>`, `out_ptr`;
- streams for other characters than `char` and `wchar_t`; locales other than "C" and the UTF-8 ones; facets for money and dates;
- in `chrono`: time zones, parsing, the utc, tai and gps clocks; `format` only for `char`, its format string checked when the program runs;
  `charconv` is not `constexpr`;
- in ranges: `lazy_split`, `cartesian_product`, `zip_transform`, `adjacent_transform`, the `from_range` constructors.

Every memory order of the atomics counts as the strongest one, except for stores.

[The library's readme](../compiler/cxxrt/README) has its rules for changes.

## How it works

The C++ mode shares the preprocessor, the lexer, both code generators and the object writer with C. Everything new in the shared files stands
behind `cc_cxx` (0 for C, else 11, 14, 17 or 20), so C's objects are exactly what they were before C++ came.

There are three stages:

1. **Parse.** `cx_unit()` reads all tokens of the file once, from front to back. Names, types and overloads are settled on the way. The
   result is a typed tree: C's nodes (`cc64.h`) with C++ types and the `N_cx*` kinds of `cxx.h`.
2. **Evaluate**, whenever a constant is needed: `cxx_eval.c` runs that tree.
3. **Lower**, only when the whole file has been read and only what is needed: `cxx_unit.c` works off its queues, `cxx_lower.c` makes C's
   tree of each function, and C's code generators compile it.

Stages 2 and 3 never change the C++ tree, because default arguments and constructors are used many times; lowering makes new C nodes each
time. Bodies of member functions are kept as a token position and parsed at the end of the class, or, for headers and for classes made from
templates, only when something needs them.

### The files, in the order the work flows

| File | What it does |
|---|---|
| `pp.c`, `pp_dir.c`, `lex.c` | shared with C: `>>` as two `>` tokens, raw strings, literal suffixes, the `__cpp_*` macros, `__has_builtin` |
| `cxx.h` | **read this first:** every structure and every function the parts share, one line each |
| `cxx_base.c` | names (compared as pointers), scopes, symbols, types, sizes, messages |
| `cxx_name.c` | lookup: unqualified, qualified, in classes, argument dependent; access |
| `cxx_spec.c`, `cxx_decl.c` | attributes, specifiers, declarators, enums; namespaces, variables, functions, `using`, bindings |
| `cxx_class.c`, `cxx_special.c`, `cxx_vtab.c` | classes and their layout; implicit members, constructors' initializers, defaulted comparisons; virtual tables, VTTs, thunks |
| `cxx_conv.c`, `cxx_call.c`, `cxx_init.c` | conversion sequences; overload resolution and calls; initialization |
| `cxx_oper.c` | operators, built-in and overloaded, C++20's rewritten ones |
| `cxx_expr.c`, `cxx_expr_op.c`, `cxx_expr_call.c` | expressions, literals, `new` and `delete`; operators and casts; calls, builtins, type traits |
| `cxx_stmt.c` | statements and function bodies |
| `cxx_eval.c`, `cxx_eval_obj.c` | constant evaluation and its objects |
| `cxx_lower.c`, `cxx_low_expr.c`, `cxx_low_base.c` | a function's C++ tree becomes C's tree |
| `cxx_mangle.c` | the names in the object |
| `cxx_unit.c` | what goes into the object: queues, COMDAT groups, data, `type_info`, initialization of globals |
| `cxx_tmpl.c`, `cxx_tmpl_*.c` | templates: instances, declarations, arguments, deduction, class template argument deduction, concepts |
| `cxx_lambda.c` | lambdas: the closure class, captures, the conversion to a function pointer |
| `cxx_eh.c` | `throw`, `try`, handlers, `typeid`, `dynamic_cast` |
| `cxx_std.c` | `std::initializer_list`, `tuple_size`, `tuple_element`, `get`: what the language itself uses from the library |

### Some of the design

- **Initializers are built in place.** An initializer is "a prvalue of the type", and the class and array ones are made directly in the
  object they initialize. That way C++17's guaranteed copy elision comes out by itself: nothing makes a temporary unless the tree says so.
- **Overloads:** `cx_ics()` only looks at a conversion sequence, `cx_resolve()` compares the candidates' sequences and picks the best,
  `cx_apply()` builds the tree. C++20's rewritten operators are tried only when no operator the user wrote fits.
- **Constants:** objects are bytes plus a list of the pointers in them. Whatever is not certain is "not a constant", and then the program
  computes it when it runs; the reason is kept for the message.
- **Templates** keep the position of their tokens. Making something from a template parses those tokens again, with the parameters bound to
  the arguments. The parser can save its state, go anywhere in the file and come back, so an instantiation is the normal parser with
  another scope around it: there is no second tree and no substitution in trees. Deduction compares types with a pattern, then reads the
  declaration again with the arguments in a trial mode, where an error only means "does not fit" (SFINAE). Constraints are never made into a
  tree; the tokens are taken apart at `||`, `&&` and brackets.
- **Order of evaluation:** where C++17 fixes an order, the first operand is put into a local first. The orders C++ leaves open are not
  always g++'s.
- **Objects in the file** are emitted when something needs them. Inline functions, implicit members, virtual tables without a key function
  and everything made from templates go into section groups with g++'s names. A name that nothing defines and nobody else can define is an
  error with its place.
- **Exceptions** follow the Itanium ABI. Every call knows the list of what must be destroyed at its place; when the function is done, one
  landing pad is made for each different list. A call in a `noexcept` function gets no table entry, so the unwinder calls
  `std::terminate`. Both code generators report each call and frame to `ehframe.c`, which writes `.eh_frame` and `.gcc_except_table`.

### Adding something

- **A builtin function:** its name into `pp_cxx_builtins[]` (`pp_dir.c`, for `__has_builtin`) and a case in `builtin()` in
  `cxx_expr_call.c`. What C's builtins know works already. If it can stand in a constant expression, also in `intrin()` in `cxx_eval.c`.
- **A type trait:** the table in `cx_trait()` (`cxx_expr_call.c`).
- **An attribute:** `std_attrs()` and `cx_attrs()` in `cxx_spec.c`.
- **A new kind of expression:** a kind in `cxx.h` with its fields described, then five places: the parser that makes it,
  `cx_has_effects()` and `cx_noexcept_of()` in `cxx_expr.c`, `ex()`/`lv()`/`bld()` in `cxx_eval.c`, `val()`/`glv()`/`eff()`/`build()` in
  `cxx_low_expr.c`. Each has a safe default (has effects, not a constant, an internal error).
- **A new kind of statement:** `cx_stmt()`, `xs()` in `cxx_eval.c`, `stmt()` in `cxx_lower.c`.
- Then a program that uses it, compared with g++ by its output at `-O0`, `-O1` and `-O2`, and wrong uses of it that must each give one
  error on the right line. Randomly generated programs (class trees, expressions, objects that report when they are made and destroyed) have
  found more than written tests; they are worth writing for new parts too.

## Limits

These give an error:

- more than 60 arguments in a call; more than 64 temporaries bound to references in one expression;
- more than 900 template instantiations inside each other, more than 500 functions with deduced results;
- template arguments of class type with pointers, references, bit-fields or unions in them; members of partial specializations of member
  class templates defined outside; more than two template heads; defaulted function templates; explicit specializations of variables in a
  class;
- a variadic virtual function with a covariant result;
- bit-fields of `__int128`, and bit-fields wider than their type;
- structured bindings of a class with an anonymous union;
- `goto` out of a statement expression while temporaries around it live; the address of a label; `_Complex`.

Not a constant, although the standard allows it: objects with virtual bases, `asm`, `goto`, local statics of a `constexpr` function,
128-bit division. Constant evaluation stops after 40 million steps (1 million when it only tries) or 512 calls deep.

Different from g++:

- Functions made from constrained templates get names of this compiler's own, so objects of both compilers that share one each keep their
  own copy.
- Unqualified names are also found in dependent base classes. A `requires` expression outside a template gives false where g++ gives an
  error.
- A call that the standard calls ambiguous, which g++ takes with a warning, is refused. So is a constant expression that overflows in front
  of a comparison.
- The type of `x.bits++` and of `c ? x.bits : y.bits` is the declared type, as in other compilers.
- Accepted as g++ takes them: string literals for `char *`, narrowing of non-constant values in braces.
- When a destructor that `delete` calls throws, the memory is not given back. `typeid` and `dynamic_cast` are never constant expressions.
  When an exception leaves a half-made aggregate or array, temporaries and finished parts are destroyed strictly backwards.
- The compiler keeps all its memory until it exits. A file with much of the library can need several GB; deep template nesting needs up to
  4 MB of stack.
