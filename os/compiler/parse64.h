/* parse64.h -- what the x86-64 C front end (parse64*.c) shares with the C++ one
 * (cxx_*.c): the parser's state, the types, the helpers that build
 * nodes, the builtin functions and inline asm.
 *
 * parse() sets the state up for both languages; in C++ mode (cc_cxx) it then
 * calls cx_unit() (cxx_unit.c), and the C parser's assign(), expr(), conditional(),
 * unary(), type_name() and is_type_start() hand over to the C++ versions, so that
 * builtin_call(), asm_stmt() and attributes() work in both.
 *
 * The p64_ names keep these out of the way of the other compiler files. */
#ifndef PARSE64_H
#define PARSE64_H

#include "cc64.h"

#define T              p64_T
#define NT             p64_NT
#define P              p64_P
#define perr           p64_perr
#define ty_void        p64_ty_void
#define ty_char        p64_ty_char
#define ty_schar       p64_ty_schar
#define ty_uchar       p64_ty_uchar
#define ty_short       p64_ty_short
#define ty_ushort      p64_ty_ushort
#define ty_int         p64_ty_int
#define ty_uint        p64_ty_uint
#define ty_long        p64_ty_long
#define ty_ulong       p64_ty_ulong
#define ty_bool        p64_ty_bool
#define ty_i128        p64_ty_i128
#define ty_u128        p64_ty_u128
#define ty_float       p64_ty_float
#define ty_double      p64_ty_double
#define ty_ldouble     p64_ty_ldouble
#define cur_fn         p64_cur_fn
#define cur_va_gp      p64_cur_va_gp
#define cur_va_stack   p64_cur_va_stack
#define cur_va_save    p64_cur_va_save
#define cur_va_sse     p64_cur_va_sse
#define cur_variadic   p64_cur_variadic
#define frame_maxal    p64_frame_maxal
#define ty_va_tag      p64_ty_va_tag
#define frame          p64_frame
#define nstatics       p64_nstatics
#define nlbls          p64_nlbls
#define sdivmod        p64_sdivmod
#define cur            p64_cur
#define peek           p64_peek
#define peek_at        p64_peek_at
#define accept         p64_accept
#define err_tok        p64_err_tok
#define tok_spell      p64_tok_spell
#define expect         p64_expect
#define mk             p64_mk
#define mktype         p64_mktype
#define array_of       p64_array_of
#define qualify        p64_qualify
#define unqual         p64_unqual
#define is_arith       p64_is_arith
#define fpk            p64_fpk
#define is_ptr         p64_is_ptr
#define is_struct      p64_is_struct
#define is_charlike    p64_is_charlike
#define rank           p64_rank
#define base_int       p64_base_int
#define new_sym        p64_new_sym
#define add_global     p64_add_global
#define attr_clear     p64_attr_clear
#define attributes     p64_attributes
#define attr_is        p64_attr_is
#define skip_parens    p64_skip_parens
#define new_intlit     p64_new_intlit
#define trunc_to       p64_trunc_to
#define new_fltlit     p64_new_fltlit
#define fconst         p64_fconst
#define fp_error       p64_fp_error
#define mkcast         p64_mkcast
#define binop_node     p64_binop_node
#define fbinop         p64_fbinop
#define common_type    p64_common_type
#define flt_common     p64_flt_common
#define unop           p64_unop
#define new_strlit_of  p64_new_strlit_of
#define str_elem       p64_str_elem
#define set_node       p64_set_node
#define comma_node     p64_comma_node
#define ternary_node   p64_ternary_node
#define expr_stmt      p64_expr_stmt
#define stack_intrin   p64_stack_intrin
#define builtin_call   p64_builtin_call
#define asm_stmt       p64_asm_stmt
#define asm_label      p64_asm_label
#define alloc_local    p64_alloc_local
#define bitfield_type  p64_bitfield_type
#define rv             p64_rv
#define promote        p64_promote
#define conv           p64_conv
#define new_temp       p64_new_temp
#define temp_use       p64_temp_use
#define deref          p64_deref
#define member_field   p64_member_field
#define member_named   p64_member_named
#define make_binop     p64_make_binop
#define frame_char     p64_frame_char
#define tfield         p64_tfield
#define fold_intrin    p64_fold_intrin
#define label_id       p64_label_id

/* the token stream: T[P] is the next token; perr = an error was reported (every
 * token then reads as TOK_EOF, so the first error stops the parse) */
extern Token *T;
extern int    NT, P, perr;

extern Type *ty_void, *ty_char, *ty_schar, *ty_uchar, *ty_short, *ty_ushort;
extern Type *ty_int, *ty_uint, *ty_long, *ty_ulong;
extern Type *ty_bool, *ty_i128, *ty_u128, *ty_float, *ty_double, *ty_ldouble;
extern Type *ty_va_tag;                /* struct __va_list_tag */

/* the function being compiled: its frame, and a variadic one's va_start facts */
extern CcSym *cur_fn;
extern uint32_t frame, frame_maxal;
extern int cur_va_gp, cur_va_stack, cur_va_save, cur_va_sse, cur_variadic;
extern int nstatics, nlbls;

/* the C++ side (cc_cxx): the whole file (cxx_unit.c), and what the C parser's own rules
 * become for builtin functions: an expression's value, a constant folded (cxx_expr_call.c) */
Node *cx_unit(void);
Node *cx_c_expr(int what);     /* 0 unary, 1 conditional, 2 assignment, 3 with commas */
int   cx_c_is_type(void);
Type *cx_type_id(void);
int   cx_abi_empty(Type *t);   /* passed and returned as nothing */

typedef struct {
    uint32_t aligned;
    int packed, weak, used;
    const char *section;
    const char *alias;          /* alias("target") */
    int vis;                    /* visibility("..."): OBJ_VIS_* + 1, 0 = none */
} Attr;

long long sdivmod(long long a, long long b, int want_mod);
static inline Token *cur(void) { return &T[P < NT ? P : NT - 1]; }
static inline TokenKind peek(void) { return perr ? TOK_EOF : T[P < NT ? P : NT - 1].kind; }
TokenKind peek_at(int k);
static inline int accept(TokenKind k) { if (peek() == k) { P++; return 1; } return 0; }
void err_tok(Token *t, const char *a, const char *b, const char *c);
const char *tok_spell(Token *t);
void expect(TokenKind k, const char *what);
Node *mk(NodeKind k, Token *t);
Type *mktype(TypeKind k, uint32_t size, uint32_t align, int sign);
Type *ptr_to(Type *b);
Type *array_of(Type *e, uint32_t n);
Type *qualify(Type *b, int c, int v);
Type *unqual(Type *t);
int is_arith(Type *t);
int fpk(Type *t);
int is_ptr(Type *t);
int is_struct(Type *t);
int is_charlike(Type *t);
int rank(Type *t);
Type *base_int(int r, int sign);
CcSym *new_sym(const char *name, int kind, Type *ty, Token *t);
void add_global(CcSym *s);
void attr_clear(Attr *a);
void attributes(Attr *a);
int attr_is(const char *s, const char *w);
void skip_parens(void);
Node *new_intlit(long long v, Type *t, Token *tk);
long long trunc_to(long long v, Type *t);
Node *new_fltlit(uint64_t bits, Type *t, Node *at);
int fconst(Node *n, int *k, uint64_t *b);
void fp_error(Node *a, const char *msg);
Node *mkcast(Node *a, Type *t);
Node *binop_node(int op, Node *a, Node *b, Type *t, Token *tk);
Node *fbinop(int op, Node *a, Node *b, Type *t, Token *tk);
Type *common_type(Type *x, Type *y);
Type *flt_common(Type *x, Type *y);
Node *unop(int op, Node *a, Type *t, Token *tk);
Node *new_strlit_of(const char *s, uint32_t len, Type *elem, Token *t);
Type *str_elem(int enc);
Node *set_node(Node *lhs, Node *rhs, Token *t);
Node *comma_node(Node *a, Node *b, Token *t);
Node *ternary_node(Node *c, Node *a, Node *b, Type *rt, Token *t);
Node *expr_stmt(Node *e, Token *tk);
Node *stack_intrin(int op, Node *a, Type *t, Token *tk);
Node *builtin_call(Token *t);
Node *asm_stmt(void);
const char *asm_label(void);
int32_t alloc_local(Type *t, uint32_t align_attr);
Type *bitfield_type(Field *f);
Node *rv(Node *n);
Node *promote(Node *n);
Node *conv(Node *n, Type *t);
Node *new_temp(Type *t, Token *tk);
Node *temp_use(Node *tmp, Token *tk);
Node *deref(Node *p, Token *t);
Node *member_field(Node *base, Field *f, Token *t);
Node *member_named(Node *base, const char *name, Token *t);
Node *make_binop(int op, Node *a, Node *b, Token *tk);
Node *frame_char(Token *t);
Node *tfield(Node *tmp, const char *name, Token *t);
int assign_op(TokenKind k);      /* +=: OP_ADD and so on, =: OP_ASSIGN; 0: no assignment */
long long fold_intrin(int op, unsigned long long v);
int label_id(Token *t, int define);

#endif /* PARSE64_H */
