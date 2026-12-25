/* cxx.h -- the C++ front end: what its files share.
 *
 *   cxx_base.c    names (atoms), scopes, symbols, types, messages
 *   cxx_name.c    lookup (unqualified, qualified, class members, ADL), qualified names
 *   cxx_spec.c    a declaration's parts: attributes, specifiers, declarators, parameters, enums
 *   cxx_decl.c    declarations: names, namespaces, variables, functions, using
 *   cxx_class.c   classes: members, layout, questions about them
 *   cxx_special.c the special members, constructors' initializers, implicit and defaulted bodies
 *   cxx_vtab.c    virtual functions: slots, virtual tables, VTTs, thunks
 *   cxx_conv.c    conversions
 *   cxx_call.c    overload resolution, calls
 *   cxx_init.c    initialization
 *   cxx_oper.c    operators with class and enum operands: candidates, the built-in ones, C++20's rewritten ones
 *   cxx_expr.c    expressions: reading them, literals, new and delete (_op.c: operators and casts,
 *                 _call.c: calls, builtins, type traits)
 *   cxx_stmt.c    statements and function bodies
 *   cxx_eval.c    constant evaluation: runs the tree of constexpr functions (_obj.c: objects, calls)
 *   cxx_lower.c   the C++ tree of a function -> the C tree x64.c and opt_*.c compile
 *                 (cxx_low_expr.c: expressions, cxx_low_base.c: the tools)
 *   cxx_mangle.c  the names of the Itanium C++ ABI
 *   cxx_unit.c    the translation unit: what is emitted, virtual tables, type_info, initialization
 *   cxx_tmpl.c    templates: instances (_decl.c, _arg.c, _ded.c, _ctad.c, _con.c)
 *
 * How it works, and how to add to it: docs/cxx.md.
 *
 * The parser reads Token[] once, does the semantic work on the way and builds a
 * typed tree of Nodes: the C front end's (cc64.h), where Node.type is the C++ type
 * and Node.cat the value category, plus the N_cx* kinds below.  Nothing is lowered
 * then: cxx_eval.c can run a tree, and cxx_lower.c turns it into C's tree when the
 * function is known to be needed.
 *
 * Freestanding, and written in the C the compiler itself accepts. */
#ifndef CXX_H
#define CXX_H

#include "cc64.h"
#include "fpconst.h"
#include "parse64.h"

typedef struct CxSym   CxSym;
typedef struct CxScope CxScope;
typedef struct CxClass CxClass;
typedef struct CxFunc  CxFunc;
typedef struct CxParam CxParam;
typedef struct CvObj   CvObj;

/* ------------------------------------------------------------------ */
/* types: C's Type; what C++ tells apart is in Type.cx */
enum {
    CX_NONE = 0,
    CX_LLONG,                   /* long long (T_long / T_ulong) */
    CX_WCHAR, CX_CHAR8, CX_CHAR16, CX_CHAR32,
    CX_NULLPTR,                 /* std::nullptr_t: T_ptr to void */
    CX_LREF, CX_RREF,           /* a reference: T_ptr, ptr_to = what it refers to */
    CX_MEMPTR,                  /* a pointer to a data member: T_long (the offset, -1 = null); ptr_to = its type, mcls = the class */
    CX_MEMFN,                   /* a pointer to a member function: T_struct of {ptr, adj}; ptr_to = the T_func, mcls */
    CX_AUTO, CX_DAUTO,          /* auto, decltype(auto): placeholders until deduced */
    CX_TPARM,                   /* a template parameter, in patterns to deduce from: cs = its symbol, val = its number, -1 = any other type that depends on one */
    CX_TEXP                     /* in a pattern: ptr_to ... , a pack expansion */
};
/* Type.fq of a T_func */
enum { FQ_CONST = 1, FQ_VOLATILE = 2, FQ_LREF = 4, FQ_RREF = 8, FQ_NOEXCEPT = 16 };

extern Type *ty_llong, *ty_ullong, *ty_wchar, *ty_char8, *ty_char16, *ty_char32, *ty_nullptr, *ty_auto, *ty_dauto;

/* ------------------------------------------------------------------ */
/* the tree: Node.cat, Node.cxf, and the kinds only C++ has */
enum { CAT_PR = 0, CAT_LV, CAT_XV };        /* prvalue, lvalue, xvalue */

enum {
    CXF_ZERO = 1,               /* the literal 0: a null pointer constant */
    CXF_PAREN = 2,              /* written in parentheses */
    CXF_QUAL = 4,               /* a qualified name: no virtual call, no ADL */
    CXF_VIRT = 8,               /* N_call: through the virtual table */
    CXF_EXTEND = 16,            /* N_cxtemp: lives as long as the reference bound to it */
    CXF_LISTINIT = 32,          /* N_cxlist written T{...} / N_cxctor made from a list */
    CXF_NOTNULL = 64,           /* N_cxbase: the pointer is known not to be null */
    CXF_CONVD = 128,            /* already through a user-defined conversion */
    CXF_IMPLICIT = 256,         /* made by the compiler (implicit this, ...) */
    CXF_ORDER = 512,            /* N_call: C++17 wants the first argument evaluated before the others (<<, [], ...) */
    CXF_RORDER = 1024,          /* ... the others before the first (assignment operators); N_binop: b before a (1[p]) */
    CXF_NOADL = 2048,
    CXF_ELIDED = 4096,          /* a cast that did nothing */
    CXF_NARROW = 8192,          /* checked for narrowing already */
    CXF_FNTRY = 16384           /* N_cxtry: the whole body of a function */
};

enum {
    /* expressions */
    N_cxover = N_cxfirst,       /* a set of functions not resolved yet: set (sval), a = the object or 0 */
    N_cxlist,                   /* { a, b, ... }: params = the elements, ival = how many */
    N_cxdesig,                  /* in an N_cxlist: .name = a */
    N_cxctor,                   /* a class prvalue: cs = the constructor, params = its arguments; op = 1: zero the object first */
    N_cxagg,                    /* a class / array prvalue: params = N_cxitem; op = 1: zero the object first */
    N_cxitem,                   /* in an N_cxagg: val64 = the offset, type, b = its initializer, field for a bit-field */
    N_cxfill,                   /* an array prvalue: every element from the initializer a */
    N_cxzero,                   /* a class / array prvalue, all zero */
    N_cxload,                   /* a class / array prvalue: a copy of the bytes of the glvalue a */
    N_cxacopy,                  /* an array prvalue: elements copied / moved (b = the element's initializer from sym) from a */
    N_cxtemp,                   /* a glvalue: a temporary object made from the prvalue a */
    N_cxbase,                   /* a (a pointer, or a class glvalue) seen as a base class (op = 0) or as a derived one
                                 * (op = 1): ival = the offset, strct = the virtual base passed or 0 */
    N_cxpmcall,                 /* the callee of (o.*p)(): a = the object's address, b = the member pointer */
    N_cxnew,                    /* type = the pointer; cs = operator new, params = its arguments; a = the count or 0,
                                 * b = the initializer or 0; op = the cookie's size; default_case = N_ident of operator delete */
    N_cxdelete,                 /* a = the pointer; cs = operator delete; b = N_ident of the destructor or 0; op = 1: array,
                                 * ival = the cookie's size, cxf CXF_VIRT */
    N_cxdtor,                   /* p->~T(): a = the object's address, cs = the destructor */
    N_cxthis,                   /* this (an N_ident of the parameter, before the function is known) */
    N_cxthrow, N_cxtypeid, N_cxdyncast,         /* cxx_eh.c */
    N_cxvastart,                /* va_start(a) */
    N_cxconst,                  /* a constant the evaluator computed: sval = the CvObj; a class / array prvalue */
    N_cxisconst,                /* __builtin_is_constant_evaluated() */
    N_cxinitlist,               /* a std::initializer_list prvalue: a = the array prvalue, ival = the count */
    N_cxbitcast,                /* __builtin_bit_cast: the bytes of the glvalue a as type */
    N_cxovf,                    /* __builtin_add_overflow and its kin: *c = a op b, true when that is not the exact result */
    /* statements */
    N_cxdecl,                   /* a local variable: cs, a = the initializer or 0, b = N_ident of its destructor or 0;
                                 * sval = its CxScope, ival = its number there (CxMark) */
    N_cxstatic,                 /* a local static that needs a guard: the same */
    N_cxtry, N_cxcatch,         /* try, its handlers: cxx_eh.c */
    N_cxcount
};

/* ------------------------------------------------------------------ */
#define NK(n) ((int)(n)->kind)          /* a node's kind: NodeKind or N_cx* */
enum { OP_CMP3 = OP_COUNT };            /* <=> of two scalars: -1, 0, 1, and 2 for unordered (type signed char) */
#define NSET(n) ((CxSet *)(void *)(n)->sval)            /* an N_cxover's functions */

/* sets of functions */
typedef struct CxSet CxSet;
struct CxSet { CxSym **v; int n, cap; int adl; void *targs; };

/* ------------------------------------------------------------------ */
/* scopes */
enum { SC_NS = 1, SC_CLASS, SC_ENUM, SC_FUNC, SC_BLOCK, SC_TMPL,
       SC_LOOK };               /* no scope of its own: the class sym is looked into on the way out (the T of A::operator T) */
typedef struct { const char *name; CxSym *sym; CxSym *tag; } CxBind;      /* tag: a class / enum the other name hides */
struct CxScope {
    int       kind;
    CxScope  *up;               /* the scope around it */
    CxSym    *sym;              /* the namespace, class, enum or function; 0 = the global namespace, a block */
    CxBind   *tab;              /* a hash table by atom */
    uint32_t  cap, n;
    CxScope **use;              /* using namespace: the namespaces */
    int       nuse, capuse;
    CxScope **inl;              /* inline namespaces directly inside */
    int       ninl;
    int       is_inline;
    int       depth;
    int       ndecl;            /* blocks: automatic variables with an initializer so far (jumps past them) */
    int       nunnamed;         /* unnamed classes and enums so far (mangling) */
    int       packs;            /* some of its names are parameter packs (cxx_tmpl.c) */
    int       head;             /* blocks: the names of a condition or a loop's head: the statement's own block cannot have them again
                                 * (1: but a function, 'extern' or using-declaration can, as g++ has it) */
    int       is_try;           /* blocks: around the block of a try, or a handler */
};

/* ------------------------------------------------------------------ */
/* symbols */
enum { CS_NS = 1, CS_TYPEDEF, CS_CLASS, CS_ENUM, CS_ENUMC, CS_VAR, CS_FIELD, CS_FUNC,
       CS_USING,                /* a using-declaration: under = what it names */
       CS_BIND,                 /* a structured binding: init = the lvalue it stands for */
       CS_TMPL, CS_TPARAM };
enum { AC_PUBLIC = 0, AC_PROTECTED, AC_PRIVATE };
enum {
    SF_STATIC = 1,              /* internal linkage; a static member; a static local */
    SF_EXTC = 2,                /* extern "C" */
    SF_INLINE = 4,
    SF_CONSTEXPR = 8,
    SF_CONSTEVAL = 0x10,
    SF_CONSTINIT = 0x20,
    SF_EXTERN = 0x40,
    SF_THREAD = 0x80,
    SF_VIRTUAL = 0x100,
    SF_PURE = 0x200,
    SF_OVERRIDE = 0x400,
    SF_FINAL = 0x800,
    SF_EXPLICIT = 0x1000,
    SF_DELETED = 0x2000,
    SF_DEFAULTED = 0x4000,      /* = default */
    SF_IMPLICIT = 0x8000,       /* made by the compiler */
    SF_HIDDEN = 0x10000,        /* a friend nobody declared yet: only ADL sees it; what only a block declared: seen there */
    SF_MUTABLE = 0x20000,
    SF_NOEXCEPT = 0x40000,
    SF_DEFINED = 0x80000,
    SF_LOCAL = 0x100000,        /* an automatic variable; of a CS_USING: a function or variable declared in a block
                                 * (a CS_USING with SF_EXTC: a C name that another namespace declared first) */
    SF_PARAM = 0x200000,
    SF_INJECTED = 0x400000,     /* a class's own name inside it */
    SF_WEAK = 0x800000,
    SF_USED = 0x1000000,
    SF_BUSY = 0x2000000,        /* being worked on (deduction, evaluation) */
    SF_LINKED = 0x4000000,      /* a local class / function's name already counted (mangling) */
    SF_TRIVIAL = 0x8000000,     /* a special member that does nothing but copy bytes, or nothing */
    SF_USERPROV = 0x10000000,   /* user-provided: written by the user and not = default at first */
    SF_NODISCARD = 0x20000000,
    SF_DEFINING = 0x40000000,   /* its own initializer is being parsed */
    SF_NORETURN = 0x80000000u
};
struct CxSym {
    int         kind;           /* CS_* */
    uint32_t    fl;             /* SF_* */
    const char *name;           /* an atom; operators, constructors: the cx_n_* and cx_opname atoms */
    CxScope    *scope;          /* where it is a member; for a block-scope extern: the namespace */
    Type       *type;
    CxSym      *next;           /* the next one of the same name in this scope (overloads) */
    CxSym      *mnext;          /* a class's members, in order */
    uint8_t     access;         /* AC_* */
    uint8_t     cstate;         /* a variable's constant value: CV_* */
    const char *file;
    int         line;
    int         seq;            /* the order of declaration, for two-phase lookup */
    CcSym      *low;            /* the back end's symbol */
    uint8_t     ind;            /* a variable in the function being lowered: low holds its address */
    uint8_t     ustate;         /* cxx_unit.c: UV_* */
    uint8_t     lk;             /* cxx_unit.c: its linkage */
    CxScope    *ns;             /* CS_NS: its scope (an alias: the other one's) */
    CxClass    *cls;            /* CS_CLASS; CS_TYPEDEF of one: 0 */
    CxFunc     *fn;             /* CS_FUNC */
    Field      *field;          /* CS_FIELD */
    long long   val;            /* CS_ENUMC; CS_ENUM: 1 = scoped, | 2 = fixed underlying type, | 4 = defined;
                                 * CS_FIELD: 1 = [[no_unique_address]] */
    CxScope    *members;        /* CS_ENUM: the enumerators' scope */
    Type       *prom;           /* CS_ENUM without a fixed underlying type: what the integral promotions make of it */
    CxSym      *under;          /* CS_USING; CS_FIELD, the name of a member of an anonymous union in the class around
                                 * it: the union's own field there, and enext = the member in the union */
    Node       *init;           /* CS_VAR: the initializer; CS_BIND: the lvalue; CS_FIELD: the parsed default member initializer */
    int         tokinit;        /* CS_FIELD: the token of its default member initializer, 0 = none */
    CvObj      *cval;           /* CS_VAR, CS_FUNC: the object the evaluator knows it as; CV_CONST: with its value */
    CvObj      *ev;             /* ... an automatic variable while its function is being evaluated */
    CxSym      *infn;           /* a local entity: the function around it */
    int         disc;           /* a local entity: its number among the same names there (mangling) */
    CxSym      *enext;          /* cxx_unit.c: variables in order */
    const char *mangled;
    const char *section, *alias, *asmname;
    uint32_t    align;          /* alignas / aligned() */
    int         vis;
    /* templates: what this was made from, and with which arguments */
    CxSym      *tmpl;
    void       *targs;
    void       *tinfo;
};
/* CxSym.cstate */
enum { CV_UNKNOWN = 0, CV_BUSY, CV_CONST, CV_NOT };

/* ------------------------------------------------------------------ */
/* functions */
enum { FN_PLAIN = 0, FN_CTOR, FN_DTOR, FN_CONV };
enum { BODY_NONE = 0, BODY_TOKENS, BODY_BUSY, BODY_DONE, BODY_SYNTH };
struct CxParam {
    const char *name;           /* 0 = unnamed */
    Type       *type;           /* as declared, arrays and functions decayed */
    Token      *tok;
    int         deftok;         /* the token its default argument starts at, 0 = none */
    Node       *def;            /* ... parsed: the initializer of the parameter */
    Node       *defloc;         /* ... parsed, but it asks for the place of the call (__builtin_LINE()): once more for each */
    CxScope    *defscope;
    uint8_t     defbusy;
    uint8_t     pack;           /* an element of a parameter pack: CxFunc.packs has the name */
    CxSym      *var;            /* the parameter in the body */
    CxParam    *next;
};
/* the parameters at ... at + n - 1 are the pack `name' */
typedef struct CxPackP CxPackP;
struct CxPackP { const char *name; int at, n; CxPackP *next; };
typedef struct CxMemInit CxMemInit;
struct CxMemInit {              /* a constructor's initializations, in the order they happen */
    CxClass    *base;           /* a base class ... */
    int         virt;           /* ... a virtual one */
    CxSym      *member;         /* ... or a member */
    Node       *init;           /* the prvalue (the address for a reference); 0 = nothing to do */
    CxMemInit  *next;
};
struct CxFunc {
    int         what;           /* FN_* */
    int         op;             /* an operator function: its token (TOK_LPAR (), TOK_LBRACK [], TOK_NEW, ...) */
    CxParam    *params;
    int         nparams, nreq;  /* all, and those without a default argument */
    CxPackP    *packs;
    CxClass    *cls;            /* a member's class */
    int         body;           /* BODY_* */
    int         tokbody;        /* BODY_TOKENS: the token of '{', ':' or try */
    int         toknoex;        /* the token of a noexcept( expression to parse later, 0 = none */
    int         tokreq;         /* of its requires clause, 0 = none; read in reqscope */
    CxScope    *reqscope;
    int         reqst;          /* 1 = it is true, 2 = false */
    uint8_t     noexspec;       /* the declaration says noexcept or noexcept(...) */
    CxScope    *scope;          /* the scope the body is parsed in */
    int         limit;          /* names declared after this are not seen by the body (two-phase lookup), 0 = all */
    Node       *tree;           /* BODY_DONE: the body, an N_block */
    CxMemInit  *inits;          /* a constructor's */
    CxSym      *deleg;          /* a constructor that delegates */
    CxSym      *thisv;          /* the parameter this */
    CxSym      *nrvo;           /* the variable built in the place of the result */
    CcSym      *low2, *low0;    /* constructors and destructors: the base object variant C2 / D2, the deleting one D0 */
    int         vslot;          /* its slot in the class's virtual table, -1 = none */
    CxSym      *vfinal;         /* the function of the base class it overrides first */
    CxSym      *inherited;      /* an inherited constructor: the base's */
    int         need;           /* cxx_unit.c: the variants asked for (NEED_*) */
    int         done;           /* ... and made */
    int         nlabels;
    struct CxLocal *locals;     /* the names of local entities so far (mangling) */
    int         nunnamed;       /* unnamed local types so far (mangling) */
    CxSym      *enext;          /* cxx_unit.c: the queue */
    int         autoret;        /* declared with the return type auto */
    Type       *autopat;        /* ... that type, before it is deduced */
};
enum { NEED_FN = 1, NEED_BASE = 2, NEED_DEL = 4 };

/* ------------------------------------------------------------------ */
/* classes */
typedef struct {
    CxClass  *cls;
    uint8_t   access, virt;
    uint32_t  off;              /* a direct non-virtual base: its offset */
    Field    *fld;              /* ... as a field of the StructDef (the argument classes need it) */
} CxBase;
typedef struct { CxClass *cls; uint32_t off; } CxVBase;     /* a virtual base and its offset in the complete object */

/* a virtual function's slot in a class's primary virtual table */
typedef struct {
    CxSym    *fn;               /* the final overrider seen from this class */
    CxSym    *intro;            /* the function the slot was made for */
    uint8_t   dtor;             /* 1 the complete destructor D1, 2 the deleting one D0 */
} CxVSlot;

struct CxClass {
    CxSym     *sym;
    StructDef *sd;
    Type      *type;            /* without cv */
    CxScope   *scope;
    CxSym     *members, *mtail; /* in order of declaration (mnext) */
    CxBase    *bases;
    int        nbases, capbases;
    CxVBase   *vb;              /* every virtual base, direct or not, in the order they are initialized */
    int        nvb;
    uint8_t    is_union, is_final, is_abstract, is_poly, dyn /* has a virtual table */, defining, complete, unnamed,
               is_empty, is_pod /* for the purpose of layout */, is_agg, is_stdlayout, is_local, literal, declared;
    uint8_t    nontriv_call;    /* passed and returned through memory by address */
    uint8_t    triv_ctor, triv_copy, triv_move, triv_cassign, triv_massign, triv_dtor;     /* the special members are trivial */
    uint8_t    user_ctor, user_dtor, has_nsdmi, has_ref, has_constm, has_mutable;
    uint8_t    decl_copy, decl_move, decl_cassign, decl_massign, decl_dtor, decl_ctor;     /* declared by the user */
    uint8_t    has_empty;       /* an empty class is somewhere inside (or it is one) */
    uint8_t    nearly;          /* nothing but a virtual pointer */
    uint8_t    has_fields;      /* members of its own, a bit-field without a name counts */
    uint8_t    anon;            /* an anonymous union or struct: its members are the enclosing class's */
    uint8_t    tmplctor;        /* it has constructor templates */
    uint8_t    lk;              /* cxx_unit.c: its linkage */
    int        limit;           /* cx_seq when it was complete: what its default member initializers may see */
    uint32_t   nvsize, nvalign, dsize, esize /* what is in it; 0: nothing at all */;
    CxClass  **vpre;            /* the virtual bases in the order of the inheritance graph (vb: in that of their constructors) */
    CxClass   *primary;         /* the base whose virtual pointer it shares */
    int        primary_virt;
    CxVSlot   *slot;            /* the virtual functions, in the order of the primary virtual table */
    int        nslot, capslot;
    CxSym     *dtor;
    CxSym     *ctors;           /* the first; more by next */
    CxSet      convs;           /* conversion functions, the bases' too */
    CxSym    **friends;         /* functions and classes */
    int        nfriends, capfriends;
    CxSym     *pend, *pendtail; /* members with something to parse once the class is complete */
    CcSym     *vtab, *vtt, *tinfo, *tname;
    int        vtab_state;
    int        need_vtab;
    CxSym     *keyfn;
    const char *tdname;         /* an unnamed class: the typedef name it got (its name for linkage) */
    struct CxVInfo *vi;         /* the virtual table group's layout (cxx_vtab.c) */
    struct CxTree *tree;        /* the class's subobjects (cxx_vtab.c) */
    struct CxVtt *vttl;         /* the table of virtual tables for the constructors of its bases (cxx_vtab.c) */
    int        nunnamed;        /* unnamed types inside (mangling) */
    uint32_t   pack;
    int        empty_ok;
    struct CxLambda *lam;       /* a lambda's closure (cxx_lambda.c) */
    uint8_t    nocreate;        /* ... without a default constructor and assignment */
    CxClass   *enclosing;       /* a nested class: the class around it */
    void      *tinfo2;
};

/* ------------------------------------------------------------------ */
/* the function being parsed */
typedef struct CxFn CxFn;
/* a place in a function: the scopes around it, and how many variables with something to
 * run each of them had declared there (jumps: what is destroyed, what must not be skipped) */
typedef struct { int n; CxScope **s; int *nd; } CxMark;
typedef struct { const char *name; int id; int defined; Token *use; CxMark at; } CxLabel;
typedef struct { CxLabel *to; CxMark at; Token *tok; } CxJump;         /* N_goto.sval; N_label.sval is a CxLabel */
struct CxFn {
    CxSym    *fn;
    CxSym    *thisv;            /* this, or 0 */
    Type     *ret;              /* the return type; a placeholder until the first return */
    int       ret_auto;
    int       nret;
    CxSym    *nrvo;             /* the one variable every return names */
    int       nrvo_bad;
    int       loops, switches;
    Node     *sw;               /* the switch around */
    CxScope  *sw_scope;
    int       sw_ndecl;
    CxLabel **lbl;
    int       nlbl, caplbl;
    CxJump  **jmp;
    int       njmp, capjmp;
    int       discard;          /* > 0: in the branch of an if constexpr that is not taken */
    int       variadic;
    int       is_ctor, is_dtor;
    int       in_catch;
    int       nlocals;
};

/* everything the parser changes on the way, to go somewhere else and back */
typedef struct {
    int p, err;
    CxScope *scope;
    CxFn *f;
    CxClass *cls;
    int uneval, nogt, limit, trap, access_off, constctx;
int indef; } CxPos;

/* ------------------------------------------------------------------ */
/* declarators and specifiers */
enum { SP_TYPEDEF = 1, SP_STATIC = 2, SP_EXTERN = 4, SP_INLINE = 8, SP_CONSTEXPR = 16, SP_CONSTEVAL = 32, SP_CONSTINIT = 64,
       SP_VIRTUAL = 128, SP_EXPLICIT = 256, SP_FRIEND = 512, SP_MUTABLE = 1024, SP_THREAD = 2048, SP_REGISTER = 4096 };
typedef struct {
    Type   *type;               /* 0: none given (constructors, conversion functions) */
    uint32_t sp;                /* SP_* */
    Attr    attr;
    int     nodiscard, noreturn, nua;           /* [[no_unique_address]] */
    Token  *start;
    int     defines;            /* a class or an enum was defined here */
    CxSym  *elab;               /* struct X: the class it only named */
} CxSpec;

/* what a declared name is */
enum { NM_NONE = 0, NM_ID, NM_OPER, NM_CONV, NM_CTOR, NM_DTOR, NM_LITOP };
typedef struct {
    int         kind;           /* NM_* */
    const char *name;           /* the atom to look up */
    Token      *tok;
    int         op;             /* NM_OPER: the token kind */
    Type       *type;           /* NM_CONV: the type; NM_DTOR: the class */
    CxScope    *scope;          /* A::B::name : the scope named, 0 = unqualified */
    int         global;         /* it began with :: */
    CxClass    *cls;            /* the class of that scope, or 0 */
    int         tmpl;           /* template arguments follow */
    void       *targs;
    CxSym      *spec;
} CxName;

typedef struct {
    CxName      nm;
    CxParam    *params;         /* the parameters of the outermost function declarator */
    int         nparams, is_func;
    int         toknoex;
    int         noex;
    uint32_t    virt;           /* SF_OVERRIDE | SF_FINAL */
    int         trailing;       /* auto f() -> T */
    int         tokreq, reqend; /* the token of a trailing requires clause, and behind it */
    int         conc;           /* C auto: the constraint */
    int         parens;         /* the name stood in parentheses */
    int         pack;           /* T ... name */
    CxPackP    *packs;
    int         noreturn;
    Attr        at;             /* attributes after the name or the parameters */
} CxDecl;

/* ------------------------------------------------------------------ */
/* constant values (cxx_eval.c) */
typedef struct CvRel CvRel;
struct CvRel { uint32_t off; CvObj *obj; long long add; CvRel *next; };         /* a pointer stored at off: into obj, at add */
struct CvObj {
    Type     *type;
    uint32_t  size;
    uint8_t  *b;                /* the bytes */
    uint8_t  *set;              /* 1 for every byte that has a value */
    CvRel    *rel;              /* the pointers among them */
    uint32_t  relend;           /* no pointer ends after this */
    CxSym    *var;              /* the variable or function it is, or 0 */
    Node     *str;              /* the string literal it is, or 0 */
    uint8_t   dead, heap, stat, ref;    /* gone; from new; lives as long as the program; its address was taken */
    int       id;               /* when it was made: only what the running evaluation made can change */
    CcSym    *low;              /* cxx_unit.c: a temporary with static storage */
    CvObj    *nfree;
    uint8_t   small[32];
};

/* ------------------------------------------------------------------ */
/* cxx_base.c */
extern CxScope *cx_global, *cx_scope, *cx_std;
extern CxScope *cx_cnames;      /* by name: what has C linkage */
extern CxFn    *cx_f;           /* the function being parsed, 0 outside */
extern CxClass *cx_cls;         /* the class whose members are being parsed, 0 outside */
extern int cx_uneval;           /* inside sizeof, decltype, noexcept: nothing is used */
extern int cx_nogt;             /* '>' ends a template argument list here */
extern int cx_limit;            /* two-phase lookup: namespace names with a larger seq are not seen, 0 = all */
extern int cx_seq;
extern int cx_indef;            /* classes being defined right now */
extern int cx_access_off;
extern int cx_constctx;         /* the value is needed as a constant */
extern int cx_langc;            /* inside extern "C" */

/* atoms of names with a meaning */
extern const char *cx_n_ctor, *cx_n_dtor, *cx_n_conv, *cx_n_std, *cx_n_begin, *cx_n_end, *cx_n_this, *cx_n_init_list,
                  *cx_n_final, *cx_n_override, *cx_n_get, *cx_n_anon, *cx_n_type_info, *cx_n_tuple_size, *cx_n_tuple_element,
                  *cx_n_value, *cx_n_type, *cx_n_main;
const char *cx_opname(int op);  /* the atom "operator+" for a token kind */
const char *cx_intern(const char *s);
uint32_t    cx_atomhash(const char *atom);

void   cx_base_init(void);
void   cx_err(Token *t, const char *fmt, ...);          /* %s string, %d int, %t Type, %y CxSym, %k token */
void   cx_err_at(Node *n, const char *fmt, ...);
void   cx_nyi(Token *t, const char *what);              /* "error: WHAT is not supported" */
void   cx_save(CxPos *p);
void   cx_restore(CxPos *p);
extern int cx_trap;             /* > 0: errors only set perr (trying something) */
char  *cx_fmt(const char *fmt, ...);

CxScope *cx_new_scope(int kind, CxScope *up, CxSym *sym);
CxBind  *cx_find_here(CxScope *s, const char *name);
CxBind  *cx_bind(CxScope *s, const char *name);         /* find or make */
CxSym   *cx_new_sym(int kind, const char *name, Type *t, Token *tok);
void     cx_add_use(CxScope *s, CxScope *ns);
void     cx_set_add(CxSet *s, CxSym *f);
CxScope *cx_ns_of(CxScope *s);                          /* the namespace around a scope */

Type *cx_ref(Type *t, int rv);                          /* T& / T&&, collapsing */
int   cx_is_ref(Type *t);
Type *cx_noref(Type *t);
Type *cx_bare(Type *t);                                 /* no reference, no cv */
int   cx_same(Type *a, Type *b);                        /* the same type */
int   cx_same_uq(Type *a, Type *b);                     /* ... top-level cv aside */
int   cx_same_fn(Type *a, Type *b);                     /* the same parameters and qualifiers (the return type aside) */
int   cx_cv(Type *t);                                   /* 1 const | 2 volatile */
Type *cx_setcv(Type *t, int cv);                        /* exactly this cv */
Type *cx_addcv(Type *t, int cv);
CxClass *cx_class_of(Type *t);                          /* the class of a class type, or 0 */
int   cx_is_class(Type *t);
int   cx_is_enum(Type *t);
int   cx_is_scoped(Type *t);
int   cx_is_int(Type *t);                               /* an integral type (not an enum) */
int   cx_is_arith(Type *t);
int   cx_is_flt(Type *t);
int   cx_is_ptr(Type *t);                               /* an object or function pointer (no reference, no nullptr_t) */
int   cx_is_nullptr(Type *t);
int   cx_is_memptr(Type *t);
int   cx_is_memfn(Type *t);
int   cx_is_scalar(Type *t);
int   cx_is_void(Type *t);
int   cx_is_auto(Type *t);                              /* holds a placeholder */
int   cx_unsigned(Type *t);
Type *cx_memptr(Type *cls, Type *t);
Type *cx_func_type(Type *ret, Node *params, int variadic, int fq);
Type *cx_promoted(Type *t);                             /* after the integral promotions */
Type *cx_common(Type *a, Type *b);                      /* the usual arithmetic conversions */
Type *cx_enum_under(Type *t);
const char *cx_tname(Type *t);
int   cx_complete(Type *t);                             /* 1 = complete (a template class is made now) */
int   cx_need_complete(Type *t, Token *tok);
uint32_t cx_sizeof(Type *t);
Node *cx_mk(int k, Type *t, int cat, Token *tok);
Node *cx_copy(Node *n);
Node *cx_int(long long v, Type *t, Token *tok);
static inline Node *cx_zero(Token *t) { return cx_int(0, ty_int, t); }
static inline int cx_is_ilist(Node *n) { return n && NK(n) == N_cxlist; }         /* { ... } */
void cx_append(Node **head, Node **tail, Node *n);
Token *cx_tok(Node *n);                                 /* a token at a node's place, for messages */
uint32_t cx_hash_str(const char *s);

/* cxx_name.c */
typedef struct {
    CxSym   *sym;               /* the first found (functions: more in set) */
    CxSet    set;               /* functions */
    CxClass *cls;               /* the class a member was found in */
    CxClass *in;                /* the class it was looked up in: the one that names it ([class.access.base]/5) */
    int      ambiguous;
    CxSym   *amb;
} CxLook;
int    cx_lookup(const char *name, CxLook *r, int types);        /* unqualified; types = 1: only classes, enums, typedefs, namespaces */
int    cx_lookup_in(CxScope *s, const char *name, CxLook *r, int types);        /* S::name */
int    cx_lookup_class(CxClass *c, const char *name, CxLook *r, int types);
void   cx_adl(const char *name, Node *args, CxSet *set);
void   cx_look_add(CxLook *r, CxSym *s);
int    cx_look_amb(CxLook *r, const char *name, Token *t); /* the lookup found two things: the error, 1 */
CxSym *cx_strip_using(CxSym *s);
CxSym *cx_tmpl_of(CxSym *s);     /* what a name in front of '<' means: a class's own name inside it is the template it was made from */
static inline int cx_automatic(CxSym *v) { return (v->fl & (SF_LOCAL | SF_STATIC)) == SF_LOCAL; }        /* a variable of a function that is not static */
int    cx_parse_name(CxName *n, int flags);
extern CxClass *cx_first_in;                            /* behind . and ->: the next cx_parse_name() looks up the first name in this class first */
enum { PN_DECL = 1, PN_TYPE = 2, PN_QUIET = 4 };
CxSym *cx_type_at(int *end);                            /* the class, enum or typedef named at P (with ::), or 0; *end = after it */
extern const char *cx_last_comp;
CxSym *cx_class_at(int *end);                          /* the same where only a type can stand: A::A is the class */
Type  *cx_sym_type(CxSym *s);
void   cx_check_access(CxSym *s, CxClass *naming, Type *obj, Token *t);
int    cx_accessible(CxSym *s, CxClass *naming, Type *obj);   /* obj: the type of the object; 0: a pointer to member */
int    cx_base_ok(CxClass *n, CxClass *b);              /* b is an accessible base of n here */
extern int cx_any_base;                                 /* 1: every base is (a cast in C's notation) */
int    cx_qual_access(Token *t);                        /* behind cx_parse_name(): the same for the classes in front of :: */
void   cx_type_access(CxSym *s, Token *t);              /* behind cx_type_at(): may the code name that type? */
void   cx_note_friend(CxSym *who, CxClass *c);
int    cx_is_friend(CxClass *c);                        /* the code being parsed is a member or friend of c */
CxScope *cx_name_scope(CxSym *s);

/* base classes: a path from a class to one of its bases */
typedef struct { int n; CxClass *vb; uint32_t off; } CxPath;
int    cx_base_path(CxClass *d, CxClass *b, CxPath *p); /* 0 = not a base, 1 = one path, 2 = ambiguous; the same class: 1 */
int    cx_derives(CxClass *d, CxClass *b);              /* b is d or a base of it */

/* cxx_spec.c, cxx_decl.c */
void   cx_top(void);                                    /* a declaration at namespace scope */
int    cx_specs(CxSpec *s, int where);                  /* decl-specifier-seq; where: SPW_* */
enum { SPW_NS = 0, SPW_CLASS, SPW_BLOCK, SPW_PARAM, SPW_TYPE, SPW_COND };
Type  *cx_declarator(Type *t, CxDecl *d, int abstract);
Type  *cx_type_id(void);
Type  *cx_ptr_ops(Type *t);                             /* t and the * & && C::* at P */
int    cx_is_type_id(void);                             /* a type-id starts at P */
int    cx_is_specifier(int p);                          /* a decl-specifier starts at token p */
int    cx_is_decl(void);                                /* the statement at P is a declaration */
int    cx_scan_declarator(int mode);
void   cx_skip_balanced(void);                          /* over ( ) [ ] { } at P */
void   cx_skip_init(void);                              /* over an initializer, up to , ; or ) */
CxSym *cx_declare_func(CxSpec *s, CxDecl *d, Type *t, CxScope *in, int friendly);
CxSym *cx_declare_var(CxSpec *s, CxDecl *d, Type *t, CxScope *in);
void   cx_parse_params(CxDecl *d, Node **chain, int *variadic);  /* behind the '(' */
CxScope *cx_param_scope(CxDecl *d);                     /* a scope with them, for what follows in the declarator */
void   cx_take_params(CxFunc *fn, CxDecl *d, Type *t, Token *tok);
int    cx_static_assert(void);
extern Type *cx_this_type;                              /* the class (with cv) this points to in a declarator's noexcept and -> */
extern int  *cx_match;                                  /* by token: where the ( [ { there is closed, else 0 */
extern int   cx_access;                                 /* AC_* of the members being declared */
extern Token *cx_loc_tok;                               /* default arguments: the call, for __builtin_LINE() and so on */
extern int   cx_loc_used;                               /* counts the uses of those */
extern CxSym *cx_loc_fn;                                /* ... and the function the call is in */
void   cx_skip_body(void);                              /* over a function's body, ':' and try included */
int    cx_define_func(CxSym *f, CxDecl *d, int later);  /* at its body (or = default, = delete, = 0): 1 = no ; follows */
Node  *cx_bindings(CxSpec *sp, Type *ty, Node *range);  /* auto [a, b] = init */
CxSym *cx_new_func(const char *name, Type *t, CxScope *in, Token *tok, int what);
void   cx_add(CxScope *in, CxSym *s, Token *t);         /* declare s in a scope */
Node  *cx_simple_decl(int where);                       /* a declaration (SPW_NS, SPW_BLOCK); a block's: its statements */
void   cx_clear_spec(CxSpec *s);
Type  *cx_with_ret(Type *f, Type *ret);
int    cx_skip_angles(void);
void   cx_parse_default(CxSym *f, CxParam *p);
int    cx_scan_specs(void);
int    cx_cond_is_decl(void);                           /* the condition / for-range at P declares: 1 = with an initializer, 2 = for-range */
CxSym *cx_find_fn(CxScope *in, const char *name, Type *t);
CxScope *cx_qual_home(CxScope *in, const char *name, Type *fn, CxScope *here, Token *t);   /* the scope that N::name is declared again for */
int    cx_internal(CxScope *s);                         /* inside an unnamed namespace */
Type  *cx_subst_auto(Type *t, Type *u);
void   cx_check_var_type(Type *t, Token *tok, const char *name);
void   cx_attrs_decl(CxDecl *d);                        /* attributes after a declarator */
int    cx_parse_init(Node **n, Token **t);              /* = x, = {...}, (...), {...} or nothing: IN_* */
Node  *cx_init_var(CxSym *v, int how, Node *n, Token *t);
Token *cx_tok_of(CxSym *s);
void   cx_name_unnamed(Type *ty, const char *name, Type *spec);
Node  *cx_anon_union(CxSpec *sp, CxClass *c, Token *t); /* union { ... }; in a namespace or block */
void   cx_attrs(CxSpec *s);                             /* __attribute__, [[...]], alignas */
Type  *cx_enum_spec(CxSpec *s);
void   cx_empty_decl(CxSpec *sp, Token *t);             /* a ';' right behind the specifiers */
Node  *cx_block_decl(void);                             /* a declaration statement */
extern int cx_hard;                                     /* an error was reported */
void   cx_deduce_auto(CxSym *v, Node *init, Token *t);
Type  *cx_auto_from(Type *pat, Node *init, Token *t, int list);
Node  *cx_var_init(CxSym *v);                           /* parse a variable's initializer */
void   cx_finish_var(CxSym *v, Token *t);
void   cx_using(int in_class, int access);
long long cx_const_int(Token *t, Type **ty);            /* a constant expression of integral type */
int    cx_scan_params(void);
void   cx_noexcept_parse(CxSym *f);
Node  *cx_param_node(Type *t);

/* cxx_class.c, cxx_special.c */
Type  *cx_class_spec(CxSpec *s);
void   cx_class_define(CxClass *c, int access);         /* P at final, ':' or '{': the bases and the members */
void   cx_class_layout(CxClass *c);
void   cx_class_virtuals(CxClass *c, Token *t);         /* (cxx_vtab.c) the slots of its virtual table; abstract or not */
void   cx_class_special(CxClass *c);                    /* the implicit members */
CxSym *cx_find_ctor(CxClass *c, int which);             /* CT_DEFAULT, CT_COPY, CT_MOVE */
CxClass *cx_new_class(const char *name, int is_union, CxScope *in, Token *t);
enum { CT_DEFAULT = 0, CT_COPY, CT_MOVE };
CxSym *cx_dtor(CxClass *c);                             /* the destructor if it does something, else 0 */
int    cx_dtor_nothrow(CxClass *c);                     /* its destructor is noexcept */
int    cx_dtor_implicit_nothrow(CxClass *c);            /* it would be if nothing were said about it */
int    cx_vbase_slot(CxClass *c, CxClass *vb);          /* byte offset from the address point */
void   cx_synth_body(CxSym *f);                         /* an implicit or defaulted member's body */
void   cx_ctor_inits(CxSym *f, int colon);              /* the initializations of a constructor */
int    cx_nothrow_special(CxSym *f);
int    cx_is_trivially_copyable(Type *t);
int    cx_is_trivial_dtor(Type *t);
int    cx_overrides(CxSym *a, CxSym *b);
void   cx_check_defaulted(CxSym *f, Token *t);          /* f() = default outside the class */
int    cx_literal_type(Type *t);
void   cx_inherit_ctors(CxSym *u);                      /* using Base::Base */
int    cx_abi_empty(Type *t);                           /* passed and returned as nothing */
Node  *cx_nsdmi(CxSym *m, Token *t);                    /* a member's default initializer, parsed when it is asked for first */
CxSym *cx_anon_member(CxClass *c, const char *name);    /* a member with a name inside an anonymous struct or union of c */
int    cx_const_default(CxClass *c);                    /* a const object of it needs no initializer */

/* the virtual table group (cxx_vtab.c) */
enum { VC_VCALL = 1, VC_VBASE, VC_TOP, VC_RTTI, VC_FUNC, VC_DTOR1, VC_DTOR0, VC_PURE, VC_NONE };
typedef struct {
    int       kind;             /* VC_* */
    long long val;              /* an offset */
    CxSym    *fn;
    long long adj, vcall;       /* a thunk: this += adj, then this += *(long *)(vptr + vcall) when vcall != 0 */
    long long radj, rvb;        /* a covariant result: += radj, or through the virtual base slot rvb */
    int       rcov;
} CxVComp;
typedef struct { CxClass *cls; long long off; int idx; int virt; } CxVPoint;     /* the subobject cls at off has its address point at entry idx */
typedef struct CxVInfo {
    CxVComp  *c; int n, cap;
    CxVPoint *pt; int npt, cappt;
} CxVInfo;
CxVInfo *cx_vtable(CxClass *c);
CxVInfo *cx_ctor_vtable(CxClass *base, long long off, CxClass *most);           /* base's, while it is built inside most */
int      cx_vpoint(CxVInfo *v, CxClass *c, long long off);
int      cx_thunks(CxSym *f, int dtor, CxVComp **out);  /* the thunks that go with f (dtor: 0, 1 = D1, 2 = D0) */
/* the VTT: the address points a constructor gets when it builds a base of something else */
typedef struct { CxClass *in; long long inoff; int idx; } CxVttEnt;             /* in = 0: the class's own table, else base in at inoff's */
typedef struct { CxClass *cls; int virt; int at; } CxVttSub;                    /* where the VTT for a direct base (or a virtual one) starts */
typedef struct CxVtt {
    CxVttEnt *e; int n, cap;
    CxVttSub *s; int ns, caps;
} CxVtt;
CxVtt   *cx_vtt(CxClass *c);
int      cx_vtt_sub(CxClass *c, CxClass *base, int virt);
/* where a class has virtual table pointers: at off in a complete object; with virtual bases also as
 * vb (0 = the object itself) + in; idx = the address point in the class's own table; vtt = the VTT entry, -1 = none */
typedef struct { long long off, in; CxClass *vb; int idx, vtt; } CxVptr;
int      cx_vptrs(CxClass *c, CxVptr **out);
CxSym   *cx_final_overrider(CxClass *c, CxSym *f);      /* what a virtual call of f on an object of exactly class c calls */

/* cxx_conv.c, cxx_call.c, cxx_init.c */
enum { IC_NONE = 0, IC_STD, IC_USER, IC_ELLIPSIS };
enum { RK_EXACT = 0, RK_PROMO, RK_CONV };
typedef struct {
    uint8_t kind;               /* IC_*, 0 = no conversion */
    uint8_t rank;               /* RK_* of the (second) standard conversion */
    uint8_t lvt;                /* an array-to-pointer or function-to-pointer step */
    uint8_t cvt;                /* CK_*: the main step */
    uint8_t qual;               /* a qualification conversion */
    uint8_t refb;               /* a reference binding: 1 T&, 2 T&& */
    uint8_t rval;               /* ... to an rvalue */
    uint8_t temp;               /* ... to a temporary made for it */
    uint8_t ambig;
    uint8_t list;               /* from a braced list: 1, to an initializer_list: 2 */
    uint8_t rank1;              /* a user conversion's first standard conversion */
    uint8_t noqualref;          /* an implicit object parameter without & or && */
    uint8_t fcv;                /* const and volatile of the object that is converted to a base */
    int     depth;              /* derived to base: how far */
    Type   *from, *to;          /* after the first step / the target without the reference */
    CxSym  *conv;               /* the constructor or conversion function */
    Type   *mid;                /* its result */
    long long bound;            /* list to array: the size */
} CxIcs;
enum { CK_NONE = 0, CK_PROMO, CK_FPROMO, CK_INT, CK_FLT, CK_FLTINT, CK_PTR, CK_VOIDP, CK_MEMPTR, CK_BOOL, CK_BASE, CK_NULL, CK_CLASS, CK_NOEX, CK_LIST, CK_ENUM, CK_STR };
enum { CF_EXPLICIT = 1, CF_NOUSER = 2, CF_CSTYLE = 4, CF_THIS = 8, CF_NARROW = 16, CF_BOOLCTX = 32, CF_COPYLIST = 64, CF_NOCOPY = 128,
       CF_OPER = 256,           /* cx_resolve(): the operands of an operator; a member function takes the first as its object */
       CF_ENUMOP = 512,         /* ... none of them a class: a function needs a parameter of an operand's enumeration type */
       CF_XCONV = 1024,         /* explicit conversion functions, too (not constructors): the operand of a copy constructor in T x(e) */
       CF_GLV = 2048 /* only conversion functions that give what the reference is bound to directly */ };
CxIcs  cx_ics(Node *n, Type *to, int flags);
int    cx_similar(Type *a, Type *b);                    /* the same but for cv at any level */
int    cx_ics_cmp(CxIcs *a, CxIcs *b);                  /* < 0: a is better, > 0: b, 0: neither */
Node  *cx_apply(Node *n, Type *to, CxIcs *ic, int flags, Token *t);
Node  *cx_convert(Node *n, Type *to, int flags, Token *t);      /* implicitly converted (an initializer of type to), or an error */
Node  *cx_rvalue(Node *n);                              /* the value: lvalue-to-rvalue, arrays and functions decay */
Node  *cx_to_bool(Node *n, Token *t);                   /* contextually converted */
Node  *cx_addr_of(Node *n);                             /* the address of a glvalue */
Node  *cx_lref(Node *p, int cat);                       /* *p */
Node  *cx_materialize(Node *n);                         /* a prvalue as a temporary (xvalue) */
Node  *cx_to_base(Node *n, CxClass *b, Token *t, int nocheck);        /* a pointer or class glvalue as a base */
Node  *cx_to_direct(Node *n, CxClass *b, int i, Token *t);            /* ... as its direct base number i; i < 0: its virtual base b */
Node  *cx_to_derived(Node *n, CxClass *d, Token *t);
Node  *cx_cast(Node *a, Type *t);                       /* a scalar conversion node, folded */
Node  *cx_class_copy(Node *n, Type *to, Token *t);      /* a class prvalue from a glvalue of the class */
/* initialization: a prvalue of type to (a reference: the address) */
enum { IN_DEFAULT = 0, IN_VALUE, IN_COPY, IN_DIRECT, IN_LIST, IN_COPYLIST };
extern int cx_init_base;                                 /* 1: the next cx_init() is for a base class (which may be abstract) */
Node  *cx_init(Type *to, int how, Node *args, Token *t);
Node  *cx_list_init(Type *to, Node *list, int copy, Token *t);
int    cx_narrows(Node *n, Type *to);
CxSym *cx_resolve(CxSet *set, Node *obj, Node *args, int flags, CxIcs **ics, Token *t, const char *what);
/* the operator that was chosen: f (rew: 1 = rewritten, 2 = with exchanged operands, too) or the built-in one for the types bi[] */
typedef struct { CxSym *f; CxIcs *ics; int rew; Type *bi[2]; } CxOpSel;
int    cx_resolve_oper(CxSet *s, Type *(*bi)[2], int nbi, Node *a, Node *b, CxOpSel *r, Token *t, const char *what);

/* cxx_oper.c */
int    cx_udt(Node *n);                                 /* of class or enumeration type */
void   cx_op_set(int tok, Node *a, Node *b, CxSet *s, int members_only);
Node  *cx_oper(int tok, Node **a, Node **b, int cxf, Token *t);        /* the call of the user's operator; 0 = the built-in one, a and b made ready for it */
Node  *cx_call_object(Node *f, Node *args, Token *t);   /* f(args) for an object of class type */
Node  *cx_ctx_conv(Node *n, int what, Token *t);        /* a class object as an integer (1) or pointer (2); 0 = it cannot be one */
Node  *cx_call_fn(CxSym *f, Node *obj, Node *args, CxIcs *ics, int cxf, Token *t);
Node  *cx_call_set(CxSet *set, Node *obj, Node *args, int cxf, Token *t);
Type  *cx_composite(Type *x, Type *y);                  /* of two pointers (to members), 0 = none */
Node  *cx_call(Node *f, Node *args, Token *t);           /* any f(args) */
Node  *cx_call_member(Node *obj, const char *name, Node *args, Token *t);      /* obj.name(args) */
CxSym *cx_pick_overload(Node *n, Type *to, Token *t, int quiet);        /* the address of an overloaded function */
Node  *cx_fn_ref(CxSym *f, Token *t);
Node  *cx_default_arg(CxSym *f, CxParam *p, int i, Token *t);
Type  *cx_initlist_elem(Type *t);                       /* std::initializer_list<E>: E, else 0 */
Type  *cx_auto_list(Type *pat, Node *list, Token *t);   /* auto x = {a, b} */
Node  *cx_array_copy(Node *a, Type *to, Token *t);      /* an array prvalue from the elements of the array a */
Node  *cx_xvalue(Node *n);
int    cx_ref_binds(Type *to, Type *from);              /* reference-compatible */
int    cx_nargs(Node *args);
CxSym *cx_ctor_for(CxClass *c, Node *args, int flags, Token *t);
int    cx_can_convert(Node *n, Type *to, int flags);
void   cx_extend(Node *init);                           /* temporaries bound in it live as long as what it initializes */
Node  *cx_list_node(Node *items, Token *t);
int    cx_arr_of_unknown(Type *t);
Field *cx_bitfield_of(Node *n);                         /* the bit-field a glvalue names, or 0 */

/* cxx_expr.c, cxx_expr_op.c, cxx_expr_call.c */
Node  *cx_expr(void);                                   /* with commas */
Node  *cx_assign(void);
Node  *cx_cond(void);
Node  *cx_unary(void);
Node  *cx_cast_expr(void);
Node  *cx_init_clause(void);                            /* an assignment-expression or { ... } */
Node  *cx_braced(void);
Node  *cx_args(TokenKind close);                        /* the arguments up to close */
Node  *cx_binop(int op, Node *a, Node *b, Token *t);    /* op: OP_*; overloaded operators too */
Node  *cx_unop(TokenKind k, Node *a, Token *t, int post);
Node  *cx_assign_op(int op, Node *a, Node *b, Token *t);
Node  *cx_ident(CxLook *lk, CxName *nm, Token *t);      /* a name as an expression */
Node  *cx_member(Node *obj, CxSym *m, CxClass *in, Token *t);
Node  *cx_this(Token *t);
Node  *cx_functional(Type *ty, Token *t);               /* T(...) or T{...}, at the ( or { */
Node  *cx_static_cast(Node *n, Type *to, Token *t, int how);
Node  *cx_subscript(Node *a, Node *i, Token *t);
Type  *cx_decltype(void);                               /* after the ( */
Node  *cx_conv_scalar(Node *n, Type *to);
Node  *cx_var_ref(CxSym *v, Token *t);
Node  *cx_deref(Node *p, Token *t);
int    cx_noexcept_of(Node *n);                         /* no call in it can throw */
int    cx_noexcept_full(Node *n);                       /* ... nor the destructor of the object it makes */
int    cx_has_effects(Node *n);
Node  *cx_new_expr(int global);
Node  *cx_delete_expr(int global);
int    cx_trait(Token *t, Node **out);
CxSym *cx_op_delete(CxClass *c, Type *t, int arr, int global, Token *tok);
Node  *cx_place_delete(CxSym *newfn, CxClass *c, int arr, Token *t);    /* the operator delete that belongs to a placement new, or 0 */

/* cxx_stmt.c */
Node  *cx_stmt(void);
Node  *cx_block(void);
void   cx_parse_body(CxSym *f);                         /* parse a function's body now */
void   cx_need_body(CxSym *f);                          /* ... if it is there and not parsed yet */
CxScope *cx_push(int kind, CxSym *sym);
void   cx_pop(void);
Node  *cx_local_var(CxSym *v, Token *t);
Node  *cx_dtor_ref(Type *t, Token *tok);                /* N_ident of the destructor an object of type t needs, or 0 */
int    cx_local_number(CxSym *fn, const char *name);    /* local entities of one name in a function: 0, 1, ... */
void   cx_bind_params(CxSym *f);                        /* the parameters (and this) as variables in cx_scope */

/* cxx_eval.c */
int    cx_eval_int(Node *n, long long *v);              /* 1 = an integral constant expression */
Node  *cx_fold(Node *n);                                /* the value as a literal when it is a constant scalar, else n */
CvObj *cx_null_obj(Type *t);                            /* what an object is before it is initialized; 0: zeros */
const char *cx_mangle_value(CvObj *o, Type *t);         /* X...E: an object as a template argument; 0: it holds pointers */
int    cx_eval_var(CxSym *v);                           /* its constant value; 1 = there is one (v->cval) */
CvObj *cx_eval_obj(Node *init, Type *t, CxSym *var, int strict, Token *tok);     /* an object built from an initializer, or 0 */
const char *cx_eval_why(void);
Node  *cx_cval_node(CvObj *o, uint32_t off, Type *t, Token *tok);        /* a scalar out of an object as a literal */

/* cxx_lower.c */
/* a place in memory: s at off, or (ind) where the pointer s points, at off.  base: a base class
 * subobject is built there, so its constructor is C2, with the VTT from entry vtt on */
typedef struct { CcSym *s; int ind; long long off; int base, vtt; } CxPlace;
/* what has to be done when control leaves a part of a function, the newest first.  Every call in
 * the C tree carries the list that is in force there (Node.sval, a CxClean *): what an exception
 * out of that call would have to run */
enum { CL_DTOR = 1,             /* destroy the object at `at' (type, an array: every element) */
       CL_ARR,                  /* an array under construction: the elements from `at' up to the pointer `end' */
       CL_DELETE,               /* the constructor in a new-expression: free the memory (call) */
       CL_GUARD,                /* a local static's initialization: __cxa_guard_abort(end) */
       CL_FREEEXC,              /* the object of a throw is being made: __cxa_free_exception(mem) */
       CL_ENDCATCH,             /* in a handler: __cxa_end_catch() */
       CL_TRY,                  /* in the block of a try: call = the N_cxtry, idx = the label of its first handler */
       CL_TERM };               /* nothing may be thrown here: std::terminate() */
typedef struct CxClean CxClean;
struct CxClean {
    CxClean *up;
    uint8_t  kind;              /* CL_* */
    uint8_t  ehonly;            /* only when an exception passes */
    uint8_t  ext;               /* a temporary bound to a reference: it outlives the full expression */
    uint8_t  gone;              /* cxx_lower.c: to be taken out by drop_gone() */
    uint8_t  base;              /* the destructor of a base class subobject: D2 */
    int      vtt;               /* ... and its part of the VTT */
    CxPlace  at;
    Type    *type;
    CcSym   *flag;              /* made only sometimes: this local says whether */
    CcSym   *end;
    CxSym   *var;               /* the variable, or 0 */
    CxScope *scope;             /* ... its place for jumps (CxMark) */
    int      idx;
    Node    *call;              /* CL_DELETE: the N_cxnew */
    CcSym   *mem;               /* ... the local with the memory's address */
    CcSym   *cnt;               /* ... and the one with its size, 0 = not an array */
    Node    *args;              /* ... what a placement operator delete gets behind it */
    CcPad   *pad;               /* the landing pad of the calls with this list, when there is one */
    int      lab;               /* the label of the code that runs this entry and what is behind it, 0 = none yet */
    int      run;               /* ... that code is there */
};
Node  *cx_clean_code(CxClean *c);                       /* the C expression that does it */
void   cx_lower_fn(CxSym *f, int variant);              /* appends an N_func to the program; NEED_* */
void   cx_lower_thunk(CxSym *f, int variant, CxVComp *k, CcSym *sym);   /* one with a covariant result */
int    cx_by_ref(Type *t);                              /* a class passed and returned by address */
int    cx_ret_mem(Type *t);                             /* returned through a hidden pointer */
CcSym *cx_raw_fn(const char *name, Type *t);            /* a runtime function, extern "C" */
Type  *cx_low_fntype(Type *ret);                        /* the C type of a function without parameters */
Type  *cx_low_ftype(CxSym *f, int variant);             /* the C type of a function, with what is hidden in C++ */
int    cx_lower_more(void);                             /* helper functions it wants: 1 = some were made */
/* the function that initializes this file's variables */
void   cx_ginit_start(void);
void   cx_ginit_var(CxSym *v);
int    cx_ginit_end(int tls, const char *name);         /* 0 = nothing to do */
CcSym *cx_ginit_sym(int tls);
int    cx_tls_wrapped(CxSym *v);                        /* 1: a thread_local that has to be asked for through a function */
CcSym *cx_low_tlswrap(CxSym *v);
void   cx_lower_tlswrap(CxSym *v, CcSym *w, CcSym *init, int maybe);
Node  *cx_atexit(CcSym *obj, Type *t, int thread);      /* the call that registers its destructor, or 0 */

/* cxx_mangle.c */
const char *cx_mangle(CxSym *s, int variant);           /* a function or variable; variant: MV_* */
enum { MV_NONE = 0, MV_C1, MV_C2, MV_C5, MV_D0, MV_D1, MV_D2, MV_D5 };
const char *cx_mangle_special(const char *pre, Type *t);        /* _ZTV, _ZTI, _ZTS, _ZTT + type */
const char *cx_mangle_guard(CxSym *v, const char *pre);         /* _ZGV, _ZGR + name */
const char *cx_mangle_thunk(CxVComp *c, int variant);
const char *cx_mangle_ctorvt(CxClass *most, long long off, CxClass *base);
/* a name being written, for cxx_tmpl.c: template arguments and dependent types */
typedef struct { CxSym *s; Type *t; int deep; } CxMgSub;
typedef struct { char *d; uint32_t n, cap; CxMgSub *s; int ns, caps; } CxMangle;
void   cx_mg_c(CxMangle *m, char c);
void   cx_mg_s(CxMangle *m, const char *s);
void   cx_mg_num(CxMangle *m, long long v);
void   cx_mg_type(CxMangle *m, Type *t);
int    cx_mg_sub(CxMangle *m, CxSym *s, Type *t);       /* write a substitution when s (or the type t) was there before */
void   cx_mg_add(CxMangle *m, CxSym *s, Type *t);       /* it can be substituted from now on */

/* cxx_unit.c */
Node  *cx_unit(void);
void   cx_need_fn(CxSym *f, int variant);               /* it is used: emit it */
void   cx_need_var(CxSym *v);
CcSym *cx_low_fn(CxSym *f, int variant);                /* the back end's symbol; NEED_FN, NEED_BASE, NEED_DEL */
CcSym *cx_low_var(CxSym *v);
CcSym *cx_low_vtable(CxClass *c);
CcSym *cx_low_vtt(CxClass *c);
CcSym *cx_low_typeinfo(Type *t);
CcSym *cx_extern_sym(const char *elfname, int kind, Type *t);   /* the one CcSym of an external name */
void   cx_add_fn(Node *fn);                             /* an N_func is ready for the back end */
void   cx_emit_obj(CcSym *s, CvObj *o);
int    cx_call_ref(Node *n);                            /* the function this N_call calls gives a reference */
int    cx_in_anon_union(Type *t);                      /* the type of an anonymous union member: nobody destroys what is in it */
int    cx_has_memptr(Type *t);                          /* a pointer to a data member is in it: its null value is -1 */
void   cx_note_var(CxSym *v);                           /* a variable with static storage is defined */
void   cx_note_fn(CxSym *f);                            /* a function is defined */
void   cx_note_class(CxClass *c);                       /* a class is complete */
void   cx_file_asm(void);                               /* asm("...") at namespace scope */
int    cx_static_init(CxSym *v);                        /* a variable with static storage: 0 = its value is static data, 1 = code sets it */
CcSym *cx_low_guard(CxSym *v);                          /* its guard variable */
CcSym *cx_low_reftemp(CxSym *v, Type *t);               /* the next temporary that lives as long as the static variable v */
CcSym *cx_low_const(CvObj *o, Type *t);                 /* a constant object as read-only data */

/* cxx_std.c: templates of the library that the language itself uses */
void   cx_std_tokens(void);
Type  *cx_initlist_of(Type *e, Token *t);               /* std::initializer_list<E> */
int    cx_tuple_size(Type *t, long long *n, Token *tok);        /* structured bindings: std::tuple_size<t> is complete */
Node  *cx_tuple_get(Type *t, Node *e, int i, Type **el, Token *tok);    /* get<i>(e); *el = tuple_element_t<i, t> */

/* cxx_lambda.c */
struct CxLambda;
Node  *cx_lambda(void);                                 /* at [ */
/* where the body of a lambda is parsed: the variable v (0 = this) of a function around it; 0 = it is not captured */
Node  *cx_capture(CxSym *v, Token *t);
Type  *cx_lambda_this(void);                            /* ... the type of 'this' there, 0 = none */
int    cx_can_capture_this(void);
int    cx_in_lambda(void);
void   cx_lambda_synth(CxSym *f, Token *t);             /* the bodies of the conversion to a function pointer */
void   cx_lambda_pointer(CxClass *c, CxSym *op, Token *t);      /* declares it, for an operator() that captures nothing */
void   cx_lambda_conv(CxClass *c, Type *to);            /* a generic one is to be converted to the function pointer type to */
void   cx_lambda_one(struct CxLambda *l);              /* one capture at P: for the elements of a pack */
CxSym *cx_lambda_init(struct CxLambda *l, const char *name, int ref, Token *nt);
CxScope *cx_lambda_names(struct CxLambda *l);
Type  *cx_lambda_head(CxDecl *d, int *mut, int *consteval);     /* the parameters up to the body: the type of operator() */
/* cxx_tmpl*.c: */
void   cx_lambda_generic(CxClass *c, int targs, int body, int nocap);
int    cx_capture_pack(struct CxLambda *l);
/* cxx_class.c, cxx_mangle.c, for it */
void   cx_add_member(CxClass *c, CxSym *m);
CxSym *cx_add_field(CxClass *c, const char *name, Type *ty, Token *t);
void   cx_lambda_end(CxClass *c);
int    cx_lambda_number(CxSym *s, Type *ft);

/* cxx_tmpl*.c */
/* a pack expansion in a list: the element at P is parsed once for each element of its packs:
 *     CxExpand e;
 *     int x = cx_exp_begin(&e, gt), n = x ? e.n : 1;
 *     for (int i = 0; i < n; i++) { if (x) cx_exp_at(&e, i); ... parse the element ... }
 *     if (x) cx_exp_end(&e);                      P is behind the '...' */
typedef struct { int n, start, stop, k; CxSym *pk[16]; const char *nm[16]; CxScope *sv; int dep; } CxExpand;
int    cx_exp_begin(CxExpand *e, int gt);               /* gt: '>' ends the list */
void   cx_exp_at(CxExpand *e, int i);
void   cx_exp_end(CxExpand *e);
extern int cx_pat;                                      /* a template's declaration is read as a pattern: its parameters stand for themselves */
extern int cx_expl;                                     /* behind template<> */
extern CxScope *cx_out_names;                           /* X<T>::f() outside the class: the names of its template parameters */
int    cx_dep_type(Type *t);                            /* depends on a template parameter (in a pattern) */
int    cx_pat_name(CxName *n, int start);               /* T::x::y in a pattern: P at the '::' */
Type  *cx_pat_opaque(int from, int to);
int    cx_dep_tokens(int from, int to);
int    cx_pat_bound(Type **el, long long *n);           /* [N] in a pattern: 1 = read, *el changed */
int    cx_pat_texp(Type **t, int said);                 /* a parameter T... in a pattern */
void   cx_bind_packs(CxScope *s, CxParam *ps, CxPackP *pk);
long long cx_sizeof_pack(Token *t);
CxScope *cx_real_scope(void);                           /* cx_scope without the scopes of template parameters */
CxSym *cx_tmpl_spec_func(CxDecl *d, Type *t, CxScope *in, int friendly);        /* template<> void f<int>(int), friend void f<>(int): the function */
void   cx_decl_targs(CxName *n);                        /* the name of a declaration, P at a '<' behind it */
Node  *cx_var_tmpl(CxSym *s, void *targs, CxName *n, Token *t);         /* v<int>; 0 = s is no variable template */
void   cx_tmpl_var(CxSym *v);                           /* a static member defined outside its class template */
Node  *cx_fold_op(int at, Node *a, Node *b);            /* (cxx_expr.c) a OP b, OP = the token at `at' */
void   cx_add_friend(CxClass *c, CxSym *f);             /* (cxx_class.c) */
int    cx_is_expl(CxSym *s);                            /* an explicit specialization */
void   cx_mark_expl(CxSym *f);
int    cx_skip_requires(int p);                         /* behind a constraint expression at token p */
int    cx_pack_type_at(void);                           /* a parameter pack's declaration at P */
Node  *cx_only_fn(Node *n);                             /* an N_cxover f<int>: with that one function */
CxSym *cx_tmpl_only(CxSet *s);                          /* the one function a set of templates with their arguments means, or 0 */
void   cx_mg_tmpl_name(CxMangle *m, CxSym *s);          /* (cxx_mangle.c) */
Type  *cx_auto_parm(int p);                             /* the 'auto' at token p stands for a template parameter: its type, else 0 */
const char *cx_targs_str(CxSym *s);                     /* "<int, 3>" for messages */
CxSym *cx_ctad_at(int *end);                            /* at P: a class template's name without arguments */
void   cx_inherit_tmpl(CxClass *c, CxSym *tmpl, CxSym *u);      /* a base's constructor template, by the using declaration u */
CxSym *cx_inherit_ctor(CxClass *c, CxSym *x, CxSym *u);          /* c's constructor that hands on to the base's x */
Type  *cx_ctad_type(CxSym *s);                          /* a class template's name without arguments: a placeholder like auto */
Type  *cx_ctad(Type *pat, int how, Node *args, Token *t);       /* ... its type, from the initializer */
void   cx_template(int in_class, int access);           /* at the keyword template */
Type  *cx_template_id(CxSym *tmpl, Token *t);           /* NAME< ... > : a class or alias template's type */
int    cx_tmpl_complete(CxClass *c);                    /* make a template class complete; 1 = it is now */
int    cx_tmpl_body(CxSym *f);                          /* a template function's body is needed */
void   cx_assoc_targs(void *assoc, CxSym *s, void (*add)(void *, Type *));      /* ADL: a template class's arguments */
int    cx_in_instance(void);                            /* the body being parsed is an instantiation: an if constexpr skips the other branch */
/* overload resolution (cx_resolve()) */
CxSym *cx_tmpl_candidate(CxSym *tmpl, void *targs, Node *obj, Node *args, int flags);   /* the function deduced, or 0 */
int    cx_tmpl_order(CxSym *a, CxSym *b);               /* two functions made from templates: < 0 = a is more specialized */
CxSym *cx_tmpl_conv(CxSym *tmpl, Type *to, Node *obj, int flags);       /* a conversion function template for the type to */
CxSym *cx_tmpl_target(CxSym *tmpl, void *targs, Type *ft);              /* &f where a function of type ft is wanted */
Type  *cx_tmpl_arg_type(CxSym *s, int i);               /* a template class's i-th argument when it is a type, else 0 */
int    cx_tmpl_takes_initlist(CxSym *tmpl);             /* a constructor template whose first parameter is an initializer_list */
void  *cx_tmpl_explicit(CxSet *s, Token *t);            /* f< ... > at the '<': the arguments */
Node  *cx_tmpl_literal(CxSet *s, const char *raw, Node *str, Token *t);            /* operator""_x<'1', '2'>() */
/* mangling */
void   cx_mg_targs(CxMangle *m, CxSym *s);              /* I <arguments> E of a symbol made from a template */
void   cx_mg_tparm(CxMangle *m, Type *t);               /* T_, T0_ ... */
int    cx_mg_std_full(CxMangle *m, CxSym *s);           /* Ss, Si, So, Sd: std::string, istream, ostream, iostream; 1 = written */
int    cx_mg_std_abbrev(CxMangle *m, CxSym *s);         /* Sa, Sb: std::allocator, std::basic_string; 1 = written */
Type  *cx_tmpl_signature(CxSym *f);                     /* a function template's type, not substituted; 0 = as f->type */
int    cx_is_fold(void);                                /* after a '(': a fold expression */
Node  *cx_fold_expr(Token *t);
Node  *cx_requires_expr(void);
int    cx_concept_auto(int p);                          /* C auto, C<...> auto at token p: where auto stands */
int    cx_auto_fits(Type *pat, Type *u);                  /* u is allowed for the C auto in pat */
Type  *cx_con_auto(Type *t, int con);                   /* t with the constraint at token con */
int    cx_type_fits(int ct, Type *t);                   /* t fits the constraint C or C<...> at token ct */
int    cx_fn_fits(CxSym *f);                            /* the requires clause behind the function */
uint32_t cx_toks_hash(uint32_t h, int p, int e);
uint32_t cx_req_hash(CxSym *f);                         /* of the constraints of the template f is made of, 0 = none */
CxSym *cx_pack_var(const char *name, int i);            /* element i of the pack of variables called that, 0 = none */
int    cx_req_same(int a, int b, int be);               /* two requires clauses are the same tokens */
int    cx_con_order(CxSym *a, CxSym *b);                /* < 0: a is more constrained */
int    cx_abbrev(int in_class, int access);             /* a function with 'auto' parameters at P: read, 1 */
Node  *cx_cond_part(void);

/* cxx_eh.c: exceptions and run-time types */
Node  *cx_throw(void);                                  /* at the keyword throw */
Node  *cx_try_stmt(void);                               /* at the keyword try */
Node  *cx_typeid(void);                                 /* at the keyword typeid */
Node  *cx_dyncast(Node *e, Type *to, Token *t);         /* dynamic_cast<to>(e) */
extern CxFn *cx_ctor_handler;
void   cx_fn_try(CxSym *f);                             /* a function-try-block: P at the keyword try */

#endif /* CXX_H */
