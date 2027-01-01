# compiler/: DeviOS's own compiler, assembler, linker and archiver

Everything DeviOS is made of is compiled with what is in this folder, this folder too. It is C without a C library, in
the dialect the compiler itself takes (`docs/c-dialect.md`). C++ is explained in `docs/cxx.md`.

| Program | On the PC (`make compiler/...`) | In DeviOS | Its files |
|---|---|---|---|
| C and C++ compiler | `hostcc` | `/usr/bin/cc`, `/usr/bin/c++` (`cc64.bin`) | `CC_FILES` and `CXX_FILES` in the Makefile |
| Assembler (nasm's language) | `hostas` | `/usr/bin/as` | `as_*.c`, `asld_*.c` |
| Linker (GNU ld's) | `hostld` | `/usr/bin/ld` | `ld_*.c`, `asld_*.c` |
| Archiver (GNU ar's) | `hostar` | `/usr/bin/ar` | `ar_main.c`, `asld_*.c` |

## The way of a program

    text -- pp.c, pp_dir.c --> pp-tokens -- lex.c --> Token[] -- parse64*.c --> a tree with types (cc.h, cc64.h)
                                                         \-- cxx_*.c: C++'s tree -- cxx_lower.c --/        |
        object file <-- elf64.c <-- x64*.c (-O0)  or  opt_*.c: IR, passes, registers, code (-O1, -O2) <-----/

1. The driver (`main.c` in DeviOS, `hostcc.c` on the PC) reads the command line and the file, then calls `lex()`, `parse()` and
   `codegen_obj()`. `main.c` also calls the linker.
2. `lex()` preprocesses the file and what it includes and makes the parser's tokens.
3. `parse()` reads them once, settles every type and makes every conversion a node. A C++ file goes to `cx_unit()`: its tree
   is lowered to C's nodes, only what is needed, after the whole file has been read.
4. `codegen_obj()` takes function after function. With `-O1` and `-O2` `opt_func()` tries first; what it does not know, the plain
   generator of `x64*.c` compiles. The objects, the strings and the relocations go to `elf64.c`, which writes the file.

The first error stops the parser. `cc_error()` collects the messages, the driver prints them.

## The files

| | |
|---|---|
| `cc.h`, `cc64.h` | **read these first**: tokens, types, the tree; symbols, what the parts call of each other |
| `util.c` | strings, memory, growing arrays, 64-bit division and 128-bit products |
| `pp.c`, `pp_dir.c`, `lex.c` | macros and pp-tokens; directives, `#if`, includes; literals, keywords, messages (`lex.h`) |
| `parse64_type.c`, `_decl.c`, `_const.c` | types, scopes, attributes; declarations, layout of structs, `.note.dvlayout`; conversions and constants |
| `parse64_expr.c`, `_builtin.c`, `_init.c`, `parse64.c` | expressions, VLAs, calls; `__builtin_*` and atomics; initializers; statements, functions, `parse()` (`parse64.h` for C++, too; `parse64_int.h`) |
| `x64_enc.c`, `x64_expr.c`, `x64.c` | `-O0`: instructions; expressions, inline asm; statements, data, functions, `codegen_obj()` (`x64.h`) |
| `opt_ir.c`, `opt_low_expr.c`, `opt_lower.c` | the optimizer's IR (`opt.h`): building it; expressions; statements, calls, inlining, `opt_func()` |
| `opt_pass.c`, `opt_mem.c`, `opt_loop.c` | the passes: constants, copies, dead code; widths, memory, small structs; loops |
| `opt_ra.c`, `opt_emit.c` | registers; machine code |
| `codegen.c`, `gas.c`, `gas_out.c` | the encoder for inline asm; the assembler for `.s` files and file-scope asm; its layout and fixups |
| `elf64.c`, `ehframe.c`, `fpconst.c` | the object file; the tables for exceptions; floating constants computed with integers |
| `dwarf.c` | `-g`: the DWARF debug information |
| `cxx.h`, `cxx_base.c`, `cxx_name.c` | C++: every structure and shared function; atoms, scopes, types; finding names |
| `cxx_spec.c`, `cxx_decl.c`, `cxx_stmt.c`, `cxx_lambda.c` | specifiers, declarators, enums; declarations, namespaces; statements; lambdas |
| `cxx_class.c`, `cxx_special.c`, `cxx_vtab.c` | classes and their layout; constructors and the other special members; virtual tables |
| `cxx_expr.c`, `_expr_op.c`, `_expr_call.c`, `cxx_oper.c` | reading expressions, `new`; operators and casts; calls, builtins, traits; overloaded operators |
| `cxx_conv.c`, `cxx_call.c`, `cxx_init.c` | conversions; overload resolution and calls; initialization |
| `cxx_tmpl.c`, `_arg.c`, `_ded.c`, `_con.c`, `_decl.c`, `_ctad.c` | templates: instances; arguments; deduction; concepts; reading `template <...>`; class template arguments |
| `cxx_eval.c`, `cxx_eval_obj.c` | constant expressions run; the objects they work on |
| `cxx_lower.c`, `cxx_low_expr.c`, `cxx_low_base.c` | C++'s tree to C's: functions, statements, exceptions; expressions, building objects; the tools for it |
| `cxx_unit.c`, `cxx_mangle.c`, `cxx_eh.c`, `cxx_std.c` | what goes into the object file; names; `throw`, `try`, `typeid`; the library's names the language uses |
| `as_*.c`, `ld_*.c`, `ar_main.c` | `as.h` and `ld.h` say which file does what; `asld_util.c` is what they share |
| `runtime.c`, `rt.h` | the start and the system calls of every program linked without a C library; `host_runtime.c`, `asld_host.c` on the PC |
| `include/`, `cxxrt/`, `c++` | the compiler's own headers, C's and C++'s; the C++ library's compiled half; `c++` for the PC |

A private header (`cxx_tmpl.h`, `x64.h`, ...) holds what the files of one part share and nobody else needs.

## Changing it

- A new file goes into `CC_FILES` or `CXX_FILES`; `build.dv` reads the lists from the Makefile. `as_*.c`, `ld_*.c` and
  `ar_*.c` are found by their names.
- The compiler that a compiler builds must be the same again: `cc64.bin` compiled by itself is `cc64.bin`.
